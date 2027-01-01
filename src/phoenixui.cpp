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
//    (includes Coin Control raw-tx & Console wallet RPCs; gates shutdown via /api/shutdown).
//  - Static UI assets served directly from compiled-in phoenix_assets.h (zero disk paths).
//  - Browser opened safely via ShellExecuteA (Windows) or fork/execvp (macOS/Linux) — never system().

#ifndef WIN32
#include <unistd.h>
#include <limits.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#endif

#include "compat.h"

#ifdef WIN32
#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#endif

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include "phoenixui.h"
#include "phoenix_win32.h"
#include "phoenix_assets.h"
#include "bitcoinrpc.h"
#include "init.h"
#include "main.h"
#include "sync.h"
#include "ui_interface.h"
#include "util.h"

#include <openssl/rand.h>
#include <openssl/sha.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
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
static bool g_fResyncTriggered = false;

#ifdef WIN32
static boost::signals2::connection g_connSplashMessage;
static boost::signals2::connection g_connSplashProgress;
static boost::signals2::connection g_connWin32MsgBox;
static bool g_fPortBindAlertShown = false;

static void OnPhoenixSplashInitMessage(const std::string& message)
{
    UpdatePhoenixWin32SplashMessage(message);
}

static void OnPhoenixSplashInitProgress(int nProgress)
{
    UpdatePhoenixWin32SplashProgress(nProgress);
}

static void OnPhoenixWin32MessageBox(const std::string& message, const std::string& caption, int style)
{
    StopPhoenixWin32Splash();

    std::string lower = message;
    for (size_t i = 0; i < lower.size(); ++i) {
        lower[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(lower[i])));
    }

    bool isBindErr = (lower.find("unable to bind to") != std::string::npos);
    bool isListenErr = (lower.find("failed to listen on any port") != std::string::npos);
    bool isLockErr = (lower.find("cannot obtain a lock on data directory") != std::string::npos);

    // Avoid showing two consecutive alerts for the same port conflict (Bind() + Failed to listen)
    if (isListenErr && g_fPortBindAlertShown) {
        return;
    }

    std::string title = caption.empty() ? "XCCX PhoeniX - Startup Error" : ("XCCX PhoeniX - " + caption);
    std::string body = message;
    bool isWarning = ((style & CClientUIInterface::ICON_WARNING) != 0) &&
                     ((style & CClientUIInterface::ICON_ERROR) == 0);

    if (isBindErr || isListenErr) {
        g_fPortBindAlertShown = true;
        title = "XCCX PhoeniX - Port Conflict Detected";
        body =
            "Another BlockChainCoinX wallet (such as Core Qt) is already using the P2P network port on this computer.\n\n"
            "Details:\n" + message + "\n\n"
            "How to resolve:\n"
            "  - Close the other BlockChainCoinX wallet and relaunch PhoeniX, OR\n"
            "  - Launch PhoeniX with -listen=0 to run alongside Core Qt using outbound peers, OR\n"
            "  - Set a different port with -port=<number> in blockchaincoinx.conf.";
        isWarning = false;
    } else if (isLockErr) {
        title = "XCCX PhoeniX - Data Directory Locked";
        body =
            message + "\n\n"
            "If you just closed PhoeniX, wait a few seconds for wallet.dat to finish flushing and try again.";
        isWarning = true;
    }

    ShowPhoenixWin32Alert(title, body, isWarning);
}

static bool ProbePhoenixP2PPortConflict(const boost::filesystem::path& dataDir)
{
    bool listenEnabled = true;
    bool isTestNet = GetBoolArg("-testnet", false);
    int port = isTestNet ? 43090 : 33090;

    // Respect blockchaincoinx.conf settings (listen=0, connect=..., proxy=..., port=..., testnet=1)
    boost::filesystem::path confPath = dataDir / GetArg("-conf", "blockchaincoinx.conf");
    std::ifstream ifs(confPath.string().c_str());
    if (ifs.good()) {
        std::string line;
        while (std::getline(ifs, line)) {
            size_t hashPos = line.find('#');
            if (hashPos != std::string::npos) line.erase(hashPos);
            size_t eqPos = line.find('=');
            if (eqPos == std::string::npos) continue;

            std::string key = line.substr(0, eqPos);
            std::string val = line.substr(eqPos + 1);
            // Trim ASCII whitespace
            while (!key.empty() && std::isspace(static_cast<unsigned char>(key[0]))) key.erase(0, 1);
            while (!key.empty() && std::isspace(static_cast<unsigned char>(key[key.size() - 1]))) key.erase(key.size() - 1);
            while (!val.empty() && std::isspace(static_cast<unsigned char>(val[0]))) val.erase(0, 1);
            while (!val.empty() && std::isspace(static_cast<unsigned char>(val[val.size() - 1]))) val.erase(val.size() - 1);
            for (size_t i = 0; i < key.size(); ++i) {
                key[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(key[i])));
            }

            if (key == "testnet" && !mapArgs.count("-testnet") && (val == "1" || val == "true")) {
                isTestNet = true;
                port = 43090;
            } else if (key == "listen" && (val == "0" || val == "false")) {
                listenEnabled = false;
            } else if ((key == "connect" || key == "proxy") && !val.empty()) {
                listenEnabled = false;
            } else if (key == "port") {
                int p = std::atoi(val.c_str());
                if (p > 0 && p <= 65535) port = p;
            }
        }
    }

    if (mapArgs.count("-bind") && !mapMultiArgs["-bind"].empty()) {
        // Explicit -bind address: let AppInit2 handle and report via OnPhoenixWin32MessageBox
        return true;
    }
    if (mapArgs.count("-connect") || mapArgs.count("-proxy")) {
        listenEnabled = false;
    }
    if (mapArgs.count("-listen")) {
        listenEnabled = GetBoolArg("-listen", true);
    }
    if (mapArgs.count("-port")) {
        port = static_cast<int>(GetArg("-port", port));
    }

    if (!listenEnabled || port <= 0 || port > 65535) {
        return true;
    }

    WSADATA wsadata;
    if (WSAStartup(MAKEWORD(2, 2), &wsadata) != 0) {
        return true;
    }

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        return true;
    }

    struct sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<unsigned short>(port));

    bool inUse = false;
    if (::bind(s, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        int err = WSAGetLastError();
        if (err == WSAEADDRINUSE || err == WSAEACCES) {
            inUse = true;
        }
    }
    closesocket(s);

    if (!inUse) {
        return true;
    }

    if (ConfirmPhoenixWin32PortConflict(port)) {
        mapArgs["-listen"] = "0";
        return true;
    }
    return false;
}

static void StartPhoenixStartupSplashIfEnabled(bool fDefaultUi, const boost::filesystem::path& dataDir)
{
    if (mapArgs.count("-?") || mapArgs.count("--help")) {
        return;
    }
    if (!GetBoolArg("-phoenixui", fDefaultUi)) {
        return;
    }
    if (GetBoolArg("-phoenixnobrowser", false)) {
        return;
    }

    // Always connect the native Win32 alert handler so -mwindows builds NEVER fail silently
    g_fPortBindAlertShown = false;
    if (!g_connWin32MsgBox.connected()) {
        g_connWin32MsgBox = uiInterface.ThreadSafeMessageBox.connect(&OnPhoenixWin32MessageBox, boost::signals2::at_front);
    }

    // Pre-flight check for P2P port conflict (e.g. Core Qt already running on 33090)
    if (!ProbePhoenixP2PPortConflict(dataDir)) {
        g_connWin32MsgBox.disconnect();
        ExitProcess(0);
    }

    if (GetBoolArg("-min", false) || !GetBoolArg("-splash", true)) {
        return;
    }
    if (kPhoenixSplashPngSize == 0) {
        return;
    }
    if (StartPhoenixWin32Splash(kPhoenixSplashPngData, kPhoenixSplashPngSize)) {
        g_connSplashMessage = uiInterface.InitMessage.connect(&OnPhoenixSplashInitMessage);
        g_connSplashProgress = uiInterface.InitProgress.connect(&OnPhoenixSplashInitProgress);
    }
}

static void ClosePhoenixStartupSplash()
{
    g_connSplashMessage.disconnect();
    g_connSplashProgress.disconnect();
    StopPhoenixWin32Splash();
}

static void DisconnectPhoenixWin32Alerts()
{
    g_connWin32MsgBox.disconnect();
}
#endif

static const char* kDefaultCoreBootstrapUrl =
    "https://139.180.174.204/bootstrap/xccx-core-latest.tar.gz";

static bool IsValidLocalBootstrapArchivePath(const std::string& rawPath, std::string& errOut);
static bool FindSiblingSha256File(const boost::filesystem::path& archivePath, boost::filesystem::path& shaOut, std::string& hexOut);
static bool PickLocalBootstrapArchiveFile(std::string& pathOut, std::string& errOut);
static bool ParseExpectedSha256Hex(const std::string& text, std::string& hexOut);
static Object BuildBlockIntervalsObject();
static void WriteBootstrapStatusFile(
    const boost::filesystem::path& dataDir,
    const std::string& phase,
    double percent,
    int64_t bytesDone,
    int64_t bytesTotal,
    int64_t etaSec,
    const std::string& message);
static bool SpawnBootstrapResyncWorker(
    const std::string& dataDir,
    const std::string& mode,
    const std::string& url,
    const std::string& localFile,
    const std::string& expectedSha,
    int port,
    std::string& errOut);
static void RunPhoenixBootstrapWorker();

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

static const size_t kMaxConfigFileBytes = 64 * 1024;
static CCriticalSection cs_phoenixConfig;

