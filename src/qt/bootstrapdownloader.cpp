// Copyright (c) 2026 BlockChainCoinX developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef WIN32
#include <unistd.h>
#include <sys/select.h>
#endif
#include "compat.h"
#include "bootstrapdownloader.h"
#include "util.h"

#include <QApplication>
#include <QEventLoop>
#include <QProgressDialog>

#include <boost/filesystem.hpp>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <zlib.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

static const char *kDefaultBootstrapUrl =
    "https://139.180.174.204/bootstrap/xccx-lite-latest.tar.gz";

// Hard caps to protect end-user disk/memory from malformed or hostile archives.
static const uint64_t kMaxArchiveBytes      = 1536ULL * 1024ULL * 1024ULL; // 1.5 GB compressed
static const uint64_t kMaxSingleFileBytes   = 512ULL  * 1024ULL * 1024ULL; // 512 MB per entry
static const uint64_t kMaxTotalExtractBytes = 2048ULL * 1024ULL * 1024ULL; // 2.0 GB extracted
static const size_t   kMaxSha256BodyBytes   = 4096;
static const size_t   kMaxHeaderBytes       = 65536;
static const int      kMaxRedirects         = 5;
static const int      kConnectTimeoutMs     = 15000;
static const int      kIoSliceTimeoutMs     = 2000;
static const int      kMaxConsecutiveTimeouts = 15; // 30s stall limit

// Let's Encrypt official root certificates (ISRG Root X1 valid to 2035, ISRG Root X2 valid to 2040).
// Bundled so static OpenSSL 1.0.2u verifies Let's Encrypt HTTPS certificates out of the box on Windows & Linux.
static const char *kIsrgRootX1Pem =
    "-----BEGIN CERTIFICATE-----\n"
    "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\n"
    "-----END CERTIFICATE-----\n";

static const char *kIsrgRootX2Pem =
    "-----BEGIN CERTIFICATE-----\n"
    "MIICGzCCAaGgAwIBAgIQQdKd0XLq7qeAwSxs6S+HUjAKBggqhkjOPQQDAzBPMQsw\n"
    "CQYDVQQGEwJVUzEpMCcGA1UEChMgSW50ZXJuZXQgU2VjdXJpdHkgUmVzZWFyY2gg\n"
    "R3JvdXAxFTATBgNVBAMTDElTUkcgUm9vdCBYMjAeFw0yMDA5MDQwMDAwMDBaFw00\n"
    "MDA5MTcxNjAwMDBaME8xCzAJBgNVBAYTAlVTMSkwJwYDVQQKEyBJbnRlcm5ldCBT\n"
    "ZWN1cml0eSBSZXNlYXJjaCBHcm91cDEVMBMGA1UEAxMMSVNSRyBSb290IFgyMHYw\n"
    "EAYHKoZIzj0CAQYFK4EEACIDYgAEzZvVn4CDCuwJSvMWSj5cz3es3mcFDR0HttwW\n"
    "+1qLFNvicWDEukWVEYmO6gbf9yoWHKS5xcUy4APgHoIYOIvXRdgKam7mAHf7AlF9\n"
    "ItgKbppbd9/w+kHsOdx1ymgHDB/qo0IwQDAOBgNVHQ8BAf8EBAMCAQYwDwYDVR0T\n"
    "AQH/BAUwAwEB/zAdBgNVHQ4EFgQUfEKWrt5LSDv6kviejM9ti6lyN5UwCgYIKoZI\n"
    "zj0EAwMDaAAwZQIwe3lORlCEwkSHRhtFcP9Ymd70/aTSVaYgLXTWNLxBo1BfASdW\n"
    "tL4ndQavEi51mI38AjEAi/V3bNTIZargCyzuFJ0nN6T5U6VR5CmD1/iQMVtCnwr1\n"
    "/q4AaOeMSQ+2b1tbFfLn\n"
    "-----END CERTIFICATE-----\n";

struct ParsedUrl
{
    bool fHttps;
    std::string host;
    std::string port;
    std::string path;
};

static std::string ToLowerAscii(const std::string &s)
{
    std::string out = s;
    for (size_t i = 0; i < out.size(); ++i)
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(out[i])));
    return out;
}

static std::string TrimAscii(const std::string &s)
{
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n'))
        ++start;
    size_t end = s.size();
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n'))
        --end;
    return s.substr(start, end - start);
}

static bool IsIpLiteral(const std::string &host)
{
    if (host.empty())
        return false;
    if (host.find(':') != std::string::npos)
        return true; // IPv6
    int dots = 0;
    int octet = 0;
    int digits = 0;
    for (size_t i = 0; i < host.size(); ++i)
    {
        char c = host[i];
        if (c >= '0' && c <= '9')
        {
            octet = octet * 10 + (c - '0');
            ++digits;
            if (digits > 3 || octet > 255)
                return false;
        }
        else if (c == '.')
        {
            if (digits == 0)
                return false;
            ++dots;
            octet = 0;
            digits = 0;
        }
        else
        {
            return false;
        }
    }
    return dots == 3 && digits > 0;
}

static bool ParseHttpUrl(const std::string &url, ParsedUrl &out)
{
    std::string lower = ToLowerAscii(url);
    size_t pos = 0;
    if (lower.compare(0, 8, "https://") == 0)
    {
        out.fHttps = true;
        pos = 8;
    }
    else if (lower.compare(0, 7, "http://") == 0)
    {
        out.fHttps = false;
        pos = 7;
    }
    else
    {
        return false;
    }

    size_t slash = url.find('/', pos);
    std::string authority;
    if (slash == std::string::npos)
    {
        authority = url.substr(pos);
        out.path = "/";
    }
    else
    {
        authority = url.substr(pos, slash - pos);
        out.path = url.substr(slash);
    }

    if (authority.empty())
        return false;

    if (authority[0] == '[')
    {
        size_t closeBracket = authority.find(']');
        if (closeBracket == std::string::npos)
            return false;
        out.host = authority.substr(1, closeBracket - 1);
        if (closeBracket + 1 < authority.size() && authority[closeBracket + 1] == ':')
            out.port = authority.substr(closeBracket + 2);
        else
            out.port = out.fHttps ? "443" : "80";
    }
    else
    {
        size_t colon = authority.rfind(':');
        if (colon != std::string::npos)
        {
            out.host = authority.substr(0, colon);
            out.port = authority.substr(colon + 1);
        }
        else
        {
            out.host = authority;
            out.port = out.fHttps ? "443" : "80";
        }
    }

    if (out.host.empty() || out.port.empty())
        return false;
    for (size_t i = 0; i < out.port.size(); ++i)
    {
        if (out.port[i] < '0' || out.port[i] > '9')
            return false;
    }
    return true;
}

