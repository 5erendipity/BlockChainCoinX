// Copyright (c) 2026 BlockChainCoinX Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
//
// Embedded PhoeniX Local Browser UI Server + Portable USB Data Directory Support.
//
// Security invariants:
//  - Loopback-only bind (127.0.0.1, ports 33180..33199).
//  - Strict Host header check (defeats DNS rebinding).
//  - Strict Origin, Sec-Fetch-Site, and X-Requested-With checks (defeats CSRF).
//  - Per-launch 256-bit OpenSSL RAND_bytes bootstrap token exchanged once into an
//    HttpOnly SameSite=Strict session cookie + in-memory session token (constant-time).
//  - Strict RPC method allowlist executed in-process via tableRPC.execute()
//    (blocks dumpprivkey, dumpwallet, importprivkey, stop, etc.).
//  - Static UI assets served directly from compiled-in phoenix_assets.h (zero disk paths).
//  - Browser opened safely via ShellExecuteA (Windows) or fork/execvp (macOS/Linux) — never system().

#ifndef WIN32
#include <unistd.h>
#include <limits.h>
#include <sys/time.h>
#endif

#include "compat.h"

#ifdef WIN32
#include <windows.h>
#include <shellapi.h>
#endif

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include "phoenixui.h"
#include "phoenix_win32.h"
#include "phoenix_assets.h"
#include "bitcoinrpc.h"
#include "init.h"
#include "sync.h"
#include "util.h"

#include <openssl/rand.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace json_spirit;

namespace {

static const char* kCspHeader =
    "default-src 'self'; "
    "script-src 'self'; "
    "style-src 'self'; "
    "img-src 'self' data: blob:; "
    "font-src 'self'; "
    "connect-src 'self'; "
    "frame-ancestors 'none'; "
    "base-uri 'none'; "
    "form-action 'self'";

static const size_t kMaxHttpHeaderBytes = 16 * 1024;
static const size_t kMaxHttpBodyBytes = 256 * 1024;

static CCriticalSection cs_phoenixState;
static CCriticalSection cs_phoenixLabels;

static bool g_fPortableActive = false;
static volatile bool g_fPhoenixStop = false;
static SOCKET g_hListenSocket = INVALID_SOCKET;
static int g_nListenPort = 0;
static std::string g_strBootToken;
static std::string g_strSessionToken;
static bool g_fBootConsumed = false;
static int64_t g_nBootIssuedAt = 0;
static std::map<std::string, std::string> g_mapLabels;
static bool g_fLabelsLoaded = false;

static std::string ToLowerAscii(const std::string& in)
{
    std::string out(in);
    for (size_t i = 0; i < out.size(); ++i) {
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(out[i])));
    }
    return out;
}

static std::string TrimAscii(const std::string& in)
{
    size_t start = 0;
    while (start < in.size() && std::isspace(static_cast<unsigned char>(in[start]))) ++start;
    size_t end = in.size();
    while (end > start && std::isspace(static_cast<unsigned char>(in[end - 1]))) --end;
    return in.substr(start, end - start);
}

static std::string GenerateRandomTokenHex(size_t numBytes)
{
    std::vector<unsigned char> buf(numBytes);
    if (RAND_bytes(&buf[0], static_cast<int>(numBytes)) != 1) {
        // Fallback to OpenSSL pseudo-bytes + GetRandHash mix if entropy pool unavailable
        uint256 h = GetRandHash();
        for (size_t i = 0; i < numBytes; ++i) {
            buf[i] = static_cast<unsigned char>(*((unsigned char*)&h + (i % sizeof(h))));
        }
    }
    static const char* hexDigits = "0123456789abcdef";
    std::string out;
    out.reserve(numBytes * 2);
    for (size_t i = 0; i < numBytes; ++i) {
        out.push_back(hexDigits[(buf[i] >> 4) & 0x0F]);
        out.push_back(hexDigits[buf[i] & 0x0F]);
    }
    return out;
}

static bool IsValidBase58Address(const std::string& addr)
{
    if (addr.size() < 25 || addr.size() > 40) return false;
    static const std::string kBase58 = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";
    for (size_t i = 0; i < addr.size(); ++i) {
        if (kBase58.find(addr[i]) == std::string::npos) return false;
    }
    return true;
}

static std::string SanitizeLabel(const std::string& raw)
{
    std::string trimmed = TrimAscii(raw);
    std::string clean;
    clean.reserve(trimmed.size());
    for (size_t i = 0; i < trimmed.size() && clean.size() < 64; ++i) {
        unsigned char c = static_cast<unsigned char>(trimmed[i]);
        if (c >= 32 && c != 127) {
            clean.push_back(static_cast<char>(c));
        }
    }
    return clean;
}

static boost::filesystem::path GetLabelsFilePath()
{
    return GetDataDir() / "phoenix-labels.json";
}

static void EnsureLabelsLoadedLocked()
{
    if (g_fLabelsLoaded) return;
    g_fLabelsLoaded = true;
    g_mapLabels.clear();

    boost::filesystem::path path = GetLabelsFilePath();
    std::ifstream ifs(path.string().c_str(), std::ios::in | std::ios::binary);
    if (!ifs.good()) return;

    std::ostringstream oss;
    oss << ifs.rdbuf();
    Value val;
    if (!read_string(oss.str(), val) || val.type() != obj_type) return;

    const Object& obj = val.get_obj();
    for (size_t i = 0; i < obj.size(); ++i) {
        if (obj[i].value_.type() != str_type) continue;
        const std::string& addr = obj[i].name_;
        if (!IsValidBase58Address(addr)) continue;
        std::string clean = SanitizeLabel(obj[i].value_.get_str());
        if (!clean.empty()) {
            g_mapLabels[addr] = clean;
        }
    }
}

static bool SaveLabelsLocked(std::string& strErrorOut)
{
    Object obj;
    for (std::map<std::string, std::string>::const_iterator it = g_mapLabels.begin(); it != g_mapLabels.end(); ++it) {
        obj.push_back(Pair(it->first, it->second));
    }

    boost::filesystem::path destPath = GetLabelsFilePath();
    boost::filesystem::path tmpPath = destPath;
    tmpPath += ".tmp";

    std::string serialized = write_string(Value(obj), true) + "\n";
    {
        FILE* fp = std::fopen(tmpPath.string().c_str(), "wb");
        if (!fp) {
            strErrorOut = "Unable to open temporary labels file for writing.";
            return false;
        }
        size_t written = std::fwrite(serialized.data(), 1, serialized.size(), fp);
        FileCommit(fp);
        std::fclose(fp);
        if (written != serialized.size()) {
            strErrorOut = "Short write while saving phoenix-labels.json.";
            return false;
        }
    }

    if (!RenameOver(tmpPath, destPath)) {
        strErrorOut = "Atomic rename failed for phoenix-labels.json.";
        return false;
    }
    return true;
}