static bool ReadActiveConfigFile(std::string& pathOut, std::string& contentOut, bool& existsOut, std::string& errOut)
{
    LOCK(cs_phoenixConfig);
    boost::filesystem::path confPath = GetConfigFile();
    pathOut = confPath.string();
    contentOut.clear();
    existsOut = false;

    boost::system::error_code ec;
    if (!boost::filesystem::exists(confPath, ec)) {
        return true;
    }
    if (!boost::filesystem::is_regular_file(confPath, ec)) {
        errOut = "Config path is not a regular file.";
        return false;
    }
    boost::uintmax_t fsize = boost::filesystem::file_size(confPath, ec);
    if (ec || fsize > kMaxConfigFileBytes) {
        errOut = "blockchaincoinx.conf exceeds the 64 KB editor limit.";
        return false;
    }

    std::ifstream ifs(confPath.string().c_str(), std::ios::in | std::ios::binary);
    if (!ifs.is_open()) {
        errOut = "Unable to open blockchaincoinx.conf for reading.";
        return false;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    std::string raw = oss.str();
    if (raw.size() >= 3 &&
        static_cast<unsigned char>(raw[0]) == 0xEF &&
        static_cast<unsigned char>(raw[1]) == 0xBB &&
        static_cast<unsigned char>(raw[2]) == 0xBF) {
        raw.erase(0, 3);
    }

    std::string normalized;
    normalized.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\r') {
            if (i + 1 < raw.size() && raw[i + 1] == '\n') continue;
            normalized.push_back('\n');
        } else {
            normalized.push_back(raw[i]);
        }
    }

    existsOut = true;
    contentOut = normalized;
    return true;
}