static std::string DeriveSha256Url(const std::string &archiveUrl)
{
    const std::string suffix = ".tar.gz";
    if (archiveUrl.size() > suffix.size() &&
        archiveUrl.compare(archiveUrl.size() - suffix.size(), suffix.size(), suffix) == 0)
    {
        return archiveUrl.substr(0, archiveUrl.size() - suffix.size()) + ".sha256";
    }
    return archiveUrl + ".sha256";
}

static bool ParseExpectedSha256(const std::string &body, std::string &hexOut)
{
    std::string trimmed = TrimAscii(body);
    if (trimmed.size() < 64)
        return false;
    std::string cand = ToLowerAscii(trimmed.substr(0, 64));
    for (size_t i = 0; i < 64; ++i)
    {
        char c = cand[i];
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!ok)
            return false;
    }
    if (trimmed.size() > 64 && !std::isspace(static_cast<unsigned char>(trimmed[64])))
        return false;
    hexOut = cand;
    return true;
}

static std::string Sha256DigestToHex(const unsigned char digest[SHA256_DIGEST_LENGTH])
{
    static const char *kHex = "0123456789abcdef";
    std::string out(SHA256_DIGEST_LENGTH * 2, '0');
    for (int i = 0; i < SHA256_DIGEST_LENGTH; ++i)
    {
        out[i * 2]     = kHex[(digest[i] >> 4) & 0x0f];
        out[i * 2 + 1] = kHex[digest[i] & 0x0f];
    }
    return out;
}

static bool AddPemCertToStore(X509_STORE *store, const char *pem)
{
    if (!store || !pem)
        return false;
    BIO *bio = BIO_new_mem_buf(const_cast<char *>(pem), -1);
    if (!bio)
        return false;
    X509 *cert = PEM_read_bio_X509(bio, NULL, NULL, NULL);
    BIO_free(bio);
    if (!cert)
        return false;
    X509_STORE_add_cert(store, cert);
    X509_free(cert);
    return true;
}

static void EnsureOpenSslInit()
{
    static bool fInitialized = false;
    if (!fInitialized)
    {
        SSL_library_init();
        SSL_load_error_strings();
        OpenSSL_add_all_algorithms();
        fInitialized = true;
    }
}

class WinsockGuard
{
public:
    bool fOk;
    WinsockGuard() : fOk(true)
    {
#ifdef WIN32
        WSADATA wsadata;
        fOk = (WSAStartup(MAKEWORD(2, 2), &wsadata) == 0);
#endif
    }
    ~WinsockGuard()
    {
#ifdef WIN32
        if (fOk)
            WSACleanup();
#endif
    }
};

static bool SetSocketBlocking(SOCKET sock, bool fBlocking)
{
#ifdef WIN32
    u_long mode = fBlocking ? 0 : 1;
    return ioctlsocket(sock, FIONBIO, &mode) == 0;
#else
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags < 0)
        return false;
    if (fBlocking)
        flags &= ~O_NONBLOCK;
    else
        flags |= O_NONBLOCK;
    return fcntl(sock, F_SETFL, flags) == 0;
#endif
}

static void SetSocketTimeouts(SOCKET sock, int timeoutMs)
{
#ifdef WIN32
    DWORD tv = static_cast<DWORD>(timeoutMs);
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&tv), sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&tv), sizeof(tv));
#else
    struct timeval tv;
    tv.tv_sec  = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&tv), sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&tv), sizeof(tv));
#endif
}

static bool IsTimeoutError()
{
#ifdef WIN32
    int err = WSAGetLastError();
    return err == WSAETIMEDOUT || err == WSAEWOULDBLOCK;
#else
    int err = errno;
    return err == EAGAIN || err == EWOULDBLOCK || err == EINTR;
#endif
}

static SOCKET ConnectWithTimeout(const std::string &host, const std::string &port,
                                 const BootstrapWorker *worker, std::string &errOut)
{
    struct addrinfo hints;
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host.c_str(), port.c_str(), &hints, &res);
    if (gai != 0 || !res)
    {
        errOut = "DNS lookup failed for " + host;
        return INVALID_SOCKET;
    }

    SOCKET sock = INVALID_SOCKET;
    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next)
    {
        if (worker && worker->isCancelled())
        {
            errOut = "Cancelled";
            break;
        }

        SOCKET s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == INVALID_SOCKET)
            continue;

        SetSocketBlocking(s, false);
        int rc = connect(s, ai->ai_addr, static_cast<int>(ai->ai_addrlen));
        bool fConnected = (rc == 0);

        if (!fConnected)
        {
#ifdef WIN32
            int err = WSAGetLastError();
            bool fInProgress = (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS);
#else
            int err = errno;
            bool fInProgress = (err == EINPROGRESS || err == EWOULDBLOCK);
#endif
            if (fInProgress)
            {
                int waitedMs = 0;
                while (waitedMs < kConnectTimeoutMs)
                {
                    if (worker && worker->isCancelled())
                    {
                        errOut = "Cancelled";
                        break;
                    }
                    fd_set wfds;
                    FD_ZERO(&wfds);
                    FD_SET(s, &wfds);
                    struct timeval tv;
                    tv.tv_sec = 0;
                    tv.tv_usec = 250000; // 250ms slice
                    int sel = select(static_cast<int>(s) + 1, NULL, &wfds, NULL, &tv);
                    if (sel > 0)
                    {
                        int soErr = 0;
                        socklen_t soLen = sizeof(soErr);
                        if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&soErr), &soLen) == 0 && soErr == 0)
                            fConnected = true;
                        break;
                    }
                    else if (sel < 0)
                    {
                        break;
                    }
                    waitedMs += 250;
                }
            }
        }

        if (fConnected)
        {
            SetSocketBlocking(s, true);
            SetSocketTimeouts(s, kIoSliceTimeoutMs);
            sock = s;
            break;
        }
        closesocket(s);
    }

    freeaddrinfo(res);
    if (sock == INVALID_SOCKET && errOut.empty())
        errOut = "Could not connect to " + host + ":" + port;
    return sock;
}