static Object LabelsSnapshotObject()
{
    LOCK(cs_phoenixLabels);
    EnsureLabelsLoadedLocked();
    Object obj;
    for (std::map<std::string, std::string>::const_iterator it = g_mapLabels.begin(); it != g_mapLabels.end(); ++it) {
        obj.push_back(Pair(it->first, it->second));
    }
    return obj;
}

static std::string SanitizeBootstrapMessage(const std::string& raw)
{
    std::string trimmed = TrimAscii(raw);
    std::string clean;
    clean.reserve(trimmed.size());
    for (size_t i = 0; i < trimmed.size() && clean.size() < 160; ++i) {
        unsigned char c = static_cast<unsigned char>(trimmed[i]);
        if (c >= 32 && c != 127) {
            clean.push_back(static_cast<char>(c));
        }
    }
    return clean;
}

static Value LoadBootstrapStatusValue()
{
    boost::filesystem::path statusPath = GetDataDir() / "phoenix-bootstrap-status.json";
    boost::system::error_code ec;
    if (!boost::filesystem::is_regular_file(statusPath, ec)) {
        return Value::null;
    }
    uintmax_t sz = boost::filesystem::file_size(statusPath, ec);
    if (ec || sz == 0 || sz > 8192) {
        return Value::null;
    }

    std::ifstream ifs(statusPath.string().c_str(), std::ios::in | std::ios::binary);
    if (!ifs.good()) return Value::null;
    std::ostringstream oss;
    oss << ifs.rdbuf();

    Value rawVal;
    if (!read_string(oss.str(), rawVal) || rawVal.type() != obj_type) {
        return Value::null;
    }
    const Object& obj = rawVal.get_obj();
    const Value& phaseVal = find_value(obj, "phase");
    if (phaseVal.type() != str_type) return Value::null;
    std::string phase = ToLowerAscii(TrimAscii(phaseVal.get_str()));
    if (phase != "downloading" && phase != "verifying" && phase != "extracting" &&
        phase != "p2p_fallback" && phase != "ready" && phase != "error") {
        return Value::null;
    }

    Object out;
    out.push_back(Pair("phase", phase));

    const char* numKeys[] = { "percent", "bytesDone", "bytesTotal", "etaSec", "updatedAt", NULL };
    for (int i = 0; numKeys[i] != NULL; ++i) {
        const Value& v = find_value(obj, numKeys[i]);
        if (v.type() == int_type) {
            double d = static_cast<double>(v.get_int64());
            if (d >= 0.0) {
                if (std::strcmp(numKeys[i], "percent") == 0 && d > 100.0) d = 100.0;
                out.push_back(Pair(numKeys[i], d));
            } else {
                out.push_back(Pair(numKeys[i], Value::null));
            }
        } else if (v.type() == real_type) {
            double d = v.get_real();
            if (d >= 0.0 && d == d) {
                if (std::strcmp(numKeys[i], "percent") == 0 && d > 100.0) d = 100.0;
                out.push_back(Pair(numKeys[i], d));
            } else {
                out.push_back(Pair(numKeys[i], Value::null));
            }
        } else {
            out.push_back(Pair(numKeys[i], Value::null));
        }
    }

    const Value& msgVal = find_value(obj, "message");
    std::string msg = (msgVal.type() == str_type) ? SanitizeBootstrapMessage(msgVal.get_str()) : "";
    out.push_back(Pair("message", msg));
    return Value(out);
}

static std::set<std::string> BuildAllowedRpcSet()
{
    std::set<std::string> allowed;
    allowed.insert("getinfo");
    allowed.insert("getstakinginfo");
    allowed.insert("getpeerinfo");
    allowed.insert("getblockcount");
    allowed.insert("getblockhash");
    allowed.insert("getbestblockhash");
    allowed.insert("getblock");
    allowed.insert("listtransactions");
    allowed.insert("gettransaction");
    allowed.insert("listreceivedbyaddress");
    allowed.insert("listaddressgroupings");
    allowed.insert("getnewaddress");
    allowed.insert("validateaddress");
    allowed.insert("sendtoaddress");
    allowed.insert("listunspent");
    allowed.insert("reservebalance");
    allowed.insert("walletpassphrase");
    allowed.insert("walletlock");
    allowed.insert("settxfee");
    return allowed;
}

static bool IsRpcAllowed(const std::string& method)
{
    static const std::set<std::string> allowed = BuildAllowedRpcSet();
    return allowed.count(method) > 0;
}

/**
 * Recursively converts XCCX json_spirit Objects containing duplicate keys
 * ('message', 'key', 'bucket', 'option') into standard JSON objects with plural arrays
 * so browser JSON.parse never drops entries.
 */
static Value NormalizeDuplicateKeys(const Value& val)
{
    if (val.type() == array_type) {
        const Array& in = val.get_array();
        Array out;
        out.reserve(in.size());
        for (size_t i = 0; i < in.size(); ++i) {
            out.push_back(NormalizeDuplicateKeys(in[i]));
        }
        return Value(out);
    }
    if (val.type() == obj_type) {
        const Object& in = val.get_obj();
        std::map<std::string, Array> multi;
        std::map<std::string, Value> singles;
        std::vector<std::string> singleOrder;

        for (size_t i = 0; i < in.size(); ++i) {
            const std::string& k = in[i].name_;
            Value v = NormalizeDuplicateKeys(in[i].value_);
            if (k == "message" || k == "key" || k == "bucket" || k == "option") {
                multi[k + "s"].push_back(v);
            } else {
                if (singles.find(k) == singles.end()) {
                    singleOrder.push_back(k);
                }
                singles[k] = v;
            }
        }

        Object out;
        for (size_t i = 0; i < singleOrder.size(); ++i) {
            out.push_back(Pair(singleOrder[i], singles[singleOrder[i]]));
        }
        for (std::map<std::string, Array>::const_iterator it = multi.begin(); it != multi.end(); ++it) {
            out.push_back(Pair(it->first, Value(it->second)));
        }
        return Value(out);
    }
    return val;
}

static bool ParseLocalSmsgKeyLine(const std::string& line, Object& outObj)
{
    // Format from rpcsmessage.cpp: "<address> - <pubkey> Receive on, Anon on - <label>"
    size_t firstDash = line.find(" - ");
    if (firstDash == std::string::npos) return false;
    std::string address = TrimAscii(line.substr(0, firstDash));
    std::string rest = line.substr(firstDash + 3);
    size_t secondDash = rest.find(" - ");
    std::string middle = (secondDash == std::string::npos) ? rest : rest.substr(0, secondDash);
    std::string label = (secondDash == std::string::npos) ? "" : TrimAscii(rest.substr(secondDash + 3));

    middle = TrimAscii(middle);
    size_t sp = middle.find(' ');
    std::string pubkey = (sp == std::string::npos) ? middle : middle.substr(0, sp);

    if (address.empty()) return false;
    outObj.push_back(Pair("address", address));
    outObj.push_back(Pair("pubkey", pubkey));
    outObj.push_back(Pair("label", label));
    return true;
}

static std::string ExtractRpcErrorMessage(const Object& errObj)
{
    const Value& msg = find_value(errObj, "message");
    if (msg.type() == str_type) return msg.get_str();
    return "RPC execution failed.";
}