static bool WriteActiveConfigFile(const std::string& rawContent, std::string& pathOut, size_t& bytesOut, std::string& errOut)
{
    LOCK(cs_phoenixConfig);
    if (rawContent.size() > kMaxConfigFileBytes) {
        errOut = "Config file content exceeds 64 KB limit.";
        return false;
    }

    std::string normalized;
    normalized.reserve(rawContent.size() + 1);
    for (size_t i = 0; i < rawContent.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(rawContent[i]);
        if (c == '\r') {
            if (i + 1 < rawContent.size() && rawContent[i + 1] == '\n') continue;
            normalized.push_back('\n');
            continue;
        }
        if (c == '\0' || c == 0x7F || (c < 0x20 && c != '\n' && c != '\t')) {
            errOut = "Config contains invalid control characters.";
            return false;
        }
        normalized.push_back(static_cast<char>(c));
    }
    if (!normalized.empty() && normalized[normalized.size() - 1] != '\n') {
        normalized.push_back('\n');
    }

    boost::filesystem::path confPath = GetConfigFile();
    pathOut = confPath.string();
    boost::filesystem::path parentDir = confPath.parent_path();
    boost::system::error_code ec;
    if (!parentDir.empty() && !boost::filesystem::exists(parentDir, ec)) {
        boost::filesystem::create_directories(parentDir, ec);
    }

    // Preserve previous config in blockchaincoinx.conf.bak if one already existed
    if (boost::filesystem::exists(confPath, ec) && boost::filesystem::is_regular_file(confPath, ec)) {
        std::ifstream oldIn(confPath.string().c_str(), std::ios::in | std::ios::binary);
        if (oldIn.is_open()) {
            std::ostringstream oldBuf;
            oldBuf << oldIn.rdbuf();
            std::string oldStr = oldBuf.str();
            boost::filesystem::path bakPath = confPath;
            bakPath += ".bak";
            FILE* bakFp = std::fopen(bakPath.string().c_str(), "wb");
            if (bakFp) {
                if (!oldStr.empty()) {
                    std::fwrite(oldStr.data(), 1, oldStr.size(), bakFp);
                }
                FileCommit(bakFp);
                std::fclose(bakFp);
#ifndef WIN32
                chmod(bakPath.string().c_str(), 0600);
#endif
            }
        }
    }

    boost::filesystem::path tmpPath = confPath;
    tmpPath += ".tmp";
    {
        FILE* fp = std::fopen(tmpPath.string().c_str(), "wb");
        if (!fp) {
            errOut = "Unable to open temporary config file for writing.";
            return false;
        }
        size_t written = normalized.empty() ? 0 : std::fwrite(normalized.data(), 1, normalized.size(), fp);
        FileCommit(fp);
        std::fclose(fp);
        if (written != normalized.size()) {
            boost::filesystem::remove(tmpPath, ec);
            errOut = "Short write while saving blockchaincoinx.conf.";
            return false;
        }
    }
#ifndef WIN32
    chmod(tmpPath.string().c_str(), 0600);
#endif
    if (!RenameOver(tmpPath, confPath)) {
        boost::filesystem::remove(tmpPath, ec);
        errOut = "Atomic rename failed for blockchaincoinx.conf.";
        return false;
    }
#ifndef WIN32
    chmod(confPath.string().c_str(), 0600);
#endif
    bytesOut = normalized.size();
    return true;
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
    allowed.insert("help");
    allowed.insert("getinfo");
    allowed.insert("getstakinginfo");
    allowed.insert("getpeerinfo");
    allowed.insert("getconnectioncount");
    allowed.insert("getdifficulty");
    allowed.insert("getcheckpoint");
    allowed.insert("getmininginfo");
    allowed.insert("getnettotals");
    allowed.insert("getblockcount");
    allowed.insert("getblockhash");
    allowed.insert("getbestblockhash");
    allowed.insert("getblock");
    allowed.insert("getblockbynumber");
    allowed.insert("getrawmempool");
    allowed.insert("getrawtransaction");
    allowed.insert("decoderawtransaction");
    allowed.insert("createrawtransaction");
    allowed.insert("signrawtransaction");
    allowed.insert("sendrawtransaction");
    allowed.insert("getbalance");
    allowed.insert("listaccounts");
    allowed.insert("getaddressesbyaccount");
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
    allowed.insert("dumpprivkey");
    allowed.insert("importprivkey");
    allowed.insert("dumpwallet");
    allowed.insert("importwallet");
    allowed.insert("backupwallet");
    allowed.insert("checkwallet");
    allowed.insert("repairwallet");
    allowed.insert("addnode");
    allowed.insert("getaddednodeinfo");
    allowed.insert("signmessage");
    allowed.insert("verifymessage");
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

        if (req.method == "GET" && req.path == "/api/resync-status") {
            Object resp;
            resp.push_back(Pair("resyncWorker", false));
            resp.push_back(Pair("stopping", g_fResyncTriggered));
            resp.push_back(Pair("bootstrapStatus", LoadBootstrapStatusValue()));
            SendJsonResponse(clientSock, 200, Value(resp));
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
        resp.push_back(Pair("blockIntervals", Value(BuildBlockIntervalsObject())));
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

    if (req.path == "/api/config/read") {
        std::string confPathStr;
        std::string confContent;
        bool confExists = false;
        std::string confErr;
        if (!ReadActiveConfigFile(confPathStr, confContent, confExists, confErr)) {
            SendJsonError(clientSock, 500, confErr);
        } else {
            Object resp;
            resp.push_back(Pair("ok", true));
            resp.push_back(Pair("path", confPathStr));
            resp.push_back(Pair("exists", confExists));
            resp.push_back(Pair("content", confContent));
            resp.push_back(Pair("canAutoRestart", true));
            SendJsonResponse(clientSock, 200, Value(resp));
        }
        closesocket(clientSock);
        return;
    }

    if (req.path == "/api/config/write") {
        const Value& contentVal = find_value(bodyObj, "content");
        if (contentVal.type() != str_type) {
            SendJsonError(clientSock, 400, "Config content must be a string.");
            closesocket(clientSock);
            return;
        }
        std::string confPathStr;
        size_t bytesWritten = 0;
        std::string confErr;
        if (!WriteActiveConfigFile(contentVal.get_str(), confPathStr, bytesWritten, confErr)) {
            SendJsonError(clientSock, 400, confErr);
        } else {
            Object resp;
            resp.push_back(Pair("ok", true));
            resp.push_back(Pair("path", confPathStr));
            resp.push_back(Pair("bytesWritten", static_cast<boost::int64_t>(bytesWritten)));
            resp.push_back(Pair("message", "Saved blockchaincoinx.conf cleanly (previous copy backed up to .bak)."));
            SendJsonResponse(clientSock, 200, Value(resp));
        }
        closesocket(clientSock);
        return;
    }

    if (req.path == "/api/restart") {
        const Value& confVal = find_value(bodyObj, "confirm");
        if (confVal.type() != bool_type || !confVal.get_bool()) {
            SendJsonError(clientSock, 400, "Explicit confirm: true required for safe restart.");
            closesocket(clientSock);
            return;
        }
        {
            LOCK(cs_phoenixState);
            if (g_fResyncTriggered) {
                SendJsonError(clientSock, 409, "A restart or bootstrap resync is already in progress.");
                closesocket(clientSock);
                return;
            }
            g_fResyncTriggered = true;
        }
        boost::filesystem::path dataDir = GetDataDir();
        std::string spawnErr;
        if (!SpawnBootstrapResyncWorker(dataDir.string(), "restart", "", "", "", port, spawnErr)) {
            {
                LOCK(cs_phoenixState);
                g_fResyncTriggered = false;
            }
            SendJsonError(clientSock, 500, spawnErr);
            closesocket(clientSock);
            return;
        }
        Object resp;
        resp.push_back(Pair("ok", true));
        resp.push_back(Pair("restarting", true));
        resp.push_back(Pair("manualRelaunch", false));
        resp.push_back(Pair("message", "Daemon flushing wallet.dat & LevelDB cleanly, then restarting PhoeniX automatically..."));
        SendJsonResponse(clientSock, 200, Value(resp));
        closesocket(clientSock);
        StartShutdown();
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

    if (req.path == "/api/node/pick-bootstrap-file") {
        std::string pickedPath;
        std::string pickErr;
        if (!PickLocalBootstrapArchiveFile(pickedPath, pickErr)) {
            if (!pickErr.empty()) {
                SendJsonError(clientSock, 500, pickErr);
                closesocket(clientSock);
                return;
            }
            Object resp;
            resp.push_back(Pair("ok", true));
            resp.push_back(Pair("cancelled", true));
            SendJsonResponse(clientSock, 200, Value(resp));
            closesocket(clientSock);
            return;
        }

        boost::filesystem::path p(pickedPath);
        boost::system::error_code ec;
        int64_t sizeBytes = boost::filesystem::is_regular_file(p, ec)
            ? static_cast<int64_t>(boost::filesystem::file_size(p, ec)) : -1;
        boost::filesystem::path siblingSha;
        std::string siblingHex;
        bool hasSha = FindSiblingSha256File(p, siblingSha, siblingHex);

        Object resp;
        resp.push_back(Pair("ok", true));
        resp.push_back(Pair("cancelled", false));
        resp.push_back(Pair("path", pickedPath));
        resp.push_back(Pair("sizeBytes", static_cast<boost::int64_t>(sizeBytes)));
        resp.push_back(Pair("hasSha256", hasSha));
        if (hasSha) {
            resp.push_back(Pair("sha256File", siblingSha.filename().string()));
            resp.push_back(Pair("sha256Preview", siblingHex.substr(0, 12)));
        }
        SendJsonResponse(clientSock, 200, Value(resp));
        closesocket(clientSock);
        return;
    }

    if (req.path == "/api/node/bootstrap-resync") {
        const Value& confVal = find_value(bodyObj, "confirm");
        if (confVal.type() != bool_type || !confVal.get_bool()) {
            SendJsonError(clientSock, 400, "Explicit confirm: true required for bootstrap resync.");
            closesocket(clientSock);
            return;
        }

        const Value& modeVal = find_value(bodyObj, "mode");
        std::string mode = (modeVal.type() == str_type) ? ToLowerAscii(TrimAscii(modeVal.get_str())) : "bootstrap";
        if (mode != "bootstrap" && mode != "local" && mode != "p2p") {
            SendJsonError(clientSock, 400, "Invalid resync mode (expected 'bootstrap', 'local', or 'p2p').");
            closesocket(clientSock);
            return;
        }

        std::string url;
        std::string localFile;
        std::string expectedSha;

        if (mode == "bootstrap") {
            url = kDefaultCoreBootstrapUrl;
        } else if (mode == "local") {
            const Value& fpVal = find_value(bodyObj, "filePath");
            localFile = (fpVal.type() == str_type) ? TrimAscii(fpVal.get_str()) : "";
            if (localFile.size() >= 2 && localFile[0] == '"' && localFile[localFile.size() - 1] == '"') {
                localFile = TrimAscii(localFile.substr(1, localFile.size() - 2));
            }
            std::string pathErr;
            if (!IsValidLocalBootstrapArchivePath(localFile, pathErr)) {
                SendJsonError(clientSock, 400, pathErr);
                closesocket(clientSock);
                return;
            }
            const Value& shaVal = find_value(bodyObj, "sha256");
            std::string rawSha = (shaVal.type() == str_type) ? TrimAscii(shaVal.get_str()) : "";
            if (!rawSha.empty()) {
                if (!ParseExpectedSha256Hex(rawSha, expectedSha)) {
                    SendJsonError(clientSock, 400, "Optional SHA-256 checksum must be a 64-character hex digest.");
                    closesocket(clientSock);
                    return;
                }
            }
        }

        {
            LOCK(cs_phoenixState);
            if (g_fResyncTriggered) {
                SendJsonError(clientSock, 409, "Bootstrap resync is already in progress.");
                closesocket(clientSock);
                return;
            }
            g_fResyncTriggered = true;
        }

        boost::filesystem::path dataDir = GetDataDir();
        WriteBootstrapStatusFile(
            dataDir,
            mode == "local" ? "verifying" : "downloading",
            0.0,
            -1,
            -1,
            -1,
            "Stopping XCCX daemon cleanly before replacing block data (wallet.dat preserved)...");

        std::string spawnErr;
        if (!SpawnBootstrapResyncWorker(dataDir.string(), mode, url, localFile, expectedSha, port, spawnErr)) {
            {
                LOCK(cs_phoenixState);
                g_fResyncTriggered = false;
            }
            WriteBootstrapStatusFile(dataDir, "error", -1.0, -1, -1, -1, spawnErr);
            SendJsonError(clientSock, 500, spawnErr);
            closesocket(clientSock);
            return;
        }

        Object resp;
        resp.push_back(Pair("ok", true));
        resp.push_back(Pair("mode", mode));
        resp.push_back(Pair("port", port));
        resp.push_back(Pair("message", "Daemon stopping cleanly. Bootstrap resync worker active."));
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

// Pre-seed the ephemeral host browser profile so Edge/Chrome/Brave NEVER offer
// to save, autofill, or sync wallet passphrases to the host PC.
static void HardenBrowserProfileDir(const std::string& profileStr)
{
    if (profileStr.empty()) return;
    boost::system::error_code ec;
    boost::filesystem::path defaultDir = boost::filesystem::path(profileStr) / "Default";
    boost::filesystem::create_directories(defaultDir, ec);
    if (ec) return;

    // Remove any previously created Chromium password database files if present.
    boost::filesystem::remove(defaultDir / "Login Data", ec);
    boost::filesystem::remove(defaultDir / "Login Data-journal", ec);
    boost::filesystem::remove(defaultDir / "Login Data For Account", ec);
    boost::filesystem::remove(defaultDir / "Login Data For Account-journal", ec);

    boost::filesystem::path prefsPath = defaultDir / "Preferences";
    bool needsWrite = true;
    if (boost::filesystem::is_regular_file(prefsPath, ec)) {
        std::ifstream ifs(prefsPath.string().c_str(), std::ios::in | std::ios::binary);
        if (ifs.good()) {
            std::ostringstream oss;
            oss << ifs.rdbuf();
            std::string existing = oss.str();
            if (existing.find("\"credentials_enable_service\":false") != std::string::npos &&
                existing.find("\"password_manager_enabled\":false") != std::string::npos) {
                needsWrite = false;
            }
        }
    }
    if (needsWrite) {
        std::ofstream ofs(prefsPath.string().c_str(), std::ios::out | std::ios::binary | std::ios::trunc);
        if (ofs.good()) {
            ofs << "{"
                << "\"credentials_enable_service\":false,"
                << "\"credentials_enable_autosignin\":false,"
                << "\"profile\":{"
                <<   "\"password_manager_enabled\":false,"
                <<   "\"password_manager_leak_detection\":false"
                << "},"
                << "\"autofill\":{"
                <<   "\"profile_enabled\":false,"
                <<   "\"credit_card_enabled\":false"
                << "},"
                << "\"browser\":{"
                <<   "\"has_seen_welcome_page\":true"
                << "}"
                << "}";
        }
    }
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
    if (fSafeProfile) {
        HardenBrowserProfileDir(profileStr);
    }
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
                << " --disable-extensions --disable-sync"
                << " --disable-features=AutofillServerCommunication,PasswordManagerOnboarding";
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
    HardenBrowserProfileDir(profileStr);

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
                        const_cast<char*>("--disable-features=AutofillServerCommunication,PasswordManagerOnboarding"),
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
    HardenBrowserProfileDir(profileStr);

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
                    const_cast<char*>("--disable-features=AutofillServerCommunication,PasswordManagerOnboarding"),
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

static void SleepMs(unsigned int ms)
{
#ifdef WIN32
    Sleep(ms);
#else
    usleep(ms * 1000);
#endif
}

static std::string GetSelfExecutablePath()
{
#ifdef WIN32
    char pathBuf[MAX_PATH] = {0};
    DWORD len = GetModuleFileNameA(NULL, pathBuf, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        return std::string(pathBuf, len);
    }
#elif defined(__APPLE__)
    char pathBuf[PATH_MAX] = {0};
    uint32_t size = sizeof(pathBuf);
    if (_NSGetExecutablePath(pathBuf, &size) == 0) {
        boost::system::error_code ec;
        boost::filesystem::path canonical = boost::filesystem::canonical(boost::filesystem::path(pathBuf), ec);
        if (!ec) return canonical.string();
        return std::string(pathBuf);
    }
#else
    char pathBuf[PATH_MAX] = {0};
    ssize_t len = readlink("/proc/self/exe", pathBuf, sizeof(pathBuf) - 1);
    if (len > 0) {
        pathBuf[len] = '\0';
        return std::string(pathBuf);
    }
#endif
    return "";
}

struct BlockIntervalSample {
    int height;
    int64_t blockTime;
    int64_t intervalSec;
    bool isPos;
};

static Object BuildBlockIntervalsObject()
{
    static const int64_t kTargetBlockSec = 64;
    static const int64_t kWindowSec = 3600;
    static const size_t kMaxSamples = 120;

    std::vector<BlockIntervalSample> samples;
    int tipHeight = 0;
    int64_t tipTime = 0;

    {
        LOCK(cs_main);
        const CBlockIndex* cur = pindexBest;
        if (cur != NULL) {
            tipHeight = cur->nHeight;
            tipTime = cur->GetBlockTime();
            int64_t cutoff = tipTime - kWindowSec;

            while (cur != NULL && cur->pprev != NULL && samples.size() < kMaxSamples) {
                int64_t t = cur->GetBlockTime();
                if (!samples.empty() && t < cutoff) {
                    break;
                }
                int64_t prevT = cur->pprev->GetBlockTime();
                int64_t dt = t - prevT;
                if (dt < 0) dt = 0;

                BlockIntervalSample s;
                s.height = cur->nHeight;
                s.blockTime = t;
                s.intervalSec = dt;
                s.isPos = cur->IsProofOfStake();
                samples.push_back(s);

                cur = cur->pprev;
            }
        }
    }

    std::reverse(samples.begin(), samples.end());

    Array arr;
    int64_t sumSec = 0;
    int64_t minSec = -1;
    int64_t maxSec = -1;

    for (size_t i = 0; i < samples.size(); ++i) {
        const BlockIntervalSample& s = samples[i];
        sumSec += s.intervalSec;
        if (minSec < 0 || s.intervalSec < minSec) minSec = s.intervalSec;
        if (maxSec < 0 || s.intervalSec > maxSec) maxSec = s.intervalSec;

        Object item;
        item.push_back(Pair("h", s.height));
        item.push_back(Pair("t", static_cast<boost::int64_t>(s.blockTime)));
        item.push_back(Pair("dt", static_cast<boost::int64_t>(s.intervalSec)));
        item.push_back(Pair("pos", s.isPos));
        arr.push_back(item);
    }

    Object out;
    out.push_back(Pair("targetSec", static_cast<boost::int64_t>(kTargetBlockSec)));
    out.push_back(Pair("windowSec", static_cast<boost::int64_t>(kWindowSec)));
    out.push_back(Pair("tipHeight", tipHeight));
    out.push_back(Pair("tipTime", static_cast<boost::int64_t>(tipTime)));
    out.push_back(Pair("count", static_cast<int>(samples.size())));
    if (!samples.empty()) {
        double avg = static_cast<double>(sumSec) / static_cast<double>(samples.size());
        out.push_back(Pair("avgSec", avg));
        out.push_back(Pair("minSec", static_cast<boost::int64_t>(minSec)));
        out.push_back(Pair("maxSec", static_cast<boost::int64_t>(maxSec)));
    }
    out.push_back(Pair("intervals", arr));
    return out;
}

static bool IsValidBootstrapHttpsUrl(const std::string& url)
{
    if (url.size() < 16 || url.size() > 512) return false;
    if (url.compare(0, 8, "https://") != 0) return false;
    std::string lower = ToLowerAscii(url);
    if (lower.size() < 7 || lower.compare(lower.size() - 7, 7, ".tar.gz") != 0) {
        return false;
    }
    for (size_t i = 0; i < url.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(url[i]);
        bool ok = (c >= 'A' && c <= 'Z') ||
                  (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') ||
                  c == '.' || c == '_' || c == '~' || c == ':' ||
                  c == '/' || c == '?' || c == '%' || c == '+' || c == '-';
        if (!ok) return false;
    }
    return true;
}

static CCriticalSection cs_workerStatus;
static std::string g_strWorkerStatusJson = "{\"resyncWorker\":true,\"bootstrapStatus\":null}";
static volatile bool g_fWorkerHttpStop = false;
static SOCKET g_hWorkerListenSocket = INVALID_SOCKET;
static int g_nWorkerPort = 33180;

static void WriteBootstrapStatusFile(
    const boost::filesystem::path& dataDir,
    const std::string& phase,
    double percent,
    int64_t bytesDone,
    int64_t bytesTotal,
    int64_t etaSec,
    const std::string& message)
{
    Object statusObj;
    statusObj.push_back(Pair("phase", phase));
    if (percent >= 0.0) {
        double p = (percent > 100.0) ? 100.0 : percent;
        statusObj.push_back(Pair("percent", p));
    } else {
        statusObj.push_back(Pair("percent", Value::null));
    }
    statusObj.push_back(Pair("bytesDone", (bytesDone >= 0) ? Value(static_cast<double>(bytesDone)) : Value::null));
    statusObj.push_back(Pair("bytesTotal", (bytesTotal >= 0) ? Value(static_cast<double>(bytesTotal)) : Value::null));
    statusObj.push_back(Pair("etaSec", (etaSec >= 0) ? Value(static_cast<double>(etaSec)) : Value::null));
    statusObj.push_back(Pair("message", SanitizeBootstrapMessage(message)));
    statusObj.push_back(Pair("updatedAt", static_cast<double>(GetTime())));

    Object wrap;
    wrap.push_back(Pair("resyncWorker", true));
    wrap.push_back(Pair("bootstrapStatus", Value(statusObj)));
    {
        LOCK(cs_workerStatus);
        g_strWorkerStatusJson = write_string(Value(wrap), false);
    }

    boost::system::error_code ec;
    boost::filesystem::path finalPath = dataDir / "phoenix-bootstrap-status.json";
    boost::filesystem::path tmpPath = dataDir / "phoenix-bootstrap-status.json.tmp";
    std::string payload = write_string(Value(statusObj), false);
    {
        std::ofstream ofs(tmpPath.string().c_str(), std::ios::out | std::ios::binary | std::ios::trunc);
        if (!ofs.good()) return;
        ofs << payload;
        ofs.flush();
        if (!ofs.good()) return;
    }
#ifdef WIN32
    if (!MoveFileExA(tmpPath.string().c_str(), finalPath.string().c_str(), MOVEFILE_REPLACE_EXISTING)) {
        boost::filesystem::remove(finalPath, ec);
        boost::filesystem::rename(tmpPath, finalPath, ec);
    }
#else
    boost::filesystem::rename(tmpPath, finalPath, ec);
#endif
}

static void ThreadBootstrapWorkerHttpLoop(void* parg)
{
    int port = g_nWorkerPort;
    SOCKET listenSock = INVALID_SOCKET;

    // Wait up to 15 seconds for parent daemon to release the loopback UI port
    for (int attempt = 0; attempt < 60 && !g_fWorkerHttpStop; ++attempt) {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s != INVALID_SOCKET) {
#ifdef WIN32
#ifdef SO_EXCLUSIVEADDRUSE
            int exclusive = 1;
            setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
#endif
#else
            int reuse = 1;
            setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
#endif
            struct sockaddr_in addr;
            std::memset(&addr, 0, sizeof(addr));
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = htons(static_cast<unsigned short>(port));
            if (bind(s, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0 && listen(s, 16) == 0) {
                listenSock = s;
                break;
            }
            closesocket(s);
        }
        SleepMs(250);
    }

    if (listenSock == INVALID_SOCKET) {
        return;
    }
    g_hWorkerListenSocket = listenSock;

    while (!g_fWorkerHttpStop) {
        struct sockaddr_in clientAddr;
        socklen_t addrLen = sizeof(clientAddr);
        SOCKET clientSock = accept(listenSock, reinterpret_cast<struct sockaddr*>(&clientAddr), &addrLen);
        if (clientSock == INVALID_SOCKET) {
            if (g_fWorkerHttpStop) break;
            SleepMs(50);
            continue;
        }
        if (ntohl(clientAddr.sin_addr.s_addr) != INADDR_LOOPBACK) {
            closesocket(clientSock);
            continue;
        }

#ifdef WIN32
        DWORD tv = 5000;
        setsockopt(clientSock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
        setsockopt(clientSock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
        struct timeval tv;
        tv.tv_sec = 5;
        tv.tv_usec = 0;
        setsockopt(clientSock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(clientSock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif

        HttpRequest req;
        int errStatus = 400;
        std::string errMsg;
        if (ReadHttpRequest(clientSock, req, errStatus, errMsg) && CheckHostHeader(req, port)) {
            if ((req.method == "GET" || req.method == "POST") &&
                (req.path == "/api/resync-status" || req.path == "/api/meta")) {
                std::string json;
                {
                    LOCK(cs_workerStatus);
                    json = g_strWorkerStatusJson;
                }
                SendHttpResponse(clientSock, 200, "application/json; charset=utf-8", json.data(), json.size());
            } else {
                SendJsonError(clientSock, 503, "PhoeniX bootstrap resync in progress.");
            }
        }
        closesocket(clientSock);
    }

    if (g_hWorkerListenSocket != INVALID_SOCKET) {
        closesocket(g_hWorkerListenSocket);
        g_hWorkerListenSocket = INVALID_SOCKET;
    }
}

static void StopWorkerHttpServer()
{
    g_fWorkerHttpStop = true;
    SOCKET s = g_hWorkerListenSocket;
    if (s != INVALID_SOCKET) {
#ifdef WIN32
        shutdown(s, SD_BOTH);
#else
        shutdown(s, SHUT_RDWR);
#endif
        closesocket(s);
        g_hWorkerListenSocket = INVALID_SOCKET;
    }
    SleepMs(200);
}

#ifdef WIN32
static std::string QuoteWinArg(const std::string& arg)
{
    bool needsQuote = arg.empty();
    for (size_t i = 0; i < arg.size(); ++i) {
        if (arg[i] == ' ' || arg[i] == '\t' || arg[i] == '"') {
            needsQuote = true;
            break;
        }
    }
    if (!needsQuote) return arg;
    std::string out = "\"";
    for (size_t i = 0; i < arg.size(); ++i) {
        if (arg[i] == '"') {
            out += "\\\"";
        } else {
            out.push_back(arg[i]);
        }
    }
    out.push_back('"');
    return out;
}

static std::string GetWinSystemToolPath(const char* toolName)
{
    char sysDir[MAX_PATH] = {0};
    UINT n = GetSystemDirectoryA(sysDir, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        std::string p(sysDir, n);
        if (!p.empty() && p[p.size() - 1] != '\\') p.push_back('\\');
        p += toolName;
        DWORD attrs = GetFileAttributesA(p.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            return p;
        }
    }
    return std::string(toolName);
}
#endif

struct DownloadProgressCtx {
    boost::filesystem::path dataDir;
    boost::filesystem::path partPath;
    int64_t expectedBytes;
    int64_t startedAt;
};

static bool RunToolSync(
    const std::string& exePath,
    const std::vector<std::string>& args,
    bool captureStdout,
    std::string& stdoutOut,
    int& exitCodeOut,
    DownloadProgressCtx* progressCtx)
{
    stdoutOut.clear();
    exitCodeOut = -1;

#ifdef WIN32
    std::ostringstream cmd;
    cmd << QuoteWinArg(exePath);
    for (size_t i = 0; i < args.size(); ++i) {
        cmd << " " << QuoteWinArg(args[i]);
    }
    std::string cmdStr = cmd.str();
    std::vector<char> cmdBuf(cmdStr.begin(), cmdStr.end());
    cmdBuf.push_back('\0');

    SECURITY_ATTRIBUTES sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hReadPipe = NULL;
    HANDLE hWritePipe = NULL;
    if (captureStdout) {
        if (!CreatePipe(&hReadPipe, &hWritePipe, &sa, 0)) {
            return false;
        }
        SetHandleInformation(hReadPipe, HANDLE_FLAG_INHERIT, 0);
    }

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    std::memset(&si, 0, sizeof(si));
    std::memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    if (captureStdout) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = hWritePipe;
        si.hStdError = hWritePipe;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    }

    BOOL ok = CreateProcessA(
        exePath.c_str(),
        &cmdBuf[0],
        NULL, NULL,
        captureStdout ? TRUE : FALSE,
        CREATE_NO_WINDOW,
        NULL, NULL,
        &si, &pi);

    if (hWritePipe) {
        CloseHandle(hWritePipe);
        hWritePipe = NULL;
    }
    if (!ok) {
        if (hReadPipe) CloseHandle(hReadPipe);
        return false;
    }

    if (captureStdout) {
        char buf[4096];
        DWORD bytesRead = 0;
        while (ReadFile(hReadPipe, buf, sizeof(buf), &bytesRead, NULL) && bytesRead > 0) {
            if (stdoutOut.size() < 2 * 1024 * 1024) {
                stdoutOut.append(buf, bytesRead);
            }
        }
        CloseHandle(hReadPipe);
        WaitForSingleObject(pi.hProcess, INFINITE);
    } else {
        while (WaitForSingleObject(pi.hProcess, 450) == WAIT_TIMEOUT) {
            if (progressCtx) {
                boost::system::error_code ec;
                uintmax_t sz = boost::filesystem::is_regular_file(progressCtx->partPath, ec)
                    ? boost::filesystem::file_size(progressCtx->partPath, ec) : 0;
                int64_t done = ec ? 0 : static_cast<int64_t>(sz);
                int64_t total = progressCtx->expectedBytes;
                double pct = -1.0;
                int64_t eta = -1;
                int64_t elapsed = GetTime() - progressCtx->startedAt;
                if (total > 0 && done >= 0) {
                    pct = (static_cast<double>(done) * 100.0) / static_cast<double>(total);
                    if (pct > 99.5) pct = 99.5;
                    if (elapsed >= 2 && done > 0 && total > done) {
                        double bps = static_cast<double>(done) / static_cast<double>(elapsed);
                        if (bps > 100.0) {
                            eta = static_cast<int64_t>(static_cast<double>(total - done) / bps);
                        }
                    }
                }
                std::ostringstream msg;
                msg << "Downloading verified bootstrap archive (" << (done / (1024 * 1024)) << " MB";
                if (total > 0) {
                    msg << " / " << (total / (1024 * 1024)) << " MB";
                }
                msg << ")...";
                WriteBootstrapStatusFile(progressCtx->dataDir, "downloading", pct, done, total, eta, msg.str());
            }
        }
    }

    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    exitCodeOut = static_cast<int>(code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return true;
#else
    int pipefd[2] = {-1, -1};
    if (captureStdout && pipe(pipefd) != 0) {
        return false;
    }
    pid_t pid = fork();
    if (pid < 0) {
        if (captureStdout) {
            close(pipefd[0]);
            close(pipefd[1]);
        }
        return false;
    }
    if (pid == 0) {
        if (captureStdout) {
            close(pipefd[0]);
            dup2(pipefd[1], STDOUT_FILENO);
            dup2(pipefd[1], STDERR_FILENO);
            close(pipefd[1]);
        }
        std::vector<char*> argv;
        argv.push_back(const_cast<char*>(exePath.c_str()));
        for (size_t i = 0; i < args.size(); ++i) {
            argv.push_back(const_cast<char*>(args[i].c_str()));
        }
        argv.push_back(NULL);
        execvp(exePath.c_str(), &argv[0]);
        _exit(127);
    }
    if (captureStdout) {
        close(pipefd[1]);
        char buf[4096];
        ssize_t n;
        while ((n = read(pipefd[0], buf, sizeof(buf))) > 0) {
            if (stdoutOut.size() < 2 * 1024 * 1024) {
                stdoutOut.append(buf, static_cast<size_t>(n));
            }
        }
        close(pipefd[0]);
    }
    int status = 0;
    while (true) {
        pid_t w = waitpid(pid, &status, progressCtx ? WNOHANG : 0);
        if (w == pid) break;
        if (w < 0) return false;
        if (progressCtx) {
            boost::system::error_code ec;
            uintmax_t sz = boost::filesystem::is_regular_file(progressCtx->partPath, ec)
                ? boost::filesystem::file_size(progressCtx->partPath, ec) : 0;
            int64_t done = ec ? 0 : static_cast<int64_t>(sz);
            int64_t total = progressCtx->expectedBytes;
            double pct = (total > 0) ? ((static_cast<double>(done) * 100.0) / static_cast<double>(total)) : -1.0;
            if (pct > 99.5) pct = 99.5;
            std::ostringstream msg;
            msg << "Downloading verified bootstrap archive (" << (done / (1024 * 1024)) << " MB)...";
            WriteBootstrapStatusFile(progressCtx->dataDir, "downloading", pct, done, total, -1, msg.str());
            SleepMs(450);
        }
    }
    exitCodeOut = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    return true;
#endif
}

static bool ParseContentLengthFromHeaders(const std::string& headers, int64_t& lenOut)
{
    lenOut = -1;
    std::istringstream iss(headers);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line[line.size() - 1] == '\r') {
            line.erase(line.size() - 1);
        }
        std::string low = ToLowerAscii(line);
        if (low.compare(0, 15, "content-length:") == 0) {
            std::string val = TrimAscii(line.substr(15));
            if (!val.empty()) {
                int64_t parsed = 0;
                bool valid = true;
                for (size_t i = 0; i < val.size(); ++i) {
                    if (val[i] < '0' || val[i] > '9') {
                        valid = false;
                        break;
                    }
                    if (parsed > (100000000000LL)) {
                        valid = false;
                        break;
                    }
                    parsed = parsed * 10 + (val[i] - '0');
                }
                if (valid && parsed > 0) {
                    lenOut = parsed;
                }
            }
        }
    }
    return lenOut > 0;
}

static bool ParseExpectedSha256Hex(const std::string& text, std::string& hexOut)
{
    std::string trimmed = TrimAscii(text);
    if (trimmed.size() < 64) return false;
    std::string cand = ToLowerAscii(trimmed.substr(0, 64));
    for (size_t i = 0; i < 64; ++i) {
        char c = cand[i];
        bool isHex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!isHex) return false;
    }
    hexOut = cand;
    return true;
}

static bool ComputeFileSha256Hex(
    const boost::filesystem::path& filePath,
    const boost::filesystem::path& dataDir,
    std::string& hexOut)
{
    hexOut.clear();
    boost::system::error_code ec;
    int64_t total = boost::filesystem::is_regular_file(filePath, ec)
        ? static_cast<int64_t>(boost::filesystem::file_size(filePath, ec)) : -1;

    std::ifstream ifs(filePath.string().c_str(), std::ios::in | std::ios::binary);
    if (!ifs.good()) return false;

    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    std::vector<char> buf(256 * 1024);
    int64_t hashed = 0;
    int64_t lastReported = 0;
    while (ifs.good()) {
        ifs.read(&buf[0], static_cast<std::streamsize>(buf.size()));
        std::streamsize got = ifs.gcount();
        if (got <= 0) break;
        SHA256_Update(&ctx, &buf[0], static_cast<size_t>(got));
        hashed += static_cast<int64_t>(got);
        if (total > 0 && (hashed - lastReported) >= (8 * 1024 * 1024)) {
            lastReported = hashed;
            double pct = (static_cast<double>(hashed) * 100.0) / static_cast<double>(total);
            WriteBootstrapStatusFile(dataDir, "verifying", pct, hashed, total, -1, "Verifying SHA-256 integrity before touching existing blocks...");
        }
    }
    if (ifs.bad()) return false;

    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256_Final(digest, &ctx);

    static const char* kHex = "0123456789abcdef";
    hexOut.reserve(64);
    for (int i = 0; i < SHA256_DIGEST_LENGTH; ++i) {
        hexOut.push_back(kHex[(digest[i] >> 4) & 0x0F]);
        hexOut.push_back(kHex[digest[i] & 0x0F]);
    }
    return true;
}

static bool ValidateBootstrapTarListing(const std::string& listing, std::string& errOut)
{
    std::istringstream iss(listing);
    std::string line;
    bool hasTxLevelDb = false;
    bool hasBlkDat = false;

    while (std::getline(iss, line)) {
        if (!line.empty() && line[line.size() - 1] == '\r') {
            line.erase(line.size() - 1);
        }
        std::string entry = TrimAscii(line);
        if (entry.empty()) continue;

        while (entry.size() >= 2 && entry[0] == '.' && (entry[1] == '/' || entry[1] == '\\')) {
            entry.erase(0, 2);
        }
        if (entry.empty() || entry == ".") continue;

        if (entry[0] == '/' || entry[0] == '\\' || entry.find(':') != std::string::npos || entry.find("..") != std::string::npos) {
            errOut = "Rejected unsafe archive path in bootstrap tar. Existing blocks preserved.";
            return false;
        }
        std::string low = ToLowerAscii(entry);
        if (low.find("wallet.dat") != std::string::npos ||
            low.find("blockchaincoinx.conf") != std::string::npos ||
            low.find("phoenix-labels") != std::string::npos) {
            errOut = "Rejected bootstrap archive containing protected wallet/config filename.";
            return false;
        }

        if (low == "txleveldb" || low == "txleveldb/" || low.compare(0, 10, "txleveldb/") == 0 || low.compare(0, 10, "txleveldb\\") == 0) {
            hasTxLevelDb = true;
            continue;
        }
        if (low.find('/') == std::string::npos && low.find('\\') == std::string::npos &&
            low.size() >= 7 && low.compare(0, 3, "blk") == 0 && low.compare(low.size() - 4, 4, ".dat") == 0) {
            hasBlkDat = true;
            continue;
        }

        errOut = "Rejected unexpected file in bootstrap archive (" + entry + "). Existing blocks preserved.";
        return false;
    }

    if (!hasTxLevelDb || !hasBlkDat) {
        errOut = "Bootstrap archive is missing txleveldb/ or blk*.dat files. Existing blocks preserved.";
        return false;
    }
    return true;
}

static bool DeleteOldBlockDataOnly(const boost::filesystem::path& dataDir, std::string& errOut)
{
    boost::system::error_code ec;
    boost::filesystem::path txDir = dataDir / "txleveldb";
    if (boost::filesystem::exists(txDir, ec)) {
        boost::filesystem::remove_all(txDir, ec);
        if (ec) {
            errOut = "Could not remove old txleveldb directory (" + ec.message() + ").";
            return false;
        }
    }

    boost::filesystem::directory_iterator endIt;
    for (boost::filesystem::directory_iterator it(dataDir, ec); !ec && it != endIt; ++it) {
        boost::system::error_code fEc;
        if (!boost::filesystem::is_regular_file(it->path(), fEc) || fEc) continue;
        std::string name = ToLowerAscii(it->path().filename().string());
        if (name.size() >= 7 && name.compare(0, 3, "blk") == 0 && name.compare(name.size() - 4, 4, ".dat") == 0) {
            boost::filesystem::remove(it->path(), fEc);
            if (fEc) {
                errOut = "Could not remove old block file " + name + " (" + fEc.message() + ").";
                return false;
            }
        }
    }
    return true;
}

#ifdef WIN32
static BOOL CALLBACK EnumCloseOldPhoenixWindowProc(HWND hwnd, LPARAM /*lParam*/)
{
    if (!IsWindowVisible(hwnd)) return TRUE;
    wchar_t className[64];
    std::memset(className, 0, sizeof(className));
    if (GetClassNameW(hwnd, className, 63) <= 0) return TRUE;
    if (std::wcscmp(className, L"Chrome_WidgetWin_1") != 0) return TRUE;

    wchar_t title[256];
    std::memset(title, 0, sizeof(title));
    if (GetWindowTextW(hwnd, title, 255) <= 0) return TRUE;

    // Match ONLY the dedicated chromeless PhoeniX --app= window (never a multi-tab browser window)
    if (std::wcsstr(title, L"BlockChainCoinX Local Wallet") != NULL &&
        std::wcsstr(title, L"Microsoft Edge") == NULL &&
        std::wcsstr(title, L"Google Chrome") == NULL &&
        std::wcsstr(title, L"Brave") == NULL) {
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
    return TRUE;
}

static void CloseOldPhoenixAppWindows()
{
    EnumWindows(EnumCloseOldPhoenixWindowProc, 0);
}
#else
static void CloseOldPhoenixAppWindows() {}
#endif

static void LaunchFreshPhoenixInstance(const std::string& exePath, const boost::filesystem::path& dataDir, int port)
{
    if (exePath.empty()) return;

    boost::filesystem::path exeParent = boost::filesystem::path(exePath).parent_path();
    boost::filesystem::path defaultPortableDir = exeParent / "xccx-phoenix";
    bool useExplicitDataDir = (ToLowerAscii(dataDir.string()) != ToLowerAscii(defaultPortableDir.string()));

    std::ostringstream portArg;
    portArg << "-phoenixport=" << port;

#ifdef WIN32
    std::ostringstream cmd;
    cmd << QuoteWinArg(exePath) << " " << portArg.str();
    if (useExplicitDataDir) {
        cmd << " " << QuoteWinArg("-datadir=" + dataDir.string());
    }
    std::string cmdStr = cmd.str();
    std::vector<char> cmdBuf(cmdStr.begin(), cmdStr.end());
    cmdBuf.push_back('\0');

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    std::memset(&si, 0, sizeof(si));
    std::memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    if (CreateProcessA(exePath.c_str(), &cmdBuf[0], NULL, NULL, FALSE, DETACHED_PROCESS, NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
#else
    std::string dataArg = "-datadir=" + dataDir.string();
    std::string pArg = portArg.str();
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        std::vector<char*> argv;
        argv.push_back(const_cast<char*>(exePath.c_str()));
        argv.push_back(const_cast<char*>(pArg.c_str()));
        if (useExplicitDataDir) {
            argv.push_back(const_cast<char*>(dataArg.c_str()));
        }
        argv.push_back(NULL);
        execv(exePath.c_str(), &argv[0]);
        _exit(127);
    }
#endif
}

static bool IsValidLocalBootstrapArchivePath(const std::string& rawPath, std::string& errOut)
{
    if (rawPath.empty() || rawPath.size() > 1024) {
        errOut = "Please select a local .tar.gz bootstrap archive file.";
        return false;
    }
    for (size_t i = 0; i < rawPath.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(rawPath[i]);
        if (c < 0x20 || c == '"' || c == '\0') {
            errOut = "Invalid characters in local bootstrap file path.";
            return false;
        }
    }
    std::string low = ToLowerAscii(rawPath);
    if (low.size() <= 7 || low.compare(low.size() - 7, 7, ".tar.gz") != 0) {
        errOut = "Local bootstrap archive must be a .tar.gz file.";
        return false;
    }
    boost::filesystem::path p(rawPath);
    boost::system::error_code ec;
    if (!boost::filesystem::exists(p, ec) || !boost::filesystem::is_regular_file(p, ec)) {
        errOut = "Selected bootstrap file does not exist or cannot be read.";
        return false;
    }
    boost::uintmax_t sz = boost::filesystem::file_size(p, ec);
    if (ec || sz < 1024) {
        errOut = "Selected bootstrap archive appears empty or unreadable.";
        return false;
    }
    return true;
}

static bool FindSiblingSha256File(
    const boost::filesystem::path& archivePath,
    boost::filesystem::path& shaOut,
    std::string& hexOut)
{
    std::vector<boost::filesystem::path> candidates;
    std::string full = archivePath.string();
    std::string low = ToLowerAscii(full);
    if (low.size() > 7 && low.compare(low.size() - 7, 7, ".tar.gz") == 0) {
        candidates.push_back(boost::filesystem::path(full.substr(0, full.size() - 7) + ".sha256"));
    }
    candidates.push_back(boost::filesystem::path(full + ".sha256"));

    boost::system::error_code ec;
    for (size_t i = 0; i < candidates.size(); ++i) {
        if (!boost::filesystem::is_regular_file(candidates[i], ec) || ec) continue;
        std::ifstream ifs(candidates[i].string().c_str(), std::ios::in | std::ios::binary);
        if (!ifs.good()) continue;
        std::ostringstream oss;
        oss << ifs.rdbuf();
        std::string parsedHex;
        if (ParseExpectedSha256Hex(oss.str(), parsedHex)) {
            shaOut = candidates[i];
            hexOut = parsedHex;
            return true;
        }
    }
    return false;
}

static bool PickLocalBootstrapArchiveFile(std::string& pathOut, std::string& errOut)
{
    pathOut.clear();
    errOut.clear();
#ifdef WIN32
    typedef BOOL (WINAPI *PFN_GetOpenFileNameW)(LPOPENFILENAMEW);
    HMODULE hComDlg = LoadLibraryA("comdlg32.dll");
    if (!hComDlg) {
        errOut = "Could not load Windows file dialog (comdlg32.dll). Paste the file path manually.";
        return false;
    }
    PFN_GetOpenFileNameW pfnOpen =
        reinterpret_cast<PFN_GetOpenFileNameW>(GetProcAddress(hComDlg, "GetOpenFileNameW"));
    if (!pfnOpen) {
        FreeLibrary(hComDlg);
        errOut = "Windows file picker unavailable. Paste the file path manually.";
        return false;
    }

    wchar_t fileBuf[4096];
    std::memset(fileBuf, 0, sizeof(fileBuf));

    OPENFILENAMEW ofn;
    std::memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = NULL;
    ofn.lpstrFilter = L"XCCX Bootstrap Archive (*.tar.gz)\0*.tar.gz\0All Files (*.*)\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = static_cast<DWORD>(sizeof(fileBuf) / sizeof(fileBuf[0]));
    ofn.lpstrTitle = L"Select XCCX Core Bootstrap Archive (.tar.gz)";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER | OFN_HIDEREADONLY;

    BOOL ok = pfnOpen(&ofn);
    FreeLibrary(hComDlg);
    if (!ok) {
        // User clicked Cancel
        return false;
    }

    int needed = WideCharToMultiByte(CP_ACP, 0, fileBuf, -1, NULL, 0, NULL, NULL);
    if (needed <= 1) {
        errOut = "Could not decode selected file path.";
        return false;
    }
    std::vector<char> mbBuf(static_cast<size_t>(needed), 0);
    WideCharToMultiByte(CP_ACP, 0, fileBuf, -1, &mbBuf[0], needed, NULL, NULL);
    pathOut = std::string(&mbBuf[0]);
    return !pathOut.empty();
#elif defined(__APPLE__)
    std::vector<std::string> args;
    args.push_back("-e");
    args.push_back("POSIX path of (choose file with prompt \"Select XCCX Core Bootstrap Archive (.tar.gz)\")");
    std::string out;
    int code = -1;
    if (RunToolSync("osascript", args, true, out, code, NULL) && code == 0) {
        pathOut = TrimAscii(out);
        return !pathOut.empty();
    }
    return false;
#else
    std::vector<std::string> args;
    args.push_back("--file-selection");
    args.push_back("--title=Select XCCX Core Bootstrap Archive (.tar.gz)");
    args.push_back("--file-filter=Bootstrap Archives (*.tar.gz) | *.tar.gz");
    std::string out;
    int code = -1;
    if (RunToolSync("zenity", args, true, out, code, NULL) && code == 0) {
        pathOut = TrimAscii(out);
        return !pathOut.empty();
    }
    errOut = "Native file picker unavailable on this system. Please paste the full path to the .tar.gz file.";
    return false;
#endif
}

static bool SpawnBootstrapResyncWorker(
    const std::string& dataDir,
    const std::string& mode,
    const std::string& url,
    const std::string& localFile,
    const std::string& expectedSha,
    int port,
    std::string& errOut)
{
    std::string exePath = GetSelfExecutablePath();
    if (exePath.empty()) {
        errOut = "Could not locate blockchaincoinx executable path for restart worker.";
        return false;
    }

    std::ostringstream pidArg, portArg;
#ifdef WIN32
    pidArg << "-phoenixbootstrapworker=" << static_cast<unsigned long>(GetCurrentProcessId());
#else
    pidArg << "-phoenixbootstrapworker=" << static_cast<long>(getpid());
#endif
    portArg << "-phoenixbootstrapport=" << port;

    std::string dirArg = "-phoenixbootstrapdir=" + dataDir;
    std::string modeArg = "-phoenixbootstrapmode=" + mode;
    std::string urlArg = "-phoenixbootstrapurl=" + url;
    std::string fileArg = "-phoenixbootstrapfile=" + localFile;
    std::string shaArg = "-phoenixbootstrapsha=" + expectedSha;

#ifdef WIN32
    std::ostringstream cmd;
    cmd << QuoteWinArg(exePath)
        << " " << QuoteWinArg(pidArg.str())
        << " " << QuoteWinArg(dirArg)
        << " " << QuoteWinArg(modeArg)
        << " " << QuoteWinArg(portArg.str());
    if (!url.empty()) {
        cmd << " " << QuoteWinArg(urlArg);
    }
    if (!localFile.empty()) {
        cmd << " " << QuoteWinArg(fileArg);
    }
    if (!expectedSha.empty()) {
        cmd << " " << QuoteWinArg(shaArg);
    }
    std::string cmdStr = cmd.str();
    std::vector<char> cmdBuf(cmdStr.begin(), cmdStr.end());
    cmdBuf.push_back('\0');

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    std::memset(&si, 0, sizeof(si));
    std::memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    if (!CreateProcessA(
            exePath.c_str(),
            &cmdBuf[0],
            NULL, NULL, FALSE,
            DETACHED_PROCESS | CREATE_NO_WINDOW,
            NULL, NULL,
            &si, &pi)) {
        errOut = "Failed to spawn bootstrap resync worker process.";
        return false;
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return true;
#else
    pid_t pid = fork();
    if (pid < 0) {
        errOut = "Failed to fork bootstrap resync worker process.";
        return false;
    }
    if (pid == 0) {
        setsid();
        std::string pStr = pidArg.str();
        std::string poStr = portArg.str();
        std::vector<char*> argv;
        argv.push_back(const_cast<char*>(exePath.c_str()));
        argv.push_back(const_cast<char*>(pStr.c_str()));
        argv.push_back(const_cast<char*>(dirArg.c_str()));
        argv.push_back(const_cast<char*>(modeArg.c_str()));
        argv.push_back(const_cast<char*>(poStr.c_str()));
        if (!url.empty()) {
            argv.push_back(const_cast<char*>(urlArg.c_str()));
        }
        if (!localFile.empty()) {
            argv.push_back(const_cast<char*>(fileArg.c_str()));
        }
        if (!expectedSha.empty()) {
            argv.push_back(const_cast<char*>(shaArg.c_str()));
        }
        argv.push_back(NULL);
        execv(exePath.c_str(), &argv[0]);
        _exit(127);
    }
    return true;
#endif
}

static void RunPhoenixBootstrapWorker()
{
#ifdef WIN32
    WSADATA wsadata;
    WSAStartup(MAKEWORD(2, 2), &wsadata);
#endif

    std::string pidStr = GetArg("-phoenixbootstrapworker", "");
    std::string dataDirStr = GetArg("-phoenixbootstrapdir", "");
    std::string mode = ToLowerAscii(GetArg("-phoenixbootstrapmode", "bootstrap"));
    std::string url = GetArg("-phoenixbootstrapurl", "");
    std::string localFileStr = GetArg("-phoenixbootstrapfile", "");
    std::string explicitSha = GetArg("-phoenixbootstrapsha", "");
    int port = static_cast<int>(GetArg("-phoenixbootstrapport", 33180));
    if (port < 1024 || port > 65000) port = 33180;

    if (dataDirStr.empty()) {
        return;
    }
    boost::filesystem::path dataDir(dataDirStr);
    std::string exePath = GetSelfExecutablePath();

    g_nWorkerPort = port;
    g_fWorkerHttpStop = false;
    if (mode != "restart") {
        WriteBootstrapStatusFile(
            dataDir,
            mode == "local" ? "verifying" : "downloading",
            0.0,
            -1,
            -1,
            -1,
            "Waiting for XCCX daemon to flush wallet.dat and stop cleanly...");
    }

    // 1. Wait cleanly for parent daemon exit (NEVER force-kill!)
    long parentPid = std::strtol(pidStr.c_str(), NULL, 10);
    bool parentExited = true;
    if (parentPid > 0) {
#ifdef WIN32
        HANDLE hParent = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(parentPid));
        if (hParent) {
            DWORD waitRes = WaitForSingleObject(hParent, 120000);
            CloseHandle(hParent);
            parentExited = (waitRes == WAIT_OBJECT_0);
        }
#else
        parentExited = false;
        for (int i = 0; i < 240; ++i) {
            if (kill(static_cast<pid_t>(parentPid), 0) != 0) {
                parentExited = true;
                break;
            }
            SleepMs(500);
        }
#endif
    }

    if (!parentExited) {
        if (mode != "restart") {
            WriteBootstrapStatusFile(dataDir, "error", -1.0, -1, -1, -1, "Timed out waiting for daemon to exit cleanly. Existing block data was preserved.");
        }
        return;
    }

    // Brief grace pause for OS file handle release on txleveldb/LOCK
    SleepMs(800);

    // Fast path for Safe Restart (e.g. after editing blockchaincoinx.conf)
    if (mode == "restart") {
        CloseOldPhoenixAppWindows();
        SleepMs(250);
        LaunchFreshPhoenixInstance(exePath, dataDir, port);
        return;
    }

    // Start tiny status HTTP responder on 127.0.0.1:<port> so the open wallet window renders live progress
    NewThread(ThreadBootstrapWorkerHttpLoop, NULL);
    SleepMs(300);

    boost::system::error_code ec;
    boost::filesystem::path partPath = dataDir / ".bootstrap.tar.gz.part";
    boost::filesystem::path shaPath = dataDir / ".bootstrap.sha256.part";
    boost::filesystem::remove(partPath, ec);
    boost::filesystem::remove(shaPath, ec);

    bool success = false;
    std::string finalMsg;

#ifdef WIN32
    std::string curlTool = GetWinSystemToolPath("curl.exe");
    std::string tarTool = GetWinSystemToolPath("tar.exe");
#else
    std::string curlTool = "curl";
    std::string tarTool = "tar";
#endif

    if (mode == "p2p") {
        WriteBootstrapStatusFile(dataDir, "extracting", 50.0, -1, -1, -1, "Removing old blk*.dat and txleveldb/ (wallet.dat preserved)...");
        std::string delErr;
        if (!DeleteOldBlockDataOnly(dataDir, delErr)) {
            finalMsg = delErr;
        } else {
            success = true;
            finalMsg = "Old block data cleared (wallet.dat preserved). Restarting XCCX for clean P2P resync...";
        }
    } else if (mode == "local") {
        std::string localErr;
        if (!IsValidLocalBootstrapArchivePath(localFileStr, localErr)) {
            finalMsg = localErr + " Existing block data was preserved.";
        } else {
            boost::filesystem::path localPath(localFileStr);
            int64_t totalBytes = static_cast<int64_t>(boost::filesystem::file_size(localPath, ec));
            std::string expectedHex;
            bool verifySha = false;

            if (!explicitSha.empty() && ParseExpectedSha256Hex(explicitSha, expectedHex)) {
                verifySha = true;
            } else {
                boost::filesystem::path siblingSha;
                if (FindSiblingSha256File(localPath, siblingSha, expectedHex)) {
                    verifySha = true;
                }
            }

            bool shaPassed = true;
            if (verifySha) {
                WriteBootstrapStatusFile(dataDir, "verifying", 0.0, 0, totalBytes, -1, "Verifying local archive SHA-256 checksum before touching old block data...");
                std::string actualHex;
                if (!ComputeFileSha256Hex(localPath, dataDir, actualHex) || actualHex != expectedHex) {
                    shaPassed = false;
                    finalMsg = "Local bootstrap SHA-256 checksum mismatch! Existing block data was preserved.";
                }
            }

            if (shaPassed) {
                WriteBootstrapStatusFile(dataDir, "verifying", 90.0, totalBytes, totalBytes, -1, "Inspecting local archive contents (blocking any non-block paths)...");
                std::vector<std::string> listArgs;
                listArgs.push_back("-tzf");
                listArgs.push_back(localPath.string());
                std::string tarListing;
                int listCode = -1;
                std::string listErr;
                if (!RunToolSync(tarTool, listArgs, true, tarListing, listCode, NULL) || listCode != 0) {
                    finalMsg = "Could not inspect local .tar.gz archive (corrupt or invalid gzip/tar). Existing block data was preserved.";
                } else if (!ValidateBootstrapTarListing(tarListing, listErr)) {
                    finalMsg = listErr;
                } else {
                    WriteBootstrapStatusFile(dataDir, "extracting", 15.0, -1, -1, -1, "Removing old blk*.dat and txleveldb/ (wallet.dat preserved)...");
                    std::string delErr;
                    if (!DeleteOldBlockDataOnly(dataDir, delErr)) {
                        finalMsg = delErr;
                    } else {
                        WriteBootstrapStatusFile(dataDir, "extracting", 45.0, -1, -1, -1, "Extracting verified local bootstrap archive into data directory...");
                        std::string dummyOut;
                        std::vector<std::string> extArgs;
                        extArgs.push_back("-xzf");
                        extArgs.push_back(localPath.string());
                        extArgs.push_back("-C");
                        extArgs.push_back(dataDir.string());
                        int extCode = -1;
                        if (!RunToolSync(tarTool, extArgs, false, dummyOut, extCode, NULL) || extCode != 0) {
                            finalMsg = "Local bootstrap extraction failed (tar error). Daemon will restart and recover via P2P.";
                        } else {
                            boost::filesystem::remove(dataDir / "txleveldb" / "LOCK", ec);
                            success = true;
                            finalMsg = "Local bootstrap resync complete! Restarting XCCX PhoeniX wallet...";
                        }
                    }
                }
            }
        }
    } else if (!IsValidBootstrapHttpsUrl(url)) {
        finalMsg = "Invalid bootstrap URL. Existing block data was preserved.";
    } else {
        std::string shaUrl = url.substr(0, url.size() - 7) + ".sha256";
        std::string dummyOut;
        int exitCode = -1;

        // 2a. Download .sha256 manifest BEFORE touching any existing block files
        WriteBootstrapStatusFile(dataDir, "downloading", 1.0, -1, -1, -1, "Fetching SHA-256 manifest from bootstrap server...");
        std::vector<std::string> shaArgs;
        shaArgs.push_back("-fsSL");
        shaArgs.push_back("--connect-timeout");
        shaArgs.push_back("15");
        shaArgs.push_back("--max-time");
        shaArgs.push_back("30");
        shaArgs.push_back("-o");
        shaArgs.push_back(shaPath.string());
        shaArgs.push_back(shaUrl);

        std::string expectedHex;
        bool shaOk = RunToolSync(curlTool, shaArgs, false, dummyOut, exitCode, NULL) && exitCode == 0;
        if (shaOk) {
            std::ifstream sifs(shaPath.string().c_str(), std::ios::in | std::ios::binary);
            std::ostringstream soss;
            soss << sifs.rdbuf();
            shaOk = ParseExpectedSha256Hex(soss.str(), expectedHex);
        }

        if (!shaOk) {
            finalMsg = "Bootstrap manifest unavailable at " + shaUrl + " (server returned error or 404). Existing block data was preserved.";
        } else {
            // 2b. Probe Content-Length via HEAD for accurate % and ETA
            int64_t expectedBytes = -1;
            std::vector<std::string> headArgs;
            headArgs.push_back("-fsSIL");
            headArgs.push_back("--connect-timeout");
            headArgs.push_back("15");
            headArgs.push_back("--max-time");
            headArgs.push_back("20");
            headArgs.push_back(url);
            std::string headOut;
            int headCode = -1;
            if (RunToolSync(curlTool, headArgs, true, headOut, headCode, NULL) && headCode == 0) {
                ParseContentLengthFromHeaders(headOut, expectedBytes);
            }

            // 2c. Download archive to .bootstrap.tar.gz.part
            DownloadProgressCtx progCtx;
            progCtx.dataDir = dataDir;
            progCtx.partPath = partPath;
            progCtx.expectedBytes = expectedBytes;
            progCtx.startedAt = GetTime();

            WriteBootstrapStatusFile(dataDir, "downloading", 2.0, 0, expectedBytes, -1, "Downloading verified Core Full Bootstrap archive...");
            std::vector<std::string> dlArgs;
            dlArgs.push_back("-fsSL");
            dlArgs.push_back("--connect-timeout");
            dlArgs.push_back("15");
            dlArgs.push_back("--speed-limit");
            dlArgs.push_back("1024");
            dlArgs.push_back("--speed-time");
            dlArgs.push_back("30");
            dlArgs.push_back("-o");
            dlArgs.push_back(partPath.string());
            dlArgs.push_back(url);

            if (!RunToolSync(curlTool, dlArgs, false, dummyOut, exitCode, &progCtx) || exitCode != 0) {
                finalMsg = "Bootstrap download failed or timed out. Existing block data was preserved.";
            } else {
                // 2d. Verify SHA-256 BEFORE deleting any existing blocks
                WriteBootstrapStatusFile(dataDir, "verifying", 0.0, 0, expectedBytes, -1, "Verifying SHA-256 checksum before touching old block data...");
                std::string actualHex;
                if (!ComputeFileSha256Hex(partPath, dataDir, actualHex) || actualHex != expectedHex) {
                    finalMsg = "SHA-256 checksum mismatch! Download discarded; existing block data was preserved.";
                } else {
                    // 2e. Inspect tar entries BEFORE deleting old blocks
                    WriteBootstrapStatusFile(dataDir, "verifying", 98.0, expectedBytes, expectedBytes, -1, "Inspecting archive contents (blocking any non-block paths)...");
                    std::vector<std::string> listArgs;
                    listArgs.push_back("-tzf");
                    listArgs.push_back(partPath.string());
                    std::string tarListing;
                    int listCode = -1;
                    std::string listErr;
                    if (!RunToolSync(tarTool, listArgs, true, tarListing, listCode, NULL) || listCode != 0) {
                        finalMsg = "Could not inspect bootstrap tar archive. Existing block data was preserved.";
                    } else if (!ValidateBootstrapTarListing(tarListing, listErr)) {
                        finalMsg = listErr;
                    } else {
                        // 3. SAFE DELETE of ONLY old blk*.dat & txleveldb/ (wallet.dat & database/ untouched!)
                        WriteBootstrapStatusFile(dataDir, "extracting", 15.0, -1, -1, -1, "Removing old blk*.dat and txleveldb/ (wallet.dat preserved)...");
                        std::string delErr;
                        if (!DeleteOldBlockDataOnly(dataDir, delErr)) {
                            finalMsg = delErr;
                        } else {
                            // 4. Extract verified archive into dataDir
                            WriteBootstrapStatusFile(dataDir, "extracting", 45.0, -1, -1, -1, "Extracting verified blockchain data into data directory...");
                            std::vector<std::string> extArgs;
                            extArgs.push_back("-xzf");
                            extArgs.push_back(partPath.string());
                            extArgs.push_back("-C");
                            extArgs.push_back(dataDir.string());
                            int extCode = -1;
                            if (!RunToolSync(tarTool, extArgs, false, dummyOut, extCode, NULL) || extCode != 0) {
                                finalMsg = "Bootstrap extraction failed (tar error). Daemon will restart and recover via P2P.";
                            } else {
                                boost::filesystem::remove(dataDir / "txleveldb" / "LOCK", ec);
                                success = true;
                                finalMsg = "Bootstrap resync complete! Restarting XCCX PhoeniX wallet...";
                            }
                        }
                    }
                }
            }
        }
    }

    boost::filesystem::remove(partPath, ec);
    boost::filesystem::remove(shaPath, ec);

    WriteBootstrapStatusFile(dataDir, success ? "ready" : "error", success ? 100.0 : -1.0, -1, -1, 0, finalMsg);
    SleepMs(1800);
    StopWorkerHttpServer();

    // Close the stale chromeless app window on successful bootstrap so only the fresh window stays open
    if (success) {
        CloseOldPhoenixAppWindows();
        SleepMs(250);
    }

    // 5. Restart blockchaincoinx.exe cleanly so the wallet comes right back up
    LaunchFreshPhoenixInstance(exePath, dataDir, port);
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
    if (mapArgs.count("-phoenixbootstrapworker")) {
        RunPhoenixBootstrapWorker();
#ifdef WIN32
        ExitProcess(0);
#else
        _exit(0);
#endif
    }

    g_fPortableActive = false;
    if (mapArgs.count("-datadir")) {
#ifdef WIN32
        if (GetBoolArg("-phoenixui", fDefaultPortable) && !GetBoolArg("-phoenixnobrowser", false)) {
            if (TryReopenExistingPhoenixInstance(mapArgs["-datadir"])) {
                ExitProcess(0);
            }
        }
        StartPhoenixStartupSplashIfEnabled(fDefaultPortable, boost::filesystem::path(mapArgs["-datadir"]));
#endif
        return false;
    }
    if (!GetBoolArg("-portable", fDefaultPortable)) {
#ifdef WIN32
        StartPhoenixStartupSplashIfEnabled(fDefaultPortable, GetDefaultDataDir());
#endif
        return false;
    }

    boost::filesystem::path exeDir = GetExecutableDirectory();
    boost::filesystem::path targetDir = exeDir / "xccx-phoenix";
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
#ifdef WIN32
        if (GetBoolArg("-phoenixui", fDefaultPortable) && !GetBoolArg("-phoenixnobrowser", false)) {
            ShowPhoenixWin32Alert(
                "XCCX PhoeniX - Cannot Create Data Folder",
                "Could not create wallet data folder:\n" + targetDir.string() +
                "\n\nReason: " + ec.message() +
                "\n\nCheck folder permissions or move blockchaincoinx.exe to a writable drive/folder.",
                false);
        }
#endif
        return false;
    }

    mapArgs["-datadir"] = targetDir.string();
    g_fPortableActive = isPortable;
#ifdef WIN32
    StartPhoenixStartupSplashIfEnabled(fDefaultPortable, targetDir);
#endif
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

#ifdef WIN32
        // On Windows, SO_REUSEADDR allows two processes to bind the exact same
        // listening port, causing connections to route to an older background process.
        // Use SO_EXCLUSIVEADDRUSE so bind() fails cleanly and advances to the next port.
#ifdef SO_EXCLUSIVEADDRUSE
        int exclusive = 1;
        setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
#endif
#else
        int reuse = 1;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
#endif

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
#ifdef WIN32
        ClosePhoenixStartupSplash();
        if (!GetBoolArg("-phoenixnobrowser", false)) {
            std::ostringstream msg;
            msg << "Could not bind any local PhoeniX UI port on 127.0.0.1:"
                << basePort << "-" << (basePort + 19) << ".\n\n"
                << "Close other PhoeniX instances or launch with -phoenixport=<port>.";
            ShowPhoenixWin32Alert("XCCX PhoeniX - Local UI Port Unavailable", msg.str(), false);
        }
#endif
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
#ifdef WIN32
        ClosePhoenixStartupSplash();
        if (!GetBoolArg("-phoenixnobrowser", false)) {
            ShowPhoenixWin32Alert(
                "XCCX PhoeniX - UI Startup Failed",
                "Failed to start the embedded local wallet UI listener thread.",
                false);
        }
#endif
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
        // Let the user briefly see 100% Done loading as the browser window comes up, then close splash
        Sleep(250);
        ClosePhoenixStartupSplash();
#else
        OpenSystemBrowser(launchUrl);
#endif
    } else {
#ifdef WIN32
        ClosePhoenixStartupSplash();
#endif
    }
    return true;
}

void StopPhoenixUI()
{
    g_fPhoenixStop = true;
#ifdef WIN32
    ClosePhoenixStartupSplash();
    DisconnectPhoenixWin32Alerts();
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