class HttpTransport
{
public:
    SOCKET sock;
    SSL_CTX *ctx;
    SSL *ssl;

    HttpTransport() : sock(INVALID_SOCKET), ctx(NULL), ssl(NULL) {}

    ~HttpTransport()
    {
        Close();
    }

    void Close()
    {
        if (ssl)
        {
            SSL_shutdown(ssl);
            SSL_free(ssl);
            ssl = NULL;
        }
        if (ctx)
        {
            SSL_CTX_free(ctx);
            ctx = NULL;
        }
        if (sock != INVALID_SOCKET)
        {
            closesocket(sock);
        }
    }

    bool Connect(const ParsedUrl &u, const BootstrapWorker *worker, std::string &errOut)
    {
        Close();
        sock = ConnectWithTimeout(u.host, u.port, worker, errOut);
        if (sock == INVALID_SOCKET)
            return false;

        if (!u.fHttps)
            return true;

        EnsureOpenSslInit();
        ctx = SSL_CTX_new(SSLv23_client_method());
        if (!ctx)
        {
            errOut = "SSL_CTX_new failed";
            return false;
        }
        SSL_CTX_set_options(ctx, SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3);
        SSL_CTX_set_default_verify_paths(ctx);
        X509_STORE *store = SSL_CTX_get_cert_store(ctx);
        AddPemCertToStore(store, kIsrgRootX1Pem);
        AddPemCertToStore(store, kIsrgRootX2Pem);
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);

        ssl = SSL_new(ctx);
        if (!ssl)
        {
            errOut = "SSL_new failed";
            return false;
        }

        X509_VERIFY_PARAM *param = SSL_get0_param(ssl);
        X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        if (IsIpLiteral(u.host))
        {
            if (X509_VERIFY_PARAM_set1_ip_asc(param, u.host.c_str()) != 1)
            {
                errOut = "Invalid TLS IP host: " + u.host;
                return false;
            }
        }
        else
        {
            SSL_set_tlsext_host_name(ssl, u.host.c_str());
            if (X509_VERIFY_PARAM_set1_host(param, u.host.c_str(), 0) != 1)
            {
                errOut = "Invalid TLS hostname: " + u.host;
                return false;
            }
        }

        SSL_set_fd(ssl, static_cast<int>(sock));

        int timeouts = 0;
        while (true)
        {
            if (worker && worker->isCancelled())
            {
                errOut = "Cancelled";
                return false;
            }
            int rc = SSL_connect(ssl);
            if (rc == 1)
                break;
            int sslErr = SSL_get_error(ssl, rc);
            if ((sslErr == SSL_ERROR_WANT_READ || sslErr == SSL_ERROR_WANT_WRITE ||
                 (sslErr == SSL_ERROR_SYSCALL && IsTimeoutError())) &&
                ++timeouts < kMaxConsecutiveTimeouts)
            {
                continue;
            }
            unsigned long e = ERR_get_error();
            char ebuf[256];
            ERR_error_string_n(e, ebuf, sizeof(ebuf));
            errOut = std::string("TLS handshake failed: ") + ebuf;
            return false;
        }

        long verifyRes = SSL_get_verify_result(ssl);
        if (verifyRes != X509_V_OK)
        {
            errOut = std::string("TLS certificate verification failed: ") +
                     X509_verify_cert_error_string(verifyRes);
            return false;
        }
        return true;
    }

    bool WriteAll(const char *buf, size_t len, const BootstrapWorker *worker, std::string &errOut)
    {
        size_t sent = 0;
        int timeouts = 0;
        while (sent < len)
        {
            if (worker && worker->isCancelled())
            {
                errOut = "Cancelled";
                return false;
            }
            int n = 0;
            if (ssl)
                n = SSL_write(ssl, buf + sent, static_cast<int>(len - sent));
            else
                n = send(sock, buf + sent, static_cast<int>(len - sent), MSG_NOSIGNAL);

            if (n > 0)
            {
                sent += static_cast<size_t>(n);
                timeouts = 0;
                continue;
            }

            if (ssl)
            {
                int sslErr = SSL_get_error(ssl, n);
                if ((sslErr == SSL_ERROR_WANT_READ || sslErr == SSL_ERROR_WANT_WRITE ||
                     (sslErr == SSL_ERROR_SYSCALL && IsTimeoutError())) &&
                    ++timeouts < kMaxConsecutiveTimeouts)
                    continue;
            }
            else if (IsTimeoutError() && ++timeouts < kMaxConsecutiveTimeouts)
            {
                continue;
            }

            errOut = "Socket write failed";
            return false;
        }
        return true;
    }

    // Returns >0 bytes read, 0 on clean EOF, -1 on error/cancel.
    int ReadSome(char *buf, size_t cap, const BootstrapWorker *worker, std::string &errOut)
    {
        int timeouts = 0;
        while (true)
        {
            if (worker && worker->isCancelled())
            {
                errOut = "Cancelled";
                return -1;
            }
            int n = 0;
            if (ssl)
                n = SSL_read(ssl, buf, static_cast<int>(cap));
            else
                n = recv(sock, buf, static_cast<int>(cap), 0);

            if (n > 0)
                return n;

            if (ssl)
            {
                int sslErr = SSL_get_error(ssl, n);
                if (sslErr == SSL_ERROR_ZERO_RETURN)
                    return 0;
                if (sslErr == SSL_ERROR_SYSCALL && n == 0)
                    return 0;
                if ((sslErr == SSL_ERROR_WANT_READ || sslErr == SSL_ERROR_WANT_WRITE ||
                     (sslErr == SSL_ERROR_SYSCALL && IsTimeoutError())) &&
                    ++timeouts < kMaxConsecutiveTimeouts)
                    continue;
                errOut = "TLS read failed";
                return -1;
            }
            else
            {
                if (n == 0)
                    return 0;
                if (IsTimeoutError() && ++timeouts < kMaxConsecutiveTimeouts)
                    continue;
                errOut = "Socket read failed";
                return -1;
            }
        }
    }
};