static bool ExecuteInProcessRpc(const std::string& method, const Array& params, Value& resultOut, std::string& errorOut)
{
    try {
        resultOut = tableRPC.execute(method, params);
        return true;
    } catch (Object& objError) {
        errorOut = ExtractRpcErrorMessage(objError);
        return false;
    } catch (std::exception& e) {
        errorOut = e.what();
        return false;
    } catch (...) {
        errorOut = "Unexpected error while executing RPC.";
        return false;
    }
}

struct HttpRequest {
    std::string method;
    std::string path;
    std::string query;
    std::map<std::string, std::string> headers; // lowercased header names
    std::string body;
};

static bool SendAll(SOCKET sock, const char* data, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        int n = send(sock, data + sent, static_cast<int>(len - sent), MSG_NOSIGNAL);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

static const char* HttpReasonPhrase(int status)
{
    switch (status) {
        case 200: return "OK";
        case 302: return "Found";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 413: return "Payload Too Large";
        case 500: return "Internal Server Error";
        case 502: return "Bad Gateway";
        default: return "OK";
    }
}

static void SendHttpResponse(
    SOCKET sock,
    int status,
    const char* contentType,
    const void* body,
    size_t bodyLen,
    const std::string& extraHeaders = "")
{
    std::ostringstream hdr;
    hdr << "HTTP/1.1 " << status << " " << HttpReasonPhrase(status) << "\r\n"
        << "Content-Type: " << contentType << "\r\n"
        << "Content-Length: " << bodyLen << "\r\n"
        << "Connection: close\r\n"
        << "Cache-Control: no-store\r\n"
        << "X-Content-Type-Options: nosniff\r\n"
        << "Referrer-Policy: no-referrer\r\n"
        << "Content-Security-Policy: " << kCspHeader << "\r\n";
    if (!extraHeaders.empty()) {
        hdr << extraHeaders;
    }
    hdr << "\r\n";

    std::string hdrStr = hdr.str();
    if (!SendAll(sock, hdrStr.data(), hdrStr.size())) return;
    if (body && bodyLen > 0) {
        SendAll(sock, static_cast<const char*>(body), bodyLen);
    }
}

static void SendJsonResponse(SOCKET sock, int status, const Value& val, const std::string& extraHeaders = "")
{
    std::string json = write_string(val, false);
    SendHttpResponse(sock, status, "application/json; charset=utf-8", json.data(), json.size(), extraHeaders);
}

static void SendJsonError(SOCKET sock, int status, const std::string& message)
{
    Object obj;
    obj.push_back(Pair("error", message));
    SendJsonResponse(sock, status, Value(obj));
}

static bool ReadHttpRequest(SOCKET sock, HttpRequest& req, int& errStatusOut, std::string& errMsgOut)
{
    std::string raw;
    raw.reserve(2048);
    char buf[4096];
    size_t headerEnd = std::string::npos;

    while (headerEnd == std::string::npos) {
        int n = recv(sock, buf, sizeof(buf), 0);
        if (n <= 0) {
            errStatusOut = 400;
            errMsgOut = "Incomplete HTTP request.";
            return false;
        }
        raw.append(buf, static_cast<size_t>(n));
        headerEnd = raw.find("\r\n\r\n");
        if (headerEnd == std::string::npos && raw.size() > kMaxHttpHeaderBytes) {
            errStatusOut = 413;
            errMsgOut = "HTTP headers too large.";
            return false;
        }
    }

    std::string headerPart = raw.substr(0, headerEnd);
    std::string bodyPart = raw.substr(headerEnd + 4);

    std::istringstream iss(headerPart);
    std::string requestLine;
    if (!std::getline(iss, requestLine)) {
        errStatusOut = 400;
        errMsgOut = "Malformed request line.";
        return false;
    }
    if (!requestLine.empty() && requestLine[requestLine.size() - 1] == '\r') {
        requestLine.erase(requestLine.size() - 1);
    }

    std::istringstream rl(requestLine);
    std::string target, version;
    if (!(rl >> req.method >> target >> version)) {
        errStatusOut = 400;
        errMsgOut = "Malformed request line.";
        return false;
    }

    size_t qpos = target.find('?');
    if (qpos == std::string::npos) {
        req.path = target;
        req.query.clear();
    } else {
        req.path = target.substr(0, qpos);
        req.query = target.substr(qpos + 1);
    }

    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line[line.size() - 1] == '\r') {
            line.erase(line.size() - 1);
        }
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = ToLowerAscii(TrimAscii(line.substr(0, colon)));
        std::string val = TrimAscii(line.substr(colon + 1));
        req.headers[key] = val;
    }

    size_t contentLength = 0;
    std::map<std::string, std::string>::const_iterator clIt = req.headers.find("content-length");
    if (clIt != req.headers.end() && !clIt->second.empty()) {
        char* endPtr = NULL;
        long parsed = std::strtol(clIt->second.c_str(), &endPtr, 10);
        if (!endPtr || *endPtr != '\0' || parsed < 0) {
            errStatusOut = 400;
            errMsgOut = "Invalid Content-Length.";
            return false;
        }
        if (static_cast<size_t>(parsed) > kMaxHttpBodyBytes) {
            errStatusOut = 413;
            errMsgOut = "Request body too large.";
            return false;
        }
        contentLength = static_cast<size_t>(parsed);
    }

    while (bodyPart.size() < contentLength) {
        int n = recv(sock, buf, sizeof(buf), 0);
        if (n <= 0) break;
        bodyPart.append(buf, static_cast<size_t>(n));
        if (bodyPart.size() > kMaxHttpBodyBytes) {
            errStatusOut = 413;
            errMsgOut = "Request body too large.";
            return false;
        }
    }

    if (bodyPart.size() > contentLength) {
        bodyPart.resize(contentLength);
    }
    req.body = bodyPart;
    return true;
}

static std::string GetHeader(const HttpRequest& req, const std::string& lowerName)
{
    std::map<std::string, std::string>::const_iterator it = req.headers.find(lowerName);
    return (it == req.headers.end()) ? std::string() : it->second;
}

static std::string ExtractCookieValue(const std::string& cookieHeader, const std::string& cookieName)
{
    size_t pos = 0;
    while (pos < cookieHeader.size()) {
        size_t semi = cookieHeader.find(';', pos);
        std::string part = (semi == std::string::npos) ? cookieHeader.substr(pos) : cookieHeader.substr(pos, semi - pos);
        size_t eq = part.find('=');
        if (eq != std::string::npos) {
            std::string k = TrimAscii(part.substr(0, eq));
            std::string v = TrimAscii(part.substr(eq + 1));
            if (k == cookieName) return v;
        }
        if (semi == std::string::npos) break;
        pos = semi + 1;
    }
    return "";
}

