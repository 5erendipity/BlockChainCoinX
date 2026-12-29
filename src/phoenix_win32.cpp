// Copyright (c) 2026 BlockChainCoinX Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
//
// Self-contained native Win32 desktop window + built-in Windows WebView2 host.
// - Zero external DLLs (loads EmbeddedBrowserWebView.dll directly from Windows'
//   Evergreen WebView2 Runtime registry path — no WebView2Loader.dll needed).
// - Zero external Edge/Chrome browser launch; owned directly by blockchaincoinx.exe.
// - Native white-background upright X icon on taskbar, title bar, and Alt+Tab.
// - Dark Windows 11 title bar + #0b0d0e background (zero white flash).
// - Closing the window cleanly triggers StartShutdown() to flush wallet.dat & LevelDB.
// - Automatically falls back to OpenSystemBrowser() if WebView2 Runtime is missing.

#ifdef WIN32

#include "compat.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <objbase.h>
#include <unknwn.h>

#include "phoenix_win32.h"
#include "init.h"
#include "sync.h"
#include "util.h"

#include <stdint.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

// Resource ID matching src/phoenix-res.rc
static const WORD kPhoenixIconResId = 101;

// Custom window messages
static const UINT WM_PHOENIX_SHUTDOWN = WM_APP + 101;
static const UINT WM_PHOENIX_FALLBACK = WM_APP + 102;

// ---------------------------------------------------------------------------
// Minimal Microsoft WebView2 COM ABI definitions (exact MIDL vtable order)
// ---------------------------------------------------------------------------

struct EventRegistrationToken {
    int64_t value;
};

struct COREWEBVIEW2_COLOR {
    BYTE A;
    BYTE R;
    BYTE G;
    BYTE B;
};

struct ICoreWebView2Settings;
struct ICoreWebView2;
struct ICoreWebView2Controller;
struct ICoreWebView2Controller2;
struct ICoreWebView2Environment;
struct ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler;
struct ICoreWebView2CreateCoreWebView2ControllerCompletedHandler;

static const IID kIID_EnvCompleted = {
    0x4E8A3389, 0xC9D8, 0x4BD2, {0xB6, 0xB5, 0x12, 0x4F, 0xEE, 0x6C, 0xC1, 0x4D}
};
static const IID kIID_CtrlCompleted = {
    0x6C4819F3, 0xC9B7, 0x4260, {0x81, 0x27, 0xC9, 0xF5, 0xBD, 0xE7, 0xF6, 0x8C}
};
static const IID kIID_Controller2 = {
    0xC979903E, 0xD4CA, 0x4228, {0x92, 0xEB, 0x47, 0xEE, 0x3F, 0xA9, 0x6E, 0xAB}
};

struct ICoreWebView2Settings : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE get_IsScriptEnabled(BOOL* isScriptEnabled) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsScriptEnabled(BOOL isScriptEnabled) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsWebMessageEnabled(BOOL* isWebMessageEnabled) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsWebMessageEnabled(BOOL isWebMessageEnabled) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_AreDefaultScriptDialogsEnabled(BOOL* enabled) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_AreDefaultScriptDialogsEnabled(BOOL enabled) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsStatusBarEnabled(BOOL* enabled) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsStatusBarEnabled(BOOL enabled) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_AreDevToolsEnabled(BOOL* enabled) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_AreDevToolsEnabled(BOOL enabled) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_AreDefaultContextMenusEnabled(BOOL* enabled) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_AreDefaultContextMenusEnabled(BOOL enabled) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_AreHostObjectsAllowed(BOOL* allowed) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_AreHostObjectsAllowed(BOOL allowed) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsZoomControlEnabled(BOOL* enabled) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsZoomControlEnabled(BOOL enabled) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsBuiltInErrorPageEnabled(BOOL* enabled) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsBuiltInErrorPageEnabled(BOOL enabled) = 0;
};

struct ICoreWebView2 : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE get_Settings(ICoreWebView2Settings** settings) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Source(LPWSTR* uri) = 0;
    virtual HRESULT STDMETHODCALLTYPE Navigate(LPCWSTR uri) = 0;
    virtual HRESULT STDMETHODCALLTYPE NavigateToString(LPCWSTR htmlContent) = 0;
};