struct HttpBodySink
{
    FILE *fp;
    std::string *strOut;
    SHA256_CTX sha;
    bool fHash;
    uint64_t nWritten;
    uint64_t nMaxBytes;
    uint64_t nContentLength;
    BootstrapWorker *worker;
    int nLastReportedPermille;

    HttpBodySink()
        : fp(NULL), strOut(NULL), fHash(false), nWritten(0),
          nMaxBytes(0), nContentLength(0), worker(NULL), nLastReportedPermille(-1)
    {
    }

    bool Write(const char *data, size_t len, std::string &errOut)
    {
        if (len == 0)
            return true;
        if (nMaxBytes > 0 && nWritten + len > nMaxBytes)
        {
            errOut = "Downloaded file exceeds safety size limit";
            return false;
        }
        if (fHash)
            SHA256_Update(&sha, data, len);
        if (fp)
        {
            if (std::fwrite(data, 1, len, fp) != len)
            {
                errOut = "Disk write error while saving bootstrap archive";
                return false;
            }
        }
        if (strOut)
            strOut->append(data, len);
        nWritten += len;
        return true;
    }
};

static bool HttpFetch(const std::string &startUrl,
                      HttpBodySink &sink,
                      BootstrapWorker *worker,
                      bool fReportProgress,
                      std::string &errOut)
{
    std::string currentUrl = startUrl;
    for (int hop = 0; hop <= kMaxRedirects; ++hop)
    {
        ParsedUrl u;
        if (!ParseHttpUrl(currentUrl, u))
        {
            errOut = "Invalid URL: " + currentUrl;
            return false;
        }

        HttpTransport tr;
        if (!tr.Connect(u, worker, errOut))
            return false;

        std::string hostHeader = u.host;
        if ((u.fHttps && u.port != "443") || (!u.fHttps && u.port != "80"))
            hostHeader += ":" + u.port;

        std::string req =
            "GET " + u.path + " HTTP/1.1\r\n"
            "Host: " + hostHeader + "\r\n"
            "User-Agent: blockchaincoinx-qt-lite/1.1\r\n"
            "Accept: */*\r\n"
            "Connection: close\r\n\r\n";

        if (!tr.WriteAll(req.data(), req.size(), worker, errOut))
            return false;

        // Read response headers
        std::string headerBuf;
        size_t headerEnd = std::string::npos;
        char chunk[4096];
        while (headerEnd == std::string::npos)
        {
            int n = tr.ReadSome(chunk, sizeof(chunk), worker, errOut);
            if (n < 0)
                return false;
            if (n == 0)
            {
                errOut = "Connection closed before HTTP headers completed";
                return false;
            }
            headerBuf.append(chunk, static_cast<size_t>(n));
            if (headerBuf.size() > kMaxHeaderBytes)
            {
                errOut = "HTTP response headers too large";
                return false;
            }
            headerEnd = headerBuf.find("\r\n\r\n");
        }

        std::string headersOnly = headerBuf.substr(0, headerEnd);
        std::string leftover = headerBuf.substr(headerEnd + 4);

        // Parse status line
        size_t lineEnd = headersOnly.find("\r\n");
        std::string statusLine = (lineEnd == std::string::npos) ? headersOnly : headersOnly.substr(0, lineEnd);
        size_t sp1 = statusLine.find(' ');
        if (sp1 == std::string::npos)
        {
            errOut = "Malformed HTTP status line";
            return false;
        }
        int statusCode = std::atoi(statusLine.c_str() + sp1 + 1);

        std::string location;
        bool fChunked = false;
        bool fHasContentLength = false;
        uint64_t contentLength = 0;

        size_t pos = (lineEnd == std::string::npos) ? headersOnly.size() : lineEnd + 2;
        while (pos < headersOnly.size())
        {
            size_t next = headersOnly.find("\r\n", pos);
            std::string line = (next == std::string::npos)
                                   ? headersOnly.substr(pos)
                                   : headersOnly.substr(pos, next - pos);
            pos = (next == std::string::npos) ? headersOnly.size() : next + 2;

            size_t colon = line.find(':');
            if (colon == std::string::npos)
                continue;
            std::string key = ToLowerAscii(TrimAscii(line.substr(0, colon)));
            std::string val = TrimAscii(line.substr(colon + 1));

            if (key == "location")
            {
                location = val;
            }
            else if (key == "content-length")
            {
                char *endp = NULL;
                unsigned long long parsed = std::strtoull(val.c_str(), &endp, 10);
                if (endp && *endp == '\0')
                {
                    fHasContentLength = true;
                    contentLength = static_cast<uint64_t>(parsed);
                }
            }
            else if (key == "transfer-encoding")
            {
                if (ToLowerAscii(val).find("chunked") != std::string::npos)
                    fChunked = true;
            }
        }

        if (statusCode == 301 || statusCode == 302 || statusCode == 303 ||
            statusCode == 307 || statusCode == 308)
        {
            if (location.empty())
            {
                errOut = "HTTP redirect without Location header";
                return false;
            }
            if (location[0] == '/')
            {
                std::string scheme = u.fHttps ? "https://" : "http://";
                currentUrl = scheme + hostHeader + location;
            }
            else
            {
                currentUrl = location;
            }
            continue;
        }

        if (statusCode != 200)
        {
            errOut = strprintf("Server returned HTTP %d", statusCode);
            return false;
        }

        sink.nContentLength = fHasContentLength ? contentLength : 0;
        if (sink.nMaxBytes > 0 && fHasContentLength && contentLength > sink.nMaxBytes)
        {
            errOut = "Remote archive exceeds safety size limit";
            return false;
        }

        std::vector<char> ioBuf(32768);

        if (!fChunked)
        {
            if (!leftover.empty())
            {
                if (!sink.Write(leftover.data(), leftover.size(), errOut))
                    return false;
            }

            while (!fHasContentLength || sink.nWritten < contentLength)
            {
                int n = tr.ReadSome(&ioBuf[0], ioBuf.size(), worker, errOut);
                if (n < 0)
                    return false;
                if (n == 0)
                    break;
                if (!sink.Write(&ioBuf[0], static_cast<size_t>(n), errOut))
                    return false;

                if (fReportProgress && worker)
                {
                    if (fHasContentLength && contentLength > 0)
                    {
                        int permille = static_cast<int>((sink.nWritten * 1000ULL) / contentLength);
                        if (permille > 1000) permille = 1000;
                        if (sink.nLastReportedPermille < 0)
                            worker->notifyRange(0, 1000);
                        if (permille != sink.nLastReportedPermille)
                        {
                            sink.nLastReportedPermille = permille;
                            double mbDone = static_cast<double>(sink.nWritten) / (1024.0 * 1024.0);
                            double mbTot  = static_cast<double>(contentLength) / (1024.0 * 1024.0);
                            int pct = permille / 10;
                            worker->notifyValue(permille);
                            worker->notifyStatus(
                                QString("Downloading pruned blockchain snapshot... %1% (%2 / %3 MB)")
                                    .arg(pct)
                                    .arg(mbDone, 0, 'f', 1)
                                    .arg(mbTot, 0, 'f', 1));
                        }
                    }
                    else
                    {
                        double mbDone = static_cast<double>(sink.nWritten) / (1024.0 * 1024.0);
                        worker->notifyStatus(
                            QString("Downloading pruned blockchain snapshot... %1 MB")
                                .arg(mbDone, 0, 'f', 1));
                    }
                }
            }

            if (fHasContentLength && sink.nWritten < contentLength)
            {
                errOut = "Download truncated before Content-Length reached";
                return false;
            }
            return true;
        }
        else
        {
            // Minimal RFC 7230 chunked transfer decoder
            std::string pending = leftover;
            while (true)
            {
                size_t crlf = pending.find("\r\n");
                while (crlf == std::string::npos)
                {
                    int n = tr.ReadSome(&ioBuf[0], ioBuf.size(), worker, errOut);
                    if (n <= 0)
                    {
                        if (errOut.empty())
                            errOut = "Unexpected EOF in chunked response";
                        return false;
                    }
                    pending.append(&ioBuf[0], static_cast<size_t>(n));
                    crlf = pending.find("\r\n");
                }

                std::string sizeHex = TrimAscii(pending.substr(0, crlf));
                size_t semi = sizeHex.find(';');
                if (semi != std::string::npos)
                    sizeHex = sizeHex.substr(0, semi);
                unsigned long long chunkSize = std::strtoull(sizeHex.c_str(), NULL, 16);
                pending.erase(0, crlf + 2);

                if (chunkSize == 0)
                    return true;

                uint64_t remaining = static_cast<uint64_t>(chunkSize);
                while (remaining > 0)
                {
                    if (!pending.empty())
                    {
                        size_t take = (pending.size() < remaining) ? pending.size() : static_cast<size_t>(remaining);
                        if (!sink.Write(pending.data(), take, errOut))
                            return false;
                        pending.erase(0, take);
                        remaining -= take;
                        continue;
                    }
                    int n = tr.ReadSome(&ioBuf[0], ioBuf.size(), worker, errOut);
                    if (n <= 0)
                    {
                        if (errOut.empty())
                            errOut = "Unexpected EOF in chunked body";
                        return false;
                    }
                    pending.append(&ioBuf[0], static_cast<size_t>(n));
                }

                while (pending.size() < 2)
                {
                    int n = tr.ReadSome(&ioBuf[0], ioBuf.size(), worker, errOut);
                    if (n <= 0)
                    {
                        if (errOut.empty())
                            errOut = "Unexpected EOF after chunk";
                        return false;
                    }
                    pending.append(&ioBuf[0], static_cast<size_t>(n));
                }
                if (pending[0] != '\r' || pending[1] != '\n')
                {
                    errOut = "Malformed chunked framing";
                    return false;
                }
                pending.erase(0, 2);
            }
        }
    }

    errOut = "Too many HTTP redirects";
    return false;
}