static std::string ExtractQueryParam(const std::string& query, const std::string& paramName)
{
    size_t pos = 0;
    while (pos < query.size()) {
        size_t amp = query.find('&', pos);
        std::string part = (amp == std::string::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
        size_t eq = part.find('=');
        if (eq != std::string::npos) {
            if (part.substr(0, eq) == paramName) {
                return part.substr(eq + 1);
            }
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return "";
}

static bool CheckHostHeader(const HttpRequest& req, int port)
{
    std::string host = ToLowerAscii(TrimAscii(GetHeader(req, "host")));
    std::ostringstream h1, h2;
    h1 << "127.0.0.1:" << port;
    h2 << "localhost:" << port;
    return (host == h1.str() || host == h2.str());
}

static bool CheckCsrfHeaders(const HttpRequest& req, int port)
{
    std::string origin = ToLowerAscii(TrimAscii(GetHeader(req, "origin")));
    std::ostringstream o1, o2;
    o1 << "http://127.0.0.1:" << port;
    o2 << "http://localhost:" << port;
    if (origin != o1.str() && origin != o2.str()) return false;

    std::string sfs = ToLowerAscii(TrimAscii(GetHeader(req, "sec-fetch-site")));
    if (!sfs.empty() && sfs != "same-origin" && sfs != "none") return false;

    if (GetHeader(req, "x-requested-with") != "PhoeniX") return false;
    return true;
}

static bool CheckSessionAuth(const HttpRequest& req)
{
    std::string expected;
    {
        LOCK(cs_phoenixState);
        expected = g_strSessionToken;
    }
    if (expected.empty()) return false;

    std::string hdrTok = GetHeader(req, "x-phoenix-session");
    if (!hdrTok.empty() && TimingResistantEqual(hdrTok, expected)) return true;

    std::string cookieTok = ExtractCookieValue(GetHeader(req, "cookie"), "phoenix_session");
    if (!cookieTok.empty() && TimingResistantEqual(cookieTok, expected)) return true;

    return false;
}

static void HandleSmsgState(SOCKET sock)
{
    Array keysOut;
    Array inboxOut;
    Array outboxOut;
    Value bucketsOut = Value::null;
    bool enabled = true;
    bool locked = false;

    Value rawKeysVal;
    std::string errMsg;
    Array allParams;
    allParams.push_back(std::string("all"));

    if (ExecuteInProcessRpc("smsglocalkeys", allParams, rawKeysVal, errMsg)) {
        Value norm = NormalizeDuplicateKeys(rawKeysVal);
        if (norm.type() == obj_type) {
            const Value& keysArrVal = find_value(norm.get_obj(), "keys");
            if (keysArrVal.type() == array_type) {
                const Array& arr = keysArrVal.get_array();
                for (size_t i = 0; i < arr.size(); ++i) {
                    if (arr[i].type() != str_type) continue;
                    Object item;
                    if (ParseLocalSmsgKeyLine(arr[i].get_str(), item)) {
                        keysOut.push_back(Value(item));
                    }
                }
            }
        }
    } else {
        std::string lowerErr = ToLowerAscii(errMsg);
        if (lowerErr.find("disabled") != std::string::npos) {
            enabled = false;
        } else {
            SendJsonError(sock, 502, errMsg);
            return;
        }
    }

    if (enabled) {
        Array statsParams;
        statsParams.push_back(std::string("stats"));
        Value rawBuckets;
        std::string bucketErr;
        if (ExecuteInProcessRpc("smsgbuckets", statsParams, rawBuckets, bucketErr)) {
            bucketsOut = NormalizeDuplicateKeys(rawBuckets);
        }

        Value rawIn;
        std::string inErr;
        if (ExecuteInProcessRpc("smsginbox", allParams, rawIn, inErr)) {
            Value normIn = NormalizeDuplicateKeys(rawIn);
            if (normIn.type() == obj_type) {
                const Value& msgsVal = find_value(normIn.get_obj(), "messages");
                if (msgsVal.type() == array_type) {
                    const Array& arr = msgsVal.get_array();
                    for (size_t i = 0; i < arr.size(); ++i) {
                        if (arr[i].type() == obj_type) inboxOut.push_back(arr[i]);
                    }
                }
            }
        } else if (ToLowerAscii(inErr).find("locked") != std::string::npos) {
            locked = true;
        }

        if (!locked) {
            Value rawOut;
            std::string outErr;
            if (ExecuteInProcessRpc("smsgoutbox", allParams, rawOut, outErr)) {
                Value normOut = NormalizeDuplicateKeys(rawOut);
                if (normOut.type() == obj_type) {
                    const Value& msgsVal = find_value(normOut.get_obj(), "messages");
                    if (msgsVal.type() == array_type) {
                        const Array& arr = msgsVal.get_array();
                        for (size_t i = 0; i < arr.size(); ++i) {
                            if (arr[i].type() == obj_type) outboxOut.push_back(arr[i]);
                        }
                    }
                }
            } else if (ToLowerAscii(outErr).find("locked") != std::string::npos) {
                locked = true;
            }
        }
    }

    Object resp;
    resp.push_back(Pair("enabled", enabled));
    resp.push_back(Pair("locked", locked));
    resp.push_back(Pair("keys", Value(keysOut)));
    resp.push_back(Pair("inbox", Value(inboxOut)));
    resp.push_back(Pair("outbox", Value(outboxOut)));
    resp.push_back(Pair("buckets", bucketsOut));
    SendJsonResponse(sock, 200, Value(resp));
}

static void HandleClientConnection(SOCKET clientSock)
{
#ifdef WIN32
    DWORD tv = 10000;
    setsockopt(clientSock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
    setsockopt(clientSock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
    struct timeval tv;
    tv.tv_sec = 10;
    tv.tv_usec = 0;
    setsockopt(clientSock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(clientSock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif

    HttpRequest req;
    int errStatus = 400;
    std::string errMsg;
    if (!ReadHttpRequest(clientSock, req, errStatus, errMsg)) {
        SendJsonError(clientSock, errStatus, errMsg);
        closesocket(clientSock);
        return;
    }

    int port = g_nListenPort;
    if (!CheckHostHeader(req, port)) {
        SendJsonError(clientSock, 403, "Forbidden Host header.");
        closesocket(clientSock);
        return;
    }

    if (req.method == "GET" || req.method == "HEAD") {
        if (req.method == "GET" && req.path == "/auth") {
            std::string presented = ExtractQueryParam(req.query, "token");
            std::string sessTok;
            bool ok = CheckSessionAuth(req);
            if (!ok && !presented.empty()) {
                int64_t now = GetTime();
                LOCK(cs_phoenixState);
                const bool withinWindow = (g_nBootIssuedAt > 0 && (now - g_nBootIssuedAt) <= 30);
                if (!g_fBootConsumed && withinWindow && TimingResistantEqual(presented, g_strBootToken)) {
                    sessTok = g_strSessionToken;
                    ok = true;
                }
            }
            std::string extra = "Location: /\r\n";
            if (ok && !sessTok.empty()) {
                extra += "Set-Cookie: phoenix_session=" + sessTok + "; HttpOnly; SameSite=Strict; Path=/\r\n";
            }
            SendHttpResponse(clientSock, 302, "text/plain; charset=utf-8", "", 0, extra);
            closesocket(clientSock);
            return;
        }

        const PhoenixStaticAsset* asset = FindPhoenixStaticAsset(req.path.c_str());
        if (!asset) {
            SendJsonError(clientSock, 404, "Not found.");
        } else if (req.method == "HEAD") {
            SendHttpResponse(clientSock, 200, asset->content_type, NULL, 0);
        } else {
            SendHttpResponse(clientSock, 200, asset->content_type, asset->data, asset->size);
        }
        closesocket(clientSock);
        return;
    }

    if (req.method != "POST") {
        SendJsonError(clientSock, 405, "Method not allowed.");
        closesocket(clientSock);
        return;
    }

    if (!CheckCsrfHeaders(req, port)) {
        SendJsonError(clientSock, 403, "Cross-site request blocked.");
        closesocket(clientSock);
        return;
    }

    Value bodyVal;
    std::string rawBody = req.body.empty() ? "{}" : req.body;
    if (!read_string(rawBody, bodyVal) || bodyVal.type() != obj_type) {
        SendJsonError(clientSock, 400, "Malformed JSON object body.");
        closesocket(clientSock);
        return;
    }
    const Object& bodyObj = bodyVal.get_obj();

    if (req.path == "/api/auth/exchange") {
        const Value& tokVal = find_value(bodyObj, "token");
        std::string presented = (tokVal.type() == str_type) ? tokVal.get_str() : "";
        bool ok = false;
        std::string sessTok;
        {
            LOCK(cs_phoenixState);
            if (!g_fBootConsumed && !presented.empty() && TimingResistantEqual(presented, g_strBootToken)) {
                g_fBootConsumed = true;
                sessTok = g_strSessionToken;
                ok = true;
            }
        }
        if (!ok) {
            SendJsonError(clientSock, 401, "Invalid or expired launch token.");
            closesocket(clientSock);
            return;
        }
        Object resp;
        resp.push_back(Pair("ok", true));
        resp.push_back(Pair("sessionToken", sessTok));
        std::string cookieHdr = "Set-Cookie: phoenix_session=" + sessTok + "; HttpOnly; SameSite=Strict; Path=/\r\n";
        SendJsonResponse(clientSock, 200, Value(resp), cookieHdr);
        closesocket(clientSock);
        return;
    }

    if (!CheckSessionAuth(req)) {
        SendJsonError(clientSock, 401, "Session not authenticated. Launch XCCX via blockchaincoinx.exe.");
        closesocket(clientSock);
        return;
    }

    // Burn the one-time launch token as soon as the UI completes its first authenticated API call
    if (!g_fBootConsumed) {
        LOCK(cs_phoenixState);
        g_fBootConsumed = true;
    }

    if (req.path == "/api/meta") {
        Object resp;
        resp.push_back(Pair("datadir", GetDataDir().string()));
        resp.push_back(Pair("portable", g_fPortableActive));
        resp.push_back(Pair("embedded", true));
        resp.push_back(Pair("requiresEncryption", true));
        resp.push_back(Pair("bootstrapStatus", LoadBootstrapStatusValue()));
        resp.push_back(Pair("labels", Value(LabelsSnapshotObject())));
        SendJsonResponse(clientSock, 200, Value(resp));
        closesocket(clientSock);
        return;
    }

    if (req.path == "/api/wallet/encrypt") {
        const Value& confVal = find_value(bodyObj, "confirm");
        if (confVal.type() != bool_type || !confVal.get_bool()) {
            SendJsonError(clientSock, 400, "Explicit confirmation is required to encrypt wallet.dat.");
            closesocket(clientSock);
            return;
        }
        const Value& passVal = find_value(bodyObj, "passphrase");
        if (passVal.type() != str_type) {
            SendJsonError(clientSock, 400, "Passphrase must be a string.");
            closesocket(clientSock);
            return;
        }
        std::string passphrase = passVal.get_str();
        if (passphrase.size() < 8 || passphrase.size() > 256) {
            SendJsonError(clientSock, 400, "Passphrase must be between 8 and 256 characters.");
            closesocket(clientSock);
            return;
        }
        for (size_t i = 0; i < passphrase.size(); ++i) {
            unsigned char ch = static_cast<unsigned char>(passphrase[i]);
            if (ch < 32 || ch == 127) {
                SendJsonError(clientSock, 400, "Passphrase contains unsupported control characters.");
                closesocket(clientSock);
                return;
            }
        }

        Array rpcParams;
        rpcParams.push_back(passphrase);
        Value rpcRes;
        std::string rpcErr;
        bool ok = ExecuteInProcessRpc("encryptwallet", rpcParams, rpcRes, rpcErr);

        // Scrub temporary passphrase buffer in memory immediately
        if (!passphrase.empty()) {
            std::memset(&passphrase[0], 0, passphrase.size());
            passphrase.clear();
        }

        if (!ok) {
            SendJsonError(clientSock, 502, rpcErr);
        } else {
            std::string msg = "Wallet encrypted. Daemon is flushing wallet.dat and stopping safely - reopen PhoeniX to unlock.";
            if (rpcRes.type() == str_type && !TrimAscii(rpcRes.get_str()).empty()) {
                msg = rpcRes.get_str();
            }
            Object resp;
            resp.push_back(Pair("ok", true));
            resp.push_back(Pair("restarting", true));
            resp.push_back(Pair("message", msg));
            SendJsonResponse(clientSock, 200, Value(resp));
        }
        closesocket(clientSock);
        return;
    }

    if (req.path == "/api/labels") {
        const Value& addrVal = find_value(bodyObj, "address");
        const Value& lblVal = find_value(bodyObj, "label");
        std::string addr = (addrVal.type() == str_type) ? TrimAscii(addrVal.get_str()) : "";
        std::string cleanLbl = (lblVal.type() == str_type) ? SanitizeLabel(lblVal.get_str()) : "";

        if (!IsValidBase58Address(addr)) {
            SendJsonError(clientSock, 400, "Invalid XCCX address format.");
            closesocket(clientSock);
            return;
        }

        std::string saveErr;
        Object snapshot;
        bool saved = false;
        {
            LOCK(cs_phoenixLabels);
            EnsureLabelsLoadedLocked();
            if (cleanLbl.empty()) {
                g_mapLabels.erase(addr);
            } else {
                g_mapLabels[addr] = cleanLbl;
            }
            saved = SaveLabelsLocked(saveErr);
            if (saved) {
                for (std::map<std::string, std::string>::const_iterator it = g_mapLabels.begin(); it != g_mapLabels.end(); ++it) {
                    snapshot.push_back(Pair(it->first, it->second));
                }
            }
        }

        if (!saved) {
            SendJsonError(clientSock, 500, saveErr);
        } else {
            Object resp;
            resp.push_back(Pair("ok", true));
            resp.push_back(Pair("labels", Value(snapshot)));
            SendJsonResponse(clientSock, 200, Value(resp));
        }
        closesocket(clientSock);
        return;
    }

    if (req.path == "/api/shutdown") {
        const Value& confVal = find_value(bodyObj, "confirm");
        if (confVal.type() != bool_type || !confVal.get_bool()) {
            SendJsonError(clientSock, 400, "Explicit confirm: true required for safe shutdown.");
            closesocket(clientSock);
            return;
        }
        Object resp;
        resp.push_back(Pair("ok", true));
        resp.push_back(Pair("message", "Daemon stopping gracefully."));
        SendJsonResponse(clientSock, 200, Value(resp));
        closesocket(clientSock);
        StartShutdown();
        return;
    }

    if (req.path == "/api/rpc") {
        const Value& methVal = find_value(bodyObj, "method");
        const Value& paramsVal = find_value(bodyObj, "params");
        std::string method = (methVal.type() == str_type) ? TrimAscii(methVal.get_str()) : "";
        if (!IsRpcAllowed(method)) {
            SendJsonError(clientSock, 403, "RPC method '" + method + "' is not permitted by PhoeniX.");
            closesocket(clientSock);
            return;
        }
        if (paramsVal.type() != array_type) {
            SendJsonError(clientSock, 400, "RPC params must be a JSON array.");
            closesocket(clientSock);
            return;
        }
        Value rpcRes;
        std::string rpcErr;
        if (!ExecuteInProcessRpc(method, paramsVal.get_array(), rpcRes, rpcErr)) {
            SendJsonError(clientSock, 502, rpcErr);
        } else {
            Object resp;
            resp.push_back(Pair("result", rpcRes));
            SendJsonResponse(clientSock, 200, Value(resp));
        }
        closesocket(clientSock);
        return;
    }

    if (req.path == "/api/smsg/state") {
        HandleSmsgState(clientSock);
        closesocket(clientSock);
        return;
    }

    if (req.path == "/api/smsg/send") {
        const Value& toVal = find_value(bodyObj, "to");
        const Value& fromVal = find_value(bodyObj, "from");
        const Value& msgVal = find_value(bodyObj, "message");
        const Value& anonVal = find_value(bodyObj, "anon");

        std::string toAddr = (toVal.type() == str_type) ? TrimAscii(toVal.get_str()) : "";
        std::string fromAddr = (fromVal.type() == str_type) ? TrimAscii(fromVal.get_str()) : "";
        std::string message = (msgVal.type() == str_type) ? msgVal.get_str() : "";
        bool anon = (anonVal.type() == bool_type) && anonVal.get_bool();

        if (toAddr.empty() || message.empty() || message.size() > 3950) {
            SendJsonError(clientSock, 400, "Invalid recipient or message length.");
            closesocket(clientSock);
            return;
        }

        Array rpcParams;
        std::string rpcMethod;
        if (anon) {
            rpcMethod = "smsgsendanon";
            rpcParams.push_back(toAddr);
            rpcParams.push_back(message);
        } else {
            if (fromAddr.empty()) {
                SendJsonError(clientSock, 400, "Sender address required for non-anonymous SMSG.");
                closesocket(clientSock);
                return;
            }
            rpcMethod = "smsgsend";
            rpcParams.push_back(fromAddr);
            rpcParams.push_back(toAddr);
            rpcParams.push_back(message);
        }

        Value rpcRes;
        std::string rpcErr;
        if (!ExecuteInProcessRpc(rpcMethod, rpcParams, rpcRes, rpcErr)) {
            SendJsonError(clientSock, 502, rpcErr);
        } else {
            if (rpcRes.type() == obj_type) {
                const Value& innerErr = find_value(rpcRes.get_obj(), "error");
                if (innerErr.type() == str_type && !innerErr.get_str().empty()) {
                    SendJsonError(clientSock, 400, innerErr.get_str());
                    closesocket(clientSock);
                    return;
                }
            }
            Object resp;
            resp.push_back(Pair("ok", true));
            resp.push_back(Pair("result", rpcRes));
            SendJsonResponse(clientSock, 200, Value(resp));
        }
        closesocket(clientSock);
        return;
    }

    if (req.path == "/api/smsg/pubkey") {
        const Value& addrVal = find_value(bodyObj, "address");
        std::string addr = (addrVal.type() == str_type) ? TrimAscii(addrVal.get_str()) : "";
        if (addr.empty()) {
            SendJsonError(clientSock, 400, "Address required.");
            closesocket(clientSock);
            return;
        }
        Array rpcParams;
        rpcParams.push_back(addr);
        Value rpcRes;
        std::string rpcErr;
        if (!ExecuteInProcessRpc("smsggetpubkey", rpcParams, rpcRes, rpcErr)) {
            SendJsonError(clientSock, 502, rpcErr);
        } else {
            Value pubVal = Value::null;
            Value msgVal = Value::null;
            if (rpcRes.type() == obj_type) {
                pubVal = find_value(rpcRes.get_obj(), "compressed public key");
                msgVal = find_value(rpcRes.get_obj(), "message");
            }
            Object resp;
            resp.push_back(Pair("pubkey", pubVal));
            resp.push_back(Pair("message", msgVal));
            SendJsonResponse(clientSock, 200, Value(resp));
        }
        closesocket(clientSock);
        return;
    }

    if (req.path == "/api/smsg/addkey") {
        const Value& addrVal = find_value(bodyObj, "address");
        const Value& pubVal = find_value(bodyObj, "pubkey");
        std::string addr = (addrVal.type() == str_type) ? TrimAscii(addrVal.get_str()) : "";
        std::string pub = (pubVal.type() == str_type) ? TrimAscii(pubVal.get_str()) : "";
        if (addr.empty() || pub.empty()) {
            SendJsonError(clientSock, 400, "Address and compressed public key required.");
            closesocket(clientSock);
            return;
        }
        Array rpcParams;
        rpcParams.push_back(addr);
        rpcParams.push_back(pub);
        Value rpcRes;
        std::string rpcErr;
        if (!ExecuteInProcessRpc("smsgaddkey", rpcParams, rpcRes, rpcErr)) {
            SendJsonError(clientSock, 502, rpcErr);
        } else {
            std::string text = "Done.";
            if (rpcRes.type() == obj_type) {
                const Value& reason = find_value(rpcRes.get_obj(), "reason");
                const Value& res = find_value(rpcRes.get_obj(), "result");
                if (reason.type() == str_type && !reason.get_str().empty()) text = reason.get_str();
                else if (res.type() == str_type && !res.get_str().empty()) text = res.get_str();
            }
            Object resp;
            resp.push_back(Pair("result", text));
            SendJsonResponse(clientSock, 200, Value(resp));
        }
        closesocket(clientSock);
        return;
    }

    SendJsonError(clientSock, 404, "Unknown API endpoint.");
    closesocket(clientSock);
}

static void ThreadPhoenixClientWorker(void* parg)
{
    SOCKET* pSock = static_cast<SOCKET*>(parg);
    SOCKET s = *pSock;
    delete pSock;
    HandleClientConnection(s);
}

static void ThreadPhoenixAcceptLoop(void* parg)
{
    RenameThread("phoenix-ui");
    while (!g_fPhoenixStop && !fShutdown) {
        SOCKET listenSock = g_hListenSocket;
        if (listenSock == INVALID_SOCKET) break;

        struct sockaddr_in clientAddr;
        socklen_t addrLen = sizeof(clientAddr);
        SOCKET clientSock = accept(listenSock, reinterpret_cast<struct sockaddr*>(&clientAddr), &addrLen);
        if (clientSock == INVALID_SOCKET) {
            if (g_fPhoenixStop || fShutdown) break;
            MilliSleep(50);
            continue;
        }

        SOCKET* pSock = new SOCKET(clientSock);
        if (!NewThread(ThreadPhoenixClientWorker, pSock)) {
            delete pSock;
            closesocket(clientSock);
        }
    }
}

static std::string IssueFreshLaunchUrl()
{
    std::string bootTok = GenerateRandomTokenHex(32);
    int boundPort = 0;
    {
        LOCK(cs_phoenixState);
        g_strBootToken = bootTok;
        g_fBootConsumed = false;
        g_nBootIssuedAt = GetTime();
        boundPort = g_nListenPort;
    }
    std::ostringstream url;
    url << "http://127.0.0.1:" << boundPort << "/auth?token=" << bootTok;
    return url.str();
}

static void OpenSystemBrowser(const std::string& url)
{
    // Default to a dedicated chromeless app window (no address bar, tabs, or browser menu).
    // Pass -phoenixtab to force opening inside a normal browser tab instead.
    const bool fForceTab = GetBoolArg("-phoenixtab", false);

#ifdef WIN32
    // Keep the ephemeral browser shell profile in host %TEMP% (never on the USB drive)
    // so zero Chromium cache bloat is written to flash storage. No keys or secrets live here.
    std::string profileStr;
    char tmpBuf[MAX_PATH] = {0};
    DWORD tmpLen = GetTempPathA(MAX_PATH, tmpBuf);
    if (tmpLen > 0 && tmpLen < MAX_PATH) {
        profileStr = std::string(tmpBuf, tmpLen);
        if (!profileStr.empty() && profileStr[profileStr.size() - 1] != '\\' && profileStr[profileStr.size() - 1] != '/') {
            profileStr.push_back('\\');
        }
        profileStr += "XCCX-PhoeniX-UI";
    }
    const bool fSafeProfile = (!profileStr.empty() && profileStr.find('"') == std::string::npos);
    if (!fForceTab) {
        std::vector<std::string> candidates;
        const char* pf86 = std::getenv("ProgramFiles(x86)");
        const char* pf64 = std::getenv("ProgramFiles");
        const char* localApp = std::getenv("LOCALAPPDATA");
        if (pf86) candidates.push_back(std::string(pf86) + "\\Microsoft\\Edge\\Application\\msedge.exe");
        if (pf64) candidates.push_back(std::string(pf64) + "\\Microsoft\\Edge\\Application\\msedge.exe");
        if (pf64) candidates.push_back(std::string(pf64) + "\\Google\\Chrome\\Application\\chrome.exe");
        if (pf86) candidates.push_back(std::string(pf86) + "\\Google\\Chrome\\Application\\chrome.exe");
        if (localApp) candidates.push_back(std::string(localApp) + "\\Google\\Chrome\\Application\\chrome.exe");
        if (pf64) candidates.push_back(std::string(pf64) + "\\BraveSoftware\\Brave-Browser\\Application\\brave.exe");
        if (localApp) candidates.push_back(std::string(localApp) + "\\BraveSoftware\\Brave-Browser\\Application\\brave.exe");

        for (size_t i = 0; i < candidates.size(); ++i) {
            DWORD attrs = GetFileAttributesA(candidates[i].c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
                continue;
            }
            std::ostringstream cmd;
            cmd << "\"" << candidates[i] << "\""
                << " \"--app=" << url << "\""
                << " --window-size=1280,840"
                << " --no-first-run --no-default-browser-check"
                << " --disable-extensions --disable-sync";
            if (fSafeProfile) {
                cmd << " --user-data-dir=\"" << profileStr << "\"";
            }
            std::string cmdStr = cmd.str();
            std::vector<char> cmdBuf(cmdStr.begin(), cmdStr.end());
            cmdBuf.push_back('\0');

            STARTUPINFOA si;
            PROCESS_INFORMATION pi;
            std::memset(&si, 0, sizeof(si));
            std::memset(&pi, 0, sizeof(pi));
            si.cb = sizeof(si);

            if (CreateProcessA(
                    candidates[i].c_str(),
                    &cmdBuf[0],
                    NULL, NULL, FALSE,
                    DETACHED_PROCESS,
                    NULL, NULL,
                    &si, &pi)) {
                CloseHandle(pi.hProcess);
                CloseHandle(pi.hThread);
                return;
            }
        }
    }
    ShellExecuteA(NULL, "open", url.c_str(), NULL, NULL, SW_SHOWNORMAL);
#elif defined(__APPLE__)
    const char* tmpEnv = std::getenv("TMPDIR");
    std::string profileStr = (tmpEnv && tmpEnv[0] != '\0') ? std::string(tmpEnv) : std::string("/tmp/");
    if (!profileStr.empty() && profileStr[profileStr.size() - 1] != '/') {
        profileStr.push_back('/');
    }
    profileStr += "XCCX-PhoeniX-UI";

    if (!fForceTab) {
        const char* appBrowsers[] = {
            "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
            "/Applications/Microsoft Edge.app/Contents/MacOS/Microsoft Edge",
            "/Applications/Brave Browser.app/Contents/MacOS/Brave Browser",
            NULL
        };
        for (int i = 0; appBrowsers[i] != NULL; ++i) {
            if (access(appBrowsers[i], X_OK) == 0) {
                std::string appArg = "--app=" + url;
                std::string userDirArg = "--user-data-dir=" + profileStr;
                pid_t pid = fork();
                if (pid == 0) {
                    char* const argv[] = {
                        const_cast<char*>(appBrowsers[i]),
                        const_cast<char*>(appArg.c_str()),
                        const_cast<char*>("--window-size=1280,840"),
                        const_cast<char*>("--no-first-run"),
                        const_cast<char*>("--no-default-browser-check"),
                        const_cast<char*>("--disable-extensions"),
                        const_cast<char*>("--disable-sync"),
                        const_cast<char*>(userDirArg.c_str()),
                        NULL
                    };
                    execv(appBrowsers[i], argv);
                    _exit(127);
                }
                return;
            }
        }
    }
    pid_t pid = fork();
    if (pid == 0) {
        char* const argv[] = { const_cast<char*>("open"), const_cast<char*>(url.c_str()), NULL };
        execvp("open", argv);
        _exit(127);
    }
#else
    const char* tmpEnv = std::getenv("TMPDIR");
    std::string profileStr = (tmpEnv && tmpEnv[0] != '\0') ? std::string(tmpEnv) : std::string("/tmp/");
    if (!profileStr.empty() && profileStr[profileStr.size() - 1] != '/') {
        profileStr.push_back('/');
    }
    profileStr += "XCCX-PhoeniX-UI";

    if (!fForceTab) {
        const char* appBrowsers[] = { "google-chrome", "chromium", "chromium-browser", "microsoft-edge", "brave-browser", NULL };
        std::string appArg = "--app=" + url;
        std::string userDirArg = "--user-data-dir=" + profileStr;
        pid_t pid = fork();
        if (pid == 0) {
            for (int i = 0; appBrowsers[i] != NULL; ++i) {
                char* const argv[] = {
                    const_cast<char*>(appBrowsers[i]),
                    const_cast<char*>(appArg.c_str()),
                    const_cast<char*>("--window-size=1280,840"),
                    const_cast<char*>("--no-first-run"),
                    const_cast<char*>("--no-default-browser-check"),
                    const_cast<char*>("--disable-extensions"),
                    const_cast<char*>("--disable-sync"),
                    const_cast<char*>(userDirArg.c_str()),
                    NULL
                };
                execvp(appBrowsers[i], argv);
            }
            char* const fallback[] = { const_cast<char*>("xdg-open"), const_cast<char*>(url.c_str()), NULL };
            execvp("xdg-open", fallback);
            _exit(127);
        }
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        char* const argv[] = { const_cast<char*>("xdg-open"), const_cast<char*>(url.c_str()), NULL };
        execvp("xdg-open", argv);
        _exit(127);
    }
#endif
}

} // namespace

boost::filesystem::path GetExecutableDirectory()
{
#ifdef WIN32
    char pathBuf[MAX_PATH] = {0};
    DWORD len = GetModuleFileNameA(NULL, pathBuf, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        return boost::filesystem::path(pathBuf).parent_path();
    }
#elif defined(__APPLE__)
    char pathBuf[PATH_MAX] = {0};
    uint32_t size = sizeof(pathBuf);
    if (_NSGetExecutablePath(pathBuf, &size) == 0) {
        boost::system::error_code ec;
        boost::filesystem::path canonical = boost::filesystem::canonical(boost::filesystem::path(pathBuf), ec);
        if (!ec) return canonical.parent_path();
        return boost::filesystem::path(pathBuf).parent_path();
    }
#else
    char pathBuf[PATH_MAX] = {0};
    ssize_t len = readlink("/proc/self/exe", pathBuf, sizeof(pathBuf) - 1);
    if (len > 0) {
        pathBuf[len] = '\0';
        return boost::filesystem::path(pathBuf).parent_path();
    }
#endif
    return boost::filesystem::current_path();
}

bool ConfigurePortableDataDir(bool fDefaultPortable)
{
    g_fPortableActive = false;
    if (mapArgs.count("-datadir")) {
        return false;
    }
    if (!GetBoolArg("-portable", fDefaultPortable)) {
        return false;
    }

    boost::filesystem::path exeDir = GetExecutableDirectory();
    boost::filesystem::path targetDir = exeDir / "data";
    bool isPortable = true;
#ifdef WIN32
    std::string resolvedDirStr;
    if (!ResolvePhoenixWindowsDataDir(exeDir.string(), resolvedDirStr, isPortable)) {
        ExitProcess(0);
    }
    targetDir = boost::filesystem::path(resolvedDirStr);
    if (!GetBoolArg("-phoenixnobrowser", false) && TryReopenExistingPhoenixInstance(targetDir.string())) {
        ExitProcess(0);
    }
#endif
    boost::system::error_code ec;
    boost::filesystem::create_directories(targetDir, ec);
    if (ec || !boost::filesystem::is_directory(targetDir)) {
        fprintf(stderr, "  [!] Warning: could not create data folder %s (%s)\n",
                targetDir.string().c_str(), ec.message().c_str());
        return false;
    }

    mapArgs["-datadir"] = targetDir.string();
    g_fPortableActive = isPortable;
    return true;
}

bool IsPortableModeActive()
{
    return g_fPortableActive;
}

bool StartPhoenixUI()
{
#ifdef WIN32
    WSADATA wsadata;
    WSAStartup(MAKEWORD(2, 2), &wsadata);
#endif

    int basePort = static_cast<int>(GetArg("-phoenixport", 33180));
    if (basePort < 1024 || basePort > 65000) basePort = 33180;

    SOCKET listenSock = INVALID_SOCKET;
    int boundPort = 0;

    for (int port = basePort; port < basePort + 20; ++port) {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) continue;

        int reuse = 1;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

        struct sockaddr_in addr;
        std::memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(static_cast<unsigned short>(port));

        if (bind(s, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0 && listen(s, 32) == 0) {
            listenSock = s;
            boundPort = port;
            break;
        }
        closesocket(s);
    }

    if (listenSock == INVALID_SOCKET) {
        fprintf(stderr, "  [!] PhoeniX UI: failed to bind 127.0.0.1:%d-%d\n", basePort, basePort + 19);
        return false;
    }

    std::string bootTok = GenerateRandomTokenHex(32);
    std::string sessTok = GenerateRandomTokenHex(32);

    {
        LOCK(cs_phoenixState);
        g_fPhoenixStop = false;
        g_hListenSocket = listenSock;
        g_nListenPort = boundPort;
        g_strBootToken = bootTok;
        g_strSessionToken = sessTok;
        g_fBootConsumed = false;
        g_nBootIssuedAt = GetTime();
    }

    if (!NewThread(ThreadPhoenixAcceptLoop, NULL)) {
        closesocket(listenSock);
        LOCK(cs_phoenixState);
        g_hListenSocket = INVALID_SOCKET;
        return false;
    }

    std::ostringstream url;
    url << "http://127.0.0.1:" << boundPort << "/auth?token=" << bootTok;
    std::string launchUrl = url.str();

    fprintf(stderr, "  [+] XCCX Embedded UI active on http://127.0.0.1:%d/\n", boundPort);
    fprintf(stderr, "  [+] Data Directory: %s%s\n", GetDataDir().string().c_str(), g_fPortableActive ? " (Portable USB mode)" : "");
    fprintf(stderr, "  [+] One-time launch URL: %s\n", launchUrl.c_str());

    if (!GetBoolArg("-phoenixnobrowser", false)) {
#ifdef WIN32
        // Start lightweight native Win32 system tray controller (opens default browser,
        // allows one-click reopen or Safe Shutdown to flush wallet.dat before USB eject).
        if (!StartPhoenixWin32Window(launchUrl, GetDataDir().string(), &OpenSystemBrowser, &IssueFreshLaunchUrl)) {
            OpenSystemBrowser(launchUrl);
        }
#else
        OpenSystemBrowser(launchUrl);
#endif
    }
    return true;
}

void StopPhoenixUI()
{
    g_fPhoenixStop = true;
#ifdef WIN32
    StopPhoenixWin32Window();
#endif
    SOCKET s = INVALID_SOCKET;
    {
        LOCK(cs_phoenixState);
        s = g_hListenSocket;
        g_hListenSocket = INVALID_SOCKET;
    }
    if (s != INVALID_SOCKET) {
#ifdef WIN32
        shutdown(s, SD_BOTH);
#else
        shutdown(s, SHUT_RDWR);
#endif
        closesocket(s);
    }
}