struct ICoreWebView2Controller : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE get_IsVisible(BOOL* isVisible) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsVisible(BOOL isVisible) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Bounds(RECT* bounds) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_Bounds(RECT bounds) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ZoomFactor(double* zoomFactor) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_ZoomFactor(double zoomFactor) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_ZoomFactorChanged(IUnknown* handler, EventRegistrationToken* token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_ZoomFactorChanged(EventRegistrationToken token) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetBoundsAndZoomFactor(RECT bounds, double zoomFactor) = 0;
    virtual HRESULT STDMETHODCALLTYPE MoveFocus(int reason) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_MoveFocusRequested(IUnknown* handler, EventRegistrationToken* token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_MoveFocusRequested(EventRegistrationToken token) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_GotFocus(IUnknown* handler, EventRegistrationToken* token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_GotFocus(EventRegistrationToken token) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_LostFocus(IUnknown* handler, EventRegistrationToken* token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_LostFocus(EventRegistrationToken token) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_AcceleratorKeyPressed(IUnknown* handler, EventRegistrationToken* token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_AcceleratorKeyPressed(EventRegistrationToken token) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ParentWindow(HWND* parentWindow) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_ParentWindow(HWND parentWindow) = 0;
    virtual HRESULT STDMETHODCALLTYPE NotifyParentWindowPositionChanged(void) = 0;
    virtual HRESULT STDMETHODCALLTYPE Close(void) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_CoreWebView2(ICoreWebView2** coreWebView2) = 0;
};

struct ICoreWebView2Controller2 : public ICoreWebView2Controller {
    virtual HRESULT STDMETHODCALLTYPE get_DefaultBackgroundColor(COREWEBVIEW2_COLOR* backgroundColor) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_DefaultBackgroundColor(COREWEBVIEW2_COLOR backgroundColor) = 0;
};

struct ICoreWebView2Environment : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE CreateCoreWebView2Controller(
        HWND parentWindow,
        ICoreWebView2CreateCoreWebView2ControllerCompletedHandler* handler) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateWebResourceResponse(
        IUnknown* content, int statusCode, LPCWSTR reasonPhrase, LPCWSTR headers, IUnknown** response) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_BrowserVersionString(LPWSTR* versionInfo) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_NewBrowserVersionAvailable(IUnknown* handler, EventRegistrationToken* token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_NewBrowserVersionAvailable(EventRegistrationToken token) = 0;
};

struct ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Invoke(HRESULT errorCode, ICoreWebView2Environment* createdEnvironment) = 0;
};

struct ICoreWebView2CreateCoreWebView2ControllerCompletedHandler : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Invoke(HRESULT errorCode, ICoreWebView2Controller* createdController) = 0;
};

typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateWebViewEnvironmentWithOptionsInternal)(
    bool checkRunningInstance,
    int runtimeType,
    PCWSTR userDataFolder,
    IUnknown* environmentOptions,
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler* environmentCreatedHandler);

typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateCoreWebView2EnvironmentWithOptions)(
    PCWSTR browserExecutableFolder,
    PCWSTR userDataFolder,
    IUnknown* environmentOptions,
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler* environmentCreatedHandler);

typedef HRESULT (WINAPI *PFN_DwmSetWindowAttribute)(HWND, DWORD, LPCVOID, DWORD);

// ---------------------------------------------------------------------------
// Global UI Window State (owned by UI STA thread)
// ---------------------------------------------------------------------------

struct PhoenixWindowParams {
    std::string url;
    std::string userDataDir;
    PhoenixFallbackBrowserFn fallbackFn;
};

static CCriticalSection cs_phoenixWin32;
static HWND g_hwndPhoenix = NULL;
static bool g_fClosingFromDaemon = false;
static HANDLE g_hUiThread = NULL;

static ICoreWebView2Controller* g_pController = NULL;
static ICoreWebView2* g_pWebView = NULL;
static ICoreWebView2Environment* g_pEnvironment = NULL;
static IUnknown* g_pEnvHandler = NULL;
static IUnknown* g_pCtrlHandler = NULL;
static HMODULE g_hWebViewDll = NULL;
static std::string g_strLaunchUrl;
static PhoenixFallbackBrowserFn g_pFallbackFn = NULL;