static bool GzReadExact(gzFile gz, void *buf, size_t len)
{
    unsigned char *p = static_cast<unsigned char *>(buf);
    size_t got = 0;
    while (got < len)
    {
        int n = gzread(gz, p + got, static_cast<unsigned int>(len - got));
        if (n <= 0)
            return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

static bool GzSkipBytes(gzFile gz, uint64_t count, const BootstrapWorker *worker)
{
    char scratch[16384];
    uint64_t left = count;
    while (left > 0)
    {
        if (worker && worker->isCancelled())
            return false;
        size_t step = (left < sizeof(scratch)) ? static_cast<size_t>(left) : sizeof(scratch);
        if (!GzReadExact(gz, scratch, step))
            return false;
        left -= step;
    }
    return true;
}

static bool ParseTarSize(const unsigned char field[12], uint64_t &sizeOut)
{
    if (field[0] & 0x80)
    {
        // GNU base-256 encoding
        uint64_t v = 0;
        for (int i = 1; i < 12; ++i)
            v = (v << 8) | field[i];
        sizeOut = v;
        return true;
    }
    uint64_t v = 0;
    bool fSeenDigit = false;
    for (int i = 0; i < 12; ++i)
    {
        unsigned char c = field[i];
        if (c == '\0' || c == ' ')
        {
            if (fSeenDigit)
                break;
            continue;
        }
        if (c < '0' || c > '7')
            return false;
        fSeenDigit = true;
        v = (v << 3) | static_cast<uint64_t>(c - '0');
    }
    sizeOut = v;
    return true;
}

static bool VerifyTarChecksum(const unsigned char hdr[512])
{
    uint64_t stored = 0;
    bool fSeen = false;
    for (int i = 148; i < 156; ++i)
    {
        unsigned char c = hdr[i];
        if (c == '\0' || c == ' ')
        {
            if (fSeen)
                break;
            continue;
        }
        if (c < '0' || c > '7')
            return false;
        fSeen = true;
        stored = (stored << 3) | static_cast<uint64_t>(c - '0');
    }
    if (!fSeen)
        return false;

    unsigned int unsignedSum = 0;
    int signedSum = 0;
    for (int i = 0; i < 512; ++i)
    {
        unsigned char u = (i >= 148 && i < 156) ? ' ' : hdr[i];
        unsignedSum += u;
        signedSum += static_cast<signed char>(u);
    }
    return (stored == unsignedSum) || (static_cast<int>(stored) == signedSum);
}

static bool IsSafeTarFilenameChar(char c)
{
    return (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') ||
           c == '.' || c == '_' || c == '-';
}

static bool IsAllowedBlockDatName(const std::string &name)
{
    // Exact pattern: blk0001.dat .. blk9999.dat
    if (name.size() != 11)
        return false;
    if (name.compare(0, 3, "blk") != 0 || name.compare(7, 4, ".dat") != 0)
        return false;
    for (int i = 3; i < 7; ++i)
    {
        if (name[i] < '0' || name[i] > '9')
            return false;
    }
    return true;
}

static bool NormalizeAndValidateTarPath(const std::string &rawPath,
                                        bool fIsDir,
                                        std::string &cleanRelPath)
{
    std::string p = rawPath;
    while (p.size() >= 2 && p[0] == '.' && p[1] == '/')
        p.erase(0, 2);
    while (!p.empty() && p[p.size() - 1] == '/')
        p.erase(p.size() - 1);

    if (p.empty() || p == ".")
    {
        if (fIsDir)
        {
            cleanRelPath = ".";
            return true;
        }
        return false;
    }

    if (p[0] == '/' || p.find('\\') != std::string::npos || p.find("..") != std::string::npos)
        return false;

    if (fIsDir)
    {
        if (p == "txleveldb")
        {
            cleanRelPath = "txleveldb";
            return true;
        }
        return false;
    }

    // Regular file allowlist:
    // 1) txleveldb/<safe-filename> (no nested subdirs)
    if (p.compare(0, 10, "txleveldb/") == 0)
    {
        std::string base = p.substr(10);
        if (base.empty() || base == "." || base == ".." || base.find('/') != std::string::npos)
            return false;
        for (size_t i = 0; i < base.size(); ++i)
        {
            if (!IsSafeTarFilenameChar(base[i]))
                return false;
        }
        cleanRelPath = p;
        return true;
    }

    // 2) blk0001.dat .. blk9999.dat at archive root
    if (IsAllowedBlockDatName(p))
    {
        cleanRelPath = p;
        return true;
    }

    return false;
}

static bool ExtractPrunedTarGz(const boost::filesystem::path &archivePath,
                               const boost::filesystem::path &stagingDir,
                               std::vector<std::string> &extractedBlockFiles,
                               BootstrapWorker *worker,
                               std::string &errOut)
{
    boost::system::error_code szEc;
    uint64_t archiveBytes = boost::filesystem::file_size(archivePath, szEc);
    if (szEc)
        archiveBytes = 0;

    gzFile gz = gzopen(archivePath.string().c_str(), "rb");
    if (!gz)
    {
        errOut = "Failed to open downloaded snapshot archive";
        return false;
    }

    if (worker && archiveBytes > 0)
    {
        worker->notifyRange(0, 100);
        worker->notifyValue(0);
    }

    boost::filesystem::create_directories(stagingDir / "txleveldb");

    uint64_t totalExtracted = 0;
    int lastExtractPct = -1;
    int zeroBlocks = 0;
    unsigned char hdr[512];
    std::vector<char> copyBuf(32768);

    while (true)
    {
        if (worker && worker->isCancelled())
        {
            gzclose(gz);
            errOut = "Cancelled";
            return false;
        }

        int got = gzread(gz, hdr, 512);
        if (got == 0)
            break;
        if (got < 0)
        {
            gzclose(gz);
            errOut = "Corrupt gzip stream in bootstrap archive";
            return false;
        }
        if (got < 512)
        {
            if (!GzReadExact(gz, hdr + got, static_cast<size_t>(512 - got)))
            {
                gzclose(gz);
                errOut = "Truncated tar header in bootstrap archive";
                return false;
            }
        }

        bool fAllZero = true;
        for (int i = 0; i < 512; ++i)
        {
            if (hdr[i] != 0)
            {
                fAllZero = false;
                break;
            }
        }
        if (fAllZero)
        {
            if (++zeroBlocks >= 2)
                break;
            continue;
        }
        zeroBlocks = 0;

        if (!VerifyTarChecksum(hdr))
        {
            gzclose(gz);
            errOut = "Invalid tar header checksum";
            return false;
        }

        uint64_t fileSize = 0;
        if (!ParseTarSize(hdr + 124, fileSize))
        {
            gzclose(gz);
            errOut = "Invalid tar entry size";
            return false;
        }

        char typeflag = static_cast<char>(hdr[156]);
        uint64_t paddedSize = ((fileSize + 511ULL) / 512ULL) * 512ULL;

        // Skip PAX extended metadata records cleanly
        if (typeflag == 'x' || typeflag == 'g')
        {
            if (fileSize > 1024 * 1024 || !GzSkipBytes(gz, paddedSize, worker))
            {
                gzclose(gz);
                errOut = "Failed skipping PAX header in archive";
                return false;
            }
            continue;
        }

        bool fIsDir = (typeflag == '5');
        bool fIsReg = (typeflag == '0' || typeflag == '\0');
        if (!fIsDir && !fIsReg)
        {
            gzclose(gz);
            errOut = "Archive contains disallowed non-regular entry (symlink/special)";
            return false;
        }

        size_t nameLen = 0;
        while (nameLen < 100 && hdr[nameLen] != '\0')
            ++nameLen;
        size_t prefixLen = 0;
        while (prefixLen < 155 && hdr[345 + prefixLen] != '\0')
            ++prefixLen;
        std::string name(reinterpret_cast<const char *>(hdr), nameLen);
        std::string prefix(reinterpret_cast<const char *>(hdr + 345), prefixLen);
        std::string fullName = prefix.empty() ? name : (prefix + "/" + name);

        std::string cleanRel;
        if (!NormalizeAndValidateTarPath(fullName, fIsDir, cleanRel))
        {
            gzclose(gz);
            errOut = "Archive contains disallowed path: " + fullName;
            return false;
        }

        if (fIsDir)
        {
            if (cleanRel != ".")
                boost::filesystem::create_directories(stagingDir / cleanRel);
            if (paddedSize > 0 && !GzSkipBytes(gz, paddedSize, worker))
            {
                gzclose(gz);
                errOut = "Failed skipping directory payload";
                return false;
            }
            continue;
        }

        if (fileSize > kMaxSingleFileBytes || totalExtracted + fileSize > kMaxTotalExtractBytes)
        {
            gzclose(gz);
            errOut = "Archive exceeds extracted size safety limits";
            return false;
        }

        boost::filesystem::path destPath = stagingDir / cleanRel;
        FILE *out = std::fopen(destPath.string().c_str(), "wb");
        if (!out)
        {
            gzclose(gz);
            errOut = "Unable to create file during extraction: " + cleanRel;
            return false;
        }

        uint64_t left = fileSize;
        while (left > 0)
        {
            if (worker && worker->isCancelled())
            {
                std::fclose(out);
                gzclose(gz);
                errOut = "Cancelled";
                return false;
            }
            size_t step = (left < copyBuf.size()) ? static_cast<size_t>(left) : copyBuf.size();
            if (!GzReadExact(gz, &copyBuf[0], step))
            {
                std::fclose(out);
                gzclose(gz);
                errOut = "Truncated entry data in bootstrap archive";
                return false;
            }
            if (std::fwrite(&copyBuf[0], 1, step, out) != step)
            {
                std::fclose(out);
                gzclose(gz);
                errOut = "Disk write error during extraction";
                return false;
            }
            left -= step;
            totalExtracted += step;

            if (worker && archiveBytes > 0)
            {
                z_off_t off = gzoffset(gz);
                if (off > 0)
                {
                    int pct = static_cast<int>((static_cast<uint64_t>(off) * 100ULL) / archiveBytes);
                    if (pct > 100) pct = 100;
                    if (pct != lastExtractPct)
                    {
                        lastExtractPct = pct;
                        worker->notifyValue(pct);
                        worker->notifyStatus(
                            QString("Extracting pruned blockchain snapshot... %1%").arg(pct));
                    }
                }
            }
        }
        std::fclose(out);

        uint64_t pad = paddedSize - fileSize;
        if (pad > 0 && !GzSkipBytes(gz, pad, worker))
        {
            gzclose(gz);
            errOut = "Truncated tar padding in bootstrap archive";
            return false;
        }

        if (IsAllowedBlockDatName(cleanRel))
            extractedBlockFiles.push_back(cleanRel);
    }

    gzclose(gz);

    if (!boost::filesystem::exists(stagingDir / "txleveldb" / "CURRENT"))
    {
        errOut = "Bootstrap archive missing txleveldb/CURRENT";
        return false;
    }
    if (extractedBlockFiles.empty())
    {
        errOut = "Bootstrap archive missing blk*.dat tail files";
        return false;
    }
    return true;
}

static void SafeRemoveAll(const boost::filesystem::path &p)
{
    boost::system::error_code ec;
    boost::filesystem::remove_all(p, ec);
}

static void SafeRemoveFile(const boost::filesystem::path &p)
{
    boost::system::error_code ec;
    boost::filesystem::remove(p, ec);
}

} // namespace

BootstrapWorker::BootstrapWorker(const QString &archiveUrl, const QString &dataDir, QObject *parent)
    : QThread(parent), strArchiveUrl(archiveUrl), strDataDir(dataDir), nCancel(0), fSuccess(false)
{
}

void BootstrapWorker::requestCancel()
{
    nCancel.testAndSetRelaxed(0, 1);
}

bool BootstrapWorker::isCancelled() const
{
    return nCancel.fetchAndAddRelaxed(0) != 0;
}

void BootstrapWorker::notifyStatus(const QString &text)
{
    emit statusChanged(text);
}

void BootstrapWorker::notifyRange(int minimum, int maximum)
{
    emit rangeChanged(minimum, maximum);
}

void BootstrapWorker::notifyValue(int value)
{
    emit valueChanged(value);
}

void BootstrapWorker::run()
{
    WinsockGuard wsa;
    if (!wsa.fOk)
    {
        strError = "Winsock initialization failed";
        return;
    }

    boost::filesystem::path dataDir(strDataDir.toStdString());
    boost::filesystem::path partPath = dataDir / ".bootstrap.tar.gz.part";
    boost::filesystem::path stagingDir = dataDir / ".bootstrap-staging";

    SafeRemoveFile(partPath);
    SafeRemoveAll(stagingDir);

    std::string archiveUrl = strArchiveUrl.toStdString();
    std::string shaUrl = DeriveSha256Url(archiveUrl);
    std::string err;

    notifyRange(0, 0);
    notifyStatus("Checking for pruned blockchain snapshot...");

    // Step 1: Fetch SHA-256 manifest
    std::string shaBody;
    HttpBodySink shaSink;
    shaSink.strOut = &shaBody;
    shaSink.nMaxBytes = kMaxSha256BodyBytes;
    shaSink.worker = this;

    if (!HttpFetch(shaUrl, shaSink, this, false, err))
    {
        strError = QString::fromStdString("Snapshot manifest unavailable: " + err);
        return;
    }

    std::string expectedSha256;
    if (!ParseExpectedSha256(shaBody, expectedSha256))
    {
        strError = "Invalid SHA-256 manifest format";
        return;
    }

    if (isCancelled())
    {
        strError = "Cancelled";
        return;
    }

    // Step 2: Stream archive to disk while computing SHA-256
    FILE *fp = std::fopen(partPath.string().c_str(), "wb");
    if (!fp)
    {
        strError = "Cannot create temporary bootstrap file in data directory";
        return;
    }

    HttpBodySink archiveSink;
    archiveSink.fp = fp;
    archiveSink.fHash = true;
    SHA256_Init(&archiveSink.sha);
    archiveSink.nMaxBytes = kMaxArchiveBytes;
    archiveSink.worker = this;

    notifyStatus("Downloading pruned blockchain snapshot...");
    bool fDownloaded = HttpFetch(archiveUrl, archiveSink, this, true, err);
    std::fclose(fp);

    if (!fDownloaded)
    {
        SafeRemoveFile(partPath);
        strError = QString::fromStdString("Download failed: " + err);
        return;
    }

    // Step 3: Verify SHA-256
    notifyRange(0, 0);
    notifyStatus("Verifying snapshot SHA-256 checksum...");

    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256_Final(digest, &archiveSink.sha);
    std::string actualSha256 = Sha256DigestToHex(digest);
    if (actualSha256 != expectedSha256)
    {
        SafeRemoveFile(partPath);
        strError = "Snapshot SHA-256 checksum mismatch";
        return;
    }

    // Step 4: Extract into staging directory with strict path allowlist
    notifyStatus("Extracting pruned blockchain snapshot...");
    std::vector<std::string> extractedBlocks;
    if (!ExtractPrunedTarGz(partPath, stagingDir, extractedBlocks, this, err))
    {
        SafeRemoveFile(partPath);
        SafeRemoveAll(stagingDir);
        strError = QString::fromStdString("Extraction failed: " + err);
        return;
    }

    // Step 5: Commit extracted files atomically into dataDir
    notifyStatus("Finalizing snapshot...");
    boost::system::error_code ec;
    boost::filesystem::rename(stagingDir / "txleveldb", dataDir / "txleveldb", ec);
    if (ec)
    {
        SafeRemoveFile(partPath);
        SafeRemoveAll(stagingDir);
        strError = QString::fromStdString("Failed moving txleveldb into datadir: " + ec.message());
        return;
    }

    for (size_t i = 0; i < extractedBlocks.size(); ++i)
    {
        boost::filesystem::path dst = dataDir / extractedBlocks[i];
        SafeRemoveFile(dst);
        boost::filesystem::rename(stagingDir / extractedBlocks[i], dst, ec);
        if (ec)
        {
            SafeRemoveAll(dataDir / "txleveldb");
            SafeRemoveFile(partPath);
            SafeRemoveAll(stagingDir);
            strError = QString::fromStdString("Failed moving block file into datadir: " + ec.message());
            return;
        }
    }

    SafeRemoveFile(partPath);
    SafeRemoveAll(stagingDir);
    fSuccess = true;
}

void MaybeRunBootstrap(QWidget *parent)
{
    if (GetBoolArg("-testnet", false) || GetBoolArg("-nobootstrap", false))
        return;

    boost::filesystem::path dataDir = GetDataDir();
    if (boost::filesystem::exists(dataDir / "txleveldb"))
        return;

    std::string url = GetArg("-bootstrapurl", kDefaultBootstrapUrl);
    if (url.empty())
        return;

    printf("First launch detected (no txleveldb); attempting fast pruned bootstrap from %s\n", url.c_str());

    QProgressDialog dialog(parent);
    dialog.setWindowTitle(QObject::tr("blockchaincoinx-qt-lite - Fast Bootstrap"));
    dialog.setLabelText(QObject::tr("Checking for pruned blockchain snapshot..."));
    dialog.setCancelButtonText(QObject::tr("Skip (sync via P2P)"));
    dialog.setRange(0, 0);
    dialog.setMinimumDuration(0);
    dialog.setMinimumWidth(440);
    dialog.setAutoClose(false);
    dialog.setAutoReset(false);
    dialog.setWindowModality(Qt::ApplicationModal);

    BootstrapWorker worker(QString::fromStdString(url), QString::fromStdString(dataDir.string()));

    QEventLoop loop;
    QObject::connect(&worker, SIGNAL(statusChanged(QString)), &dialog, SLOT(setLabelText(QString)));
    QObject::connect(&worker, SIGNAL(rangeChanged(int, int)), &dialog, SLOT(setRange(int, int)));
    QObject::connect(&worker, SIGNAL(valueChanged(int)), &dialog, SLOT(setValue(int)));
    QObject::connect(&dialog, SIGNAL(canceled()), &worker, SLOT(requestCancel()));
    QObject::connect(&worker, SIGNAL(finished()), &loop, SLOT(quit()));

    dialog.show();
    worker.start();
    loop.exec();
    worker.wait();
    dialog.close();

    if (worker.succeeded())
    {
        printf("Pruned bootstrap snapshot installed successfully.\n");
    }
    else
    {
        printf("Pruned bootstrap skipped (%s); falling back to normal P2P sync.\n",
               worker.errorMessage().toStdString().c_str());
    }
}