static std::wstring Utf8ToWide(const std::string& utf8)
{
    if (utf8.empty()) return std::wstring();
    int len = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, NULL, 0);
    if (len <= 0) {
        len = MultiByteToWideChar(CP_ACP, 0, utf8.c_str(), -1, NULL, 0);
        if (len <= 0) return std::wstring();
        std::vector<wchar_t> buf(static_cast<size_t>(len));
        MultiByteToWideChar(CP_ACP, 0, utf8.c_str(), -1, &buf[0], len);
        return std::wstring(&buf[0]);
    }
    std::vector<wchar_t> buf(static_cast<size_t>(len));
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, &buf[0], len);
    return std::wstring(&buf[0]);
}

static bool FileExistsW(const std::wstring& path)
{
    DWORD attrs = GetFileAttributesW(path.c_str());
    return (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

static std::wstring QueryRegStringW(HKEY root, const wchar_t* subKey, const wchar_t* valueName, REGSAM extraFlags)
{
    HKEY hKey = NULL;
    if (RegOpenKeyExW(root, subKey, 0, KEY_READ | extraFlags, &hKey) != ERROR_SUCCESS) {
        return std::wstring();
    }
    DWORD type = 0;
    DWORD cbData = 0;
    std::wstring result;
    if (RegQueryValueExW(hKey, valueName, NULL, &type, NULL, &cbData) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ) && cbData >= sizeof(wchar_t)) {
        std::vector<wchar_t> buf((cbData / sizeof(wchar_t)) + 2, 0);
        if (RegQueryValueExW(hKey, valueName, NULL, &type, reinterpret_cast<LPBYTE>(&buf[0]), &cbData) == ERROR_SUCCESS) {
            result = std::wstring(&buf[0]);
        }
    }
    RegCloseKey(hKey);
    return result;
}

static std::wstring MakeEmbeddedDllPath(const std::wstring& baseDir)
{
    if (baseDir.empty()) return std::wstring();
    std::wstring p = baseDir;
    wchar_t last = p[p.size() - 1];
    if (last != L'\\' && last != L'/') p += L'\\';
    p += L"EBWebView\\";
#if defined(_M_X64) || defined(__x86_64__)
    p += L"x64";
#elif defined(_M_ARM64) || defined(__aarch64__)
    p += L"arm64";
#else
    p += L"x86";
#endif
    p += L"\\EmbeddedBrowserWebView.dll";
    return p;
}

static std::wstring FindEmbeddedWebViewDll()
{
    // Evergreen WebView2 Runtime GUID (pre-installed on Windows 10/11)
    static const wchar_t* kClientGuids[] = {
        L"{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}", // Evergreen WebView2 Runtime
        L"{56EB18F8-B008-4CBD-B6D2-8C97FE7E9062}", // Microsoft Edge Stable
        NULL
    };
    static const HKEY kRoots[] = { HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER };
    static const REGSAM kViews[] = { KEY_WOW64_32KEY, KEY_WOW64_64KEY };

    // 1. Primary lookup: EdgeUpdate\ClientState\<GUID> -> EBWebView
    for (int g = 0; kClientGuids[g] != NULL; ++g) {
        std::wstring subKey = std::wstring(L"SOFTWARE\\Microsoft\\EdgeUpdate\\ClientState\\") + kClientGuids[g];
        for (int r = 0; r < 2; ++r) {
            for (int v = 0; v < 2; ++v) {
                std::wstring ebDir = QueryRegStringW(kRoots[r], subKey.c_str(), L"EBWebView", kViews[v]);
                if (!ebDir.empty()) {
                    std::wstring dll = MakeEmbeddedDllPath(ebDir);
                    if (FileExistsW(dll)) return dll;
                }
            }
        }
    }

    // 2. Secondary lookup: EdgeUpdate\Clients\<GUID> -> location + pv
    for (int g = 0; kClientGuids[g] != NULL; ++g) {
        std::wstring subKey = std::wstring(L"SOFTWARE\\Microsoft\\EdgeUpdate\\Clients\\") + kClientGuids[g];
        for (int r = 0; r < 2; ++r) {
            for (int v = 0; v < 2; ++v) {
                std::wstring pv = QueryRegStringW(kRoots[r], subKey.c_str(), L"pv", kViews[v]);
                std::wstring loc = QueryRegStringW(kRoots[r], subKey.c_str(), L"location", kViews[v]);
                if (!pv.empty() && !loc.empty()) {
                    std::wstring dll = MakeEmbeddedDllPath(loc + L"\\" + pv);
                    if (FileExistsW(dll)) return dll;
                }
            }
        }
    }

    // 3. Fallback directory scan of default EdgeWebView install root
    const wchar_t* envVars[] = { L"ProgramFiles(x86)", L"ProgramFiles", L"LOCALAPPDATA", NULL };
    for (int e = 0; envVars[e] != NULL; ++e) {
        wchar_t baseBuf[MAX_PATH] = {0};
        DWORD n = GetEnvironmentVariableW(envVars[e], baseBuf, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) continue;
        std::wstring appDir = std::wstring(baseBuf) + L"\\Microsoft\\EdgeWebView\\Application";
        WIN32_FIND_DATAW ffd;
        HANDLE hFind = FindFirstFileW((appDir + L"\\*").c_str(), &ffd);
        if (hFind == INVALID_HANDLE_VALUE) continue;
        std::wstring bestDll;
        do {
            if ((ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && ffd.cFileName[0] >= L'0' && ffd.cFileName[0] <= L'9') {
                std::wstring candidate = MakeEmbeddedDllPath(appDir + L"\\" + ffd.cFileName);
                if (FileExistsW(candidate)) {
                    bestDll = candidate;
                }
            }
        } while (FindNextFileW(hFind, &ffd));
        FindClose(hFind);
        if (!bestDll.empty()) return bestDll;
    }

    return std::wstring();
}

static void ResizeWebViewToClient(HWND hwnd)
{
    if (!g_pController || !hwnd) return;
    RECT rc;
    if (GetClientRect(hwnd, &rc)) {
        g_pController->put_Bounds(rc);
    }
}

static void EnableDarkTitleBar(HWND hwnd)
{
    HMODULE hDwm = LoadLibraryA("dwmapi.dll");
    if (!hDwm) return;
    PFN_DwmSetWindowAttribute fn = reinterpret_cast<PFN_DwmSetWindowAttribute>(
        GetProcAddress(hDwm, "DwmSetWindowAttribute"));
    if (fn) {
        BOOL useDark = TRUE;
        // DWMWA_USE_IMMERSIVE_DARK_MODE = 20 (Windows 10 20H1+ / Windows 11), 19 (earlier 10)
        if (FAILED(fn(hwnd, 20, &useDark, sizeof(useDark)))) {
            fn(hwnd, 19, &useDark, sizeof(useDark));
        }
    }
    FreeLibrary(hDwm);
}

// ---------------------------------------------------------------------------
// COM Completion Handlers (zero external WRL/WIL dependencies)
// ---------------------------------------------------------------------------

class ControllerCompletedHandler : public ICoreWebView2CreateCoreWebView2ControllerCompletedHandler {
public:
    explicit ControllerCompletedHandler(HWND hwnd) : m_ref(1), m_hwnd(hwnd) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, kIID_CtrlCompleted)) {
            *ppv = static_cast<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = NULL;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() {
        return static_cast<ULONG>(InterlockedIncrement(&m_ref));
    }

    ULONG STDMETHODCALLTYPE Release() {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE Invoke(HRESULT errorCode, ICoreWebView2Controller* createdController) {
        printf("PhoenixWin32: ControllerCompleted hr=0x%08lx ctrl=%p\n",
               static_cast<unsigned long>(errorCode), static_cast<void*>(createdController));
        if (FAILED(errorCode) || !createdController) {
            PostMessageW(m_hwnd, WM_PHOENIX_FALLBACK, 0, 0);
            return S_OK;
        }

        g_pController = createdController;
        g_pController->AddRef();

        // Set dark #0b0d0e default background via ICoreWebView2Controller2 (zero white flash)
        ICoreWebView2Controller2* ctrl2 = NULL;
        if (SUCCEEDED(g_pController->QueryInterface(kIID_Controller2, reinterpret_cast<void**>(&ctrl2))) && ctrl2) {
            COREWEBVIEW2_COLOR darkBg;
            darkBg.A = 255;
            darkBg.R = 11;
            darkBg.G = 13;
            darkBg.B = 14;
            ctrl2->put_DefaultBackgroundColor(darkBg);
            ctrl2->Release();
        }

        if (SUCCEEDED(g_pController->get_CoreWebView2(&g_pWebView)) && g_pWebView) {
            ICoreWebView2Settings* settings = NULL;
            if (SUCCEEDED(g_pWebView->get_Settings(&settings)) && settings) {
                settings->put_IsScriptEnabled(TRUE);
                settings->put_AreDefaultScriptDialogsEnabled(TRUE);
                settings->put_IsStatusBarEnabled(FALSE);
                settings->put_AreDefaultContextMenusEnabled(TRUE);
                settings->put_IsZoomControlEnabled(TRUE);
                settings->Release();
            }

            ResizeWebViewToClient(m_hwnd);
            g_pController->put_IsVisible(TRUE);

            std::wstring urlW = Utf8ToWide(g_strLaunchUrl);
            HRESULT navHr = g_pWebView->Navigate(urlW.c_str());
            printf("PhoenixWin32: Navigate hr=0x%08lx\n", static_cast<unsigned long>(navHr));
        } else {
            printf("PhoenixWin32: get_CoreWebView2 failed\n");
            PostMessageW(m_hwnd, WM_PHOENIX_FALLBACK, 0, 0);
        }

        return S_OK;
    }

private:
    LONG m_ref;
    HWND m_hwnd;
};

class EnvironmentCompletedHandler : public ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler {
public:
    explicit EnvironmentCompletedHandler(HWND hwnd) : m_ref(1), m_hwnd(hwnd) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, kIID_EnvCompleted)) {
            *ppv = static_cast<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = NULL;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() {
        return static_cast<ULONG>(InterlockedIncrement(&m_ref));
    }

    ULONG STDMETHODCALLTYPE Release() {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE Invoke(HRESULT errorCode, ICoreWebView2Environment* createdEnvironment) {
        printf("PhoenixWin32: EnvironmentCompleted hr=0x%08lx env=%p\n",
               static_cast<unsigned long>(errorCode), static_cast<void*>(createdEnvironment));
        if (FAILED(errorCode) || !createdEnvironment) {
            PostMessageW(m_hwnd, WM_PHOENIX_FALLBACK, 0, 0);
            return S_OK;
        }

        g_pEnvironment = createdEnvironment;
        g_pEnvironment->AddRef();

        ControllerCompletedHandler* ctrlHandler = new ControllerCompletedHandler(m_hwnd);
        if (g_pCtrlHandler) g_pCtrlHandler->Release();
        g_pCtrlHandler = ctrlHandler; // Keep alive until window cleanup

        HRESULT hr = createdEnvironment->CreateCoreWebView2Controller(m_hwnd, ctrlHandler);
        printf("PhoenixWin32: CreateCoreWebView2Controller hr=0x%08lx\n", static_cast<unsigned long>(hr));
        if (FAILED(hr)) {
            PostMessageW(m_hwnd, WM_PHOENIX_FALLBACK, 0, 0);
        }
        return S_OK;
    }

private:
    LONG m_ref;
    HWND m_hwnd;
};

static bool InitWebView2(HWND hwnd, const std::wstring& userDataDirW)
{
    CreateDirectoryW(userDataDirW.c_str(), NULL);

    EnvironmentCompletedHandler* envHandler = new EnvironmentCompletedHandler(hwnd);
    if (g_pEnvHandler) g_pEnvHandler->Release();
    g_pEnvHandler = envHandler; // Keep alive until window cleanup (never premature Release)

    HRESULT hr = E_FAIL;

    // 1. Try optional WebView2Loader.dll beside executable if present
    HMODULE hLoader = LoadLibraryW(L"WebView2Loader.dll");
    if (hLoader) {
        PFN_CreateCoreWebView2EnvironmentWithOptions fn =
            reinterpret_cast<PFN_CreateCoreWebView2EnvironmentWithOptions>(
                GetProcAddress(hLoader, "CreateCoreWebView2EnvironmentWithOptions"));
        if (fn) {
            hr = fn(NULL, userDataDirW.c_str(), NULL, envHandler);
            printf("PhoenixWin32: WebView2Loader hr=0x%08lx\n", static_cast<unsigned long>(hr));
            if (SUCCEEDED(hr)) {
                g_hWebViewDll = hLoader;
                return true;
            }
        }
        FreeLibrary(hLoader);
    }

    // 2. Built-in zero-DLL loader: load EmbeddedBrowserWebView.dll from Windows' WebView2 Runtime
    std::wstring dllPath = FindEmbeddedWebViewDll();
    if (!dllPath.empty()) {
        printf("PhoenixWin32: Found EmbeddedBrowserWebView.dll\n");
        HMODULE hEmbedded = LoadLibraryW(dllPath.c_str());
        if (hEmbedded) {
            PFN_CreateWebViewEnvironmentWithOptionsInternal fn =
                reinterpret_cast<PFN_CreateWebViewEnvironmentWithOptionsInternal>(
                    GetProcAddress(hEmbedded, "CreateWebViewEnvironmentWithOptionsInternal"));
            if (fn) {
                // runtimeType = 0 (installed Evergreen WebView2 Runtime)
                hr = fn(true, 0, userDataDirW.c_str(), NULL, envHandler);
                printf("PhoenixWin32: CreateWebViewEnvironmentWithOptionsInternal hr=0x%08lx\n",
                       static_cast<unsigned long>(hr));
                if (SUCCEEDED(hr)) {
                    g_hWebViewDll = hEmbedded;
                    return true;
                }
            } else {
                printf("PhoenixWin32: Export CreateWebViewEnvironmentWithOptionsInternal missing\n");
            }
            // Do NOT FreeLibrary(hEmbedded) — WebView2 runtime DLL must remain mapped until process exit
            g_hWebViewDll = hEmbedded;
        } else {
            printf("PhoenixWin32: LoadLibraryW failed err=%lu\n", static_cast<unsigned long>(GetLastError()));
        }
    } else {
        printf("PhoenixWin32: EmbeddedBrowserWebView.dll not found in registry or default paths\n");
    }

    return false;
}

static void CleanupWebViewObjects()
{
    if (g_pWebView) {
        g_pWebView->Release();
        g_pWebView = NULL;
    }
    if (g_pController) {
        g_pController->Close();
        g_pController->Release();
        g_pController = NULL;
    }
    if (g_pEnvironment) {
        g_pEnvironment->Release();
        g_pEnvironment = NULL;
    }
    if (g_pCtrlHandler) {
        g_pCtrlHandler->Release();
        g_pCtrlHandler = NULL;
    }
    if (g_pEnvHandler) {
        g_pEnvHandler->Release();
        g_pEnvHandler = NULL;
    }
}

static LRESULT CALLBACK PhoenixWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
        case WM_SIZE:
            ResizeWebViewToClient(hwnd);
            return 0;

        case WM_MOVE:
        case WM_MOVING:
            if (g_pController) {
                g_pController->NotifyParentWindowPositionChanged();
            }
            return DefWindowProcW(hwnd, msg, wParam, lParam);

        case WM_GETMINMAXINFO: {
            MINMAXINFO* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            if (mmi) {
                mmi->ptMinTrackSize.x = 860;
                mmi->ptMinTrackSize.y = 580;
            }
            return 0;
        }

        case WM_PHOENIX_SHUTDOWN:
            g_fClosingFromDaemon = true;
            CleanupWebViewObjects();
            DestroyWindow(hwnd);
            return 0;

        case WM_PHOENIX_FALLBACK:
            // WebView2 failed to initialize — close native window and fall back to system browser
            g_fClosingFromDaemon = true;
            CleanupWebViewObjects();
            DestroyWindow(hwnd);
            if (g_pFallbackFn && !g_strLaunchUrl.empty()) {
                g_pFallbackFn(g_strLaunchUrl);
            }
            return 0;

        case WM_CLOSE:
            CleanupWebViewObjects();
            DestroyWindow(hwnd);
            if (!g_fClosingFromDaemon) {
                StartShutdown();
            }
            return 0;

        case WM_DESTROY: {
            LOCK(cs_phoenixWin32);
            g_hwndPhoenix = NULL;
            PostQuitMessage(0);
            return 0;
        }

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

static DWORD WINAPI PhoenixWin32ThreadProc(LPVOID lpParam)
{
    PhoenixWindowParams* params = static_cast<PhoenixWindowParams*>(lpParam);
    g_strLaunchUrl = params->url;
    std::wstring userDataDirW = Utf8ToWide(params->userDataDir);
    g_pFallbackFn = params->fallbackFn;
    delete params;

    // Enable crisp HiDPI scaling on Windows 10/11 displays
    SetProcessDPIAware();

    HRESULT hrCo = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    HINSTANCE hInst = GetModuleHandleW(NULL);

    HICON hIconBig = static_cast<HICON>(LoadImageW(
        hInst, MAKEINTRESOURCEW(kPhoenixIconResId), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    HICON hIconSmall = static_cast<HICON>(LoadImageW(
        hInst, MAKEINTRESOURCEW(kPhoenixIconResId), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));

    HBRUSH hDarkBrush = CreateSolidBrush(RGB(11, 13, 14));

    WNDCLASSEXW wc;
    std::memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = PhoenixWndProc;
    wc.hInstance = hInst;
    wc.hIcon = hIconBig;
    wc.hIconSm = hIconSmall;
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    wc.hbrBackground = hDarkBrush;
    wc.lpszClassName = L"XCCXPhoenixDesktopWindow";
    RegisterClassExW(&wc);

    // Center a 1280x840 desktop window on the primary work area
    RECT workArea;
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0)) {
        workArea.left = 0;
        workArea.top = 0;
        workArea.right = 1440;
        workArea.bottom = 900;
    }
    int winW = 1280;
    int winH = 840;
    int maxW = (workArea.right - workArea.left) - 40;
    int maxH = (workArea.bottom - workArea.top) - 40;
    if (winW > maxW && maxW >= 860) winW = maxW;
    if (winH > maxH && maxH >= 580) winH = maxH;
    int posX = workArea.left + ((workArea.right - workArea.left) - winW) / 2;
    int posY = workArea.top + ((workArea.bottom - workArea.top) - winH) / 2;

    HWND hwnd = CreateWindowExW(
        0,
        L"XCCXPhoenixDesktopWindow",
        L"XCCX \u2014 BlockChainCoinX Local Wallet",
        WS_OVERLAPPEDWINDOW,
        posX, posY, winW, winH,
        NULL, NULL, hInst, NULL);

    if (!hwnd) {
        if (g_pFallbackFn) g_pFallbackFn(g_strLaunchUrl);
        if (hDarkBrush) DeleteObject(hDarkBrush);
        if (SUCCEEDED(hrCo)) CoUninitialize();
        return 0;
    }

    g_fClosingFromDaemon = false;
    {
        LOCK(cs_phoenixWin32);
        g_hwndPhoenix = hwnd;
    }

    EnableDarkTitleBar(hwnd);
    if (hIconBig) SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(hIconBig));
    if (hIconSmall) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(hIconSmall));

    ShowWindow(hwnd, SW_SHOWNORMAL);
    UpdateWindow(hwnd);

    if (!InitWebView2(hwnd, userDataDirW)) {
        // WebView2 Runtime not installed on this PC — gracefully fall back to default browser
        g_fClosingFromDaemon = true;
        DestroyWindow(hwnd);
        if (g_pFallbackFn) g_pFallbackFn(g_strLaunchUrl);
    } else {
        MSG msg;
        while (GetMessageW(&msg, NULL, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    CleanupWebViewObjects();
    {
        LOCK(cs_phoenixWin32);
        g_hwndPhoenix = NULL;
    }
    if (hDarkBrush) DeleteObject(hDarkBrush);
    if (SUCCEEDED(hrCo)) CoUninitialize();
    return 0;
}

} // namespace

bool StartPhoenixWin32Window(
    const std::string& url,
    const std::string& userDataDir,
    PhoenixFallbackBrowserFn fallbackFn)
{
    PhoenixWindowParams* params = new PhoenixWindowParams();
    params->url = url;
    params->userDataDir = userDataDir;
    params->fallbackFn = fallbackFn;

    g_hUiThread = CreateThread(NULL, 0, PhoenixWin32ThreadProc, params, 0, NULL);
    if (!g_hUiThread) {
        delete params;
        return false;
    }
    return true;
}

void StopPhoenixWin32Window()
{
    HWND hwnd = NULL;
    {
        LOCK(cs_phoenixWin32);
        hwnd = g_hwndPhoenix;
    }
    if (hwnd && IsWindow(hwnd)) {
        PostMessageW(hwnd, WM_PHOENIX_SHUTDOWN, 0, 0);
    }
    if (g_hUiThread) {
        WaitForSingleObject(g_hUiThread, 3000);
        CloseHandle(g_hUiThread);
        g_hUiThread = NULL;
    }
}

#endif // WIN32
