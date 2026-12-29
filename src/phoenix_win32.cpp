// Copyright (c) 2026 BlockChainCoinX Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
//
// Self-contained native Win32 desktop window + built-in Windows WebView2 host.
// - Explicit C-style COM lpVtbl ABI (100% MSVC-compatible under MinGW-w64 GCC -O3).
// - Deferred message-pump initialization (Init -> Env -> Controller -> Navigate).
// - Zero external DLLs required (uses WebView2Loader.dll if present beside .exe,
//   otherwise loads EmbeddedBrowserWebView.dll directly from Windows' Evergreen runtime).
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

// Custom window messages (all WebView2 stages run cleanly on the active GetMessageW pump)
static const UINT WM_PHOENIX_SHUTDOWN    = WM_APP + 101;
static const UINT WM_PHOENIX_FALLBACK    = WM_APP + 102;
static const UINT WM_PHOENIX_INIT_WV2    = WM_APP + 103;
static const UINT WM_PHOENIX_CREATE_CTRL = WM_APP + 104;
static const UINT WM_PHOENIX_SETUP_VIEW  = WM_APP + 105;

// ---------------------------------------------------------------------------
// Explicit C-style Microsoft WebView2 COM ABI (exact MIDL lpVtbl layout)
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

static const IID kIID_IUnknown = {
    0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}
};
static const IID kIID_EnvCompleted = {
    0x4E8A3389, 0xC9D8, 0x4BD2, {0xB6, 0xB5, 0x12, 0x4F, 0xEE, 0x6C, 0xC1, 0x4D}
};
static const IID kIID_CtrlCompleted = {
    0x6C4819F3, 0xC9B7, 0x4260, {0x81, 0x27, 0xC9, 0xF5, 0xBD, 0xE7, 0xF6, 0x8C}
};
static const IID kIID_Controller2 = {
    0xC979903E, 0xD4CA, 0x4228, {0x92, 0xEB, 0x47, 0xEE, 0x3F, 0xA9, 0x6E, 0xAB}
};

struct WV2Settings;
struct WV2View;
struct WV2Ctrl;
struct WV2Ctrl2;
struct WV2Env;
struct WV2EnvHandler;
struct WV2CtrlHandler;

struct WV2SettingsVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(WV2Settings* This, const IID* riid, void** ppv);
    ULONG   (STDMETHODCALLTYPE *AddRef)(WV2Settings* This);
    ULONG   (STDMETHODCALLTYPE *Release)(WV2Settings* This);
    HRESULT (STDMETHODCALLTYPE *get_IsScriptEnabled)(WV2Settings* This, BOOL* val);
    HRESULT (STDMETHODCALLTYPE *put_IsScriptEnabled)(WV2Settings* This, BOOL val);
    HRESULT (STDMETHODCALLTYPE *get_IsWebMessageEnabled)(WV2Settings* This, BOOL* val);
    HRESULT (STDMETHODCALLTYPE *put_IsWebMessageEnabled)(WV2Settings* This, BOOL val);
    HRESULT (STDMETHODCALLTYPE *get_AreDefaultScriptDialogsEnabled)(WV2Settings* This, BOOL* val);
    HRESULT (STDMETHODCALLTYPE *put_AreDefaultScriptDialogsEnabled)(WV2Settings* This, BOOL val);
    HRESULT (STDMETHODCALLTYPE *get_IsStatusBarEnabled)(WV2Settings* This, BOOL* val);
    HRESULT (STDMETHODCALLTYPE *put_IsStatusBarEnabled)(WV2Settings* This, BOOL val);
    HRESULT (STDMETHODCALLTYPE *get_AreDevToolsEnabled)(WV2Settings* This, BOOL* val);
    HRESULT (STDMETHODCALLTYPE *put_AreDevToolsEnabled)(WV2Settings* This, BOOL val);
    HRESULT (STDMETHODCALLTYPE *get_AreDefaultContextMenusEnabled)(WV2Settings* This, BOOL* val);
    HRESULT (STDMETHODCALLTYPE *put_AreDefaultContextMenusEnabled)(WV2Settings* This, BOOL val);
    HRESULT (STDMETHODCALLTYPE *get_AreHostObjectsAllowed)(WV2Settings* This, BOOL* val);
    HRESULT (STDMETHODCALLTYPE *put_AreHostObjectsAllowed)(WV2Settings* This, BOOL val);
    HRESULT (STDMETHODCALLTYPE *get_IsZoomControlEnabled)(WV2Settings* This, BOOL* val);
    HRESULT (STDMETHODCALLTYPE *put_IsZoomControlEnabled)(WV2Settings* This, BOOL val);
    HRESULT (STDMETHODCALLTYPE *get_IsBuiltInErrorPageEnabled)(WV2Settings* This, BOOL* val);
    HRESULT (STDMETHODCALLTYPE *put_IsBuiltInErrorPageEnabled)(WV2Settings* This, BOOL val);
};
struct WV2Settings {
    const WV2SettingsVtbl* lpVtbl;
};

struct WV2ViewVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(WV2View* This, const IID* riid, void** ppv);
    ULONG   (STDMETHODCALLTYPE *AddRef)(WV2View* This);
    ULONG   (STDMETHODCALLTYPE *Release)(WV2View* This);
    HRESULT (STDMETHODCALLTYPE *get_Settings)(WV2View* This, WV2Settings** settings);
    HRESULT (STDMETHODCALLTYPE *get_Source)(WV2View* This, LPWSTR* uri);
    HRESULT (STDMETHODCALLTYPE *Navigate)(WV2View* This, LPCWSTR uri);
    HRESULT (STDMETHODCALLTYPE *NavigateToString)(WV2View* This, LPCWSTR htmlContent);
};
struct WV2View {
    const WV2ViewVtbl* lpVtbl;
};

struct WV2CtrlVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(WV2Ctrl* This, const IID* riid, void** ppv);
    ULONG   (STDMETHODCALLTYPE *AddRef)(WV2Ctrl* This);
    ULONG   (STDMETHODCALLTYPE *Release)(WV2Ctrl* This);
    HRESULT (STDMETHODCALLTYPE *get_IsVisible)(WV2Ctrl* This, BOOL* isVisible);
    HRESULT (STDMETHODCALLTYPE *put_IsVisible)(WV2Ctrl* This, BOOL isVisible);
    HRESULT (STDMETHODCALLTYPE *get_Bounds)(WV2Ctrl* This, RECT* bounds);
    HRESULT (STDMETHODCALLTYPE *put_Bounds)(WV2Ctrl* This, RECT bounds);
    HRESULT (STDMETHODCALLTYPE *get_ZoomFactor)(WV2Ctrl* This, double* zoomFactor);
    HRESULT (STDMETHODCALLTYPE *put_ZoomFactor)(WV2Ctrl* This, double zoomFactor);
    HRESULT (STDMETHODCALLTYPE *add_ZoomFactorChanged)(WV2Ctrl* This, void* handler, EventRegistrationToken* token);
    HRESULT (STDMETHODCALLTYPE *remove_ZoomFactorChanged)(WV2Ctrl* This, EventRegistrationToken token);
    HRESULT (STDMETHODCALLTYPE *SetBoundsAndZoomFactor)(WV2Ctrl* This, RECT bounds, double zoomFactor);
    HRESULT (STDMETHODCALLTYPE *MoveFocus)(WV2Ctrl* This, int reason);
    HRESULT (STDMETHODCALLTYPE *add_MoveFocusRequested)(WV2Ctrl* This, void* handler, EventRegistrationToken* token);
    HRESULT (STDMETHODCALLTYPE *remove_MoveFocusRequested)(WV2Ctrl* This, EventRegistrationToken token);
    HRESULT (STDMETHODCALLTYPE *add_GotFocus)(WV2Ctrl* This, void* handler, EventRegistrationToken* token);
    HRESULT (STDMETHODCALLTYPE *remove_GotFocus)(WV2Ctrl* This, EventRegistrationToken token);
    HRESULT (STDMETHODCALLTYPE *add_LostFocus)(WV2Ctrl* This, void* handler, EventRegistrationToken* token);
    HRESULT (STDMETHODCALLTYPE *remove_LostFocus)(WV2Ctrl* This, EventRegistrationToken token);
    HRESULT (STDMETHODCALLTYPE *add_AcceleratorKeyPressed)(WV2Ctrl* This, void* handler, EventRegistrationToken* token);
    HRESULT (STDMETHODCALLTYPE *remove_AcceleratorKeyPressed)(WV2Ctrl* This, EventRegistrationToken token);
    HRESULT (STDMETHODCALLTYPE *get_ParentWindow)(WV2Ctrl* This, HWND* parentWindow);
    HRESULT (STDMETHODCALLTYPE *put_ParentWindow)(WV2Ctrl* This, HWND parentWindow);
    HRESULT (STDMETHODCALLTYPE *NotifyParentWindowPositionChanged)(WV2Ctrl* This);
    HRESULT (STDMETHODCALLTYPE *Close)(WV2Ctrl* This);
    HRESULT (STDMETHODCALLTYPE *get_CoreWebView2)(WV2Ctrl* This, WV2View** coreWebView2);
};
struct WV2Ctrl {
    const WV2CtrlVtbl* lpVtbl;
};

struct WV2Ctrl2Vtbl {
    WV2CtrlVtbl base;
    HRESULT (STDMETHODCALLTYPE *get_DefaultBackgroundColor)(WV2Ctrl2* This, COREWEBVIEW2_COLOR* color);
    HRESULT (STDMETHODCALLTYPE *put_DefaultBackgroundColor)(WV2Ctrl2* This, COREWEBVIEW2_COLOR color);
};
struct WV2Ctrl2 {
    const WV2Ctrl2Vtbl* lpVtbl;
};

struct WV2EnvVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(WV2Env* This, const IID* riid, void** ppv);
    ULONG   (STDMETHODCALLTYPE *AddRef)(WV2Env* This);
    ULONG   (STDMETHODCALLTYPE *Release)(WV2Env* This);
    HRESULT (STDMETHODCALLTYPE *CreateCoreWebView2Controller)(WV2Env* This, HWND parentWindow, WV2CtrlHandler* handler);
    HRESULT (STDMETHODCALLTYPE *CreateWebResourceResponse)(WV2Env* This, void* content, int statusCode, LPCWSTR reasonPhrase, LPCWSTR headers, void** response);
    HRESULT (STDMETHODCALLTYPE *get_BrowserVersionString)(WV2Env* This, LPWSTR* versionInfo);
    HRESULT (STDMETHODCALLTYPE *add_NewBrowserVersionAvailable)(WV2Env* This, void* handler, EventRegistrationToken* token);
    HRESULT (STDMETHODCALLTYPE *remove_NewBrowserVersionAvailable)(WV2Env* This, EventRegistrationToken token);
};
struct WV2Env {
    const WV2EnvVtbl* lpVtbl;
};

struct WV2EnvHandlerVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(WV2EnvHandler* This, const IID* riid, void** ppv);
    ULONG   (STDMETHODCALLTYPE *AddRef)(WV2EnvHandler* This);
    ULONG   (STDMETHODCALLTYPE *Release)(WV2EnvHandler* This);
    HRESULT (STDMETHODCALLTYPE *Invoke)(WV2EnvHandler* This, HRESULT errorCode, WV2Env* createdEnvironment);
};
struct WV2EnvHandler {
    const WV2EnvHandlerVtbl* lpVtbl;
    LONG refCount;
    HWND hwnd;
};

struct WV2CtrlHandlerVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(WV2CtrlHandler* This, const IID* riid, void** ppv);
    ULONG   (STDMETHODCALLTYPE *AddRef)(WV2CtrlHandler* This);
    ULONG   (STDMETHODCALLTYPE *Release)(WV2CtrlHandler* This);
    HRESULT (STDMETHODCALLTYPE *Invoke)(WV2CtrlHandler* This, HRESULT errorCode, WV2Ctrl* createdController);
};
struct WV2CtrlHandler {
    const WV2CtrlHandlerVtbl* lpVtbl;
    LONG refCount;
    HWND hwnd;
};

typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateWebViewEnvironmentWithOptionsInternal)(
    bool checkRunningInstance,
    int runtimeType,
    PCWSTR userDataFolder,
    void* environmentOptions,
    WV2EnvHandler* environmentCreatedHandler);

typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateCoreWebView2EnvironmentWithOptions)(
    PCWSTR browserExecutableFolder,
    PCWSTR userDataFolder,
    void* environmentOptions,
    WV2EnvHandler* environmentCreatedHandler);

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

static WV2Ctrl* g_pController = NULL;
static WV2View* g_pWebView = NULL;
static WV2Env* g_pEnvironment = NULL;
static WV2EnvHandler* g_pEnvHandler = NULL;
static WV2CtrlHandler* g_pCtrlHandler = NULL;
static HMODULE g_hWebViewDll = NULL;
static std::string g_strLaunchUrl;
static std::wstring g_wstrUserDataDir;
static PhoenixFallbackBrowserFn g_pFallbackFn = NULL;
static LPTOP_LEVEL_EXCEPTION_FILTER g_prevFilter = NULL;

static LONG WINAPI PhoenixCrashLogger(EXCEPTION_POINTERS* ep)
{
    if (ep && ep->ExceptionRecord) {
        EXCEPTION_RECORD* er = ep->ExceptionRecord;
        CONTEXT* ctx = ep->ContextRecord;
        char modName[MAX_PATH] = "unknown";
        if (HMODULE hKernel = GetModuleHandleA("kernel32.dll")) {
            typedef BOOL (WINAPI *PFN_GetModuleHandleExA)(DWORD, LPCSTR, HMODULE*);
            PFN_GetModuleHandleExA fnMod = reinterpret_cast<PFN_GetModuleHandleExA>(
                GetProcAddress(hKernel, "GetModuleHandleExA"));
            HMODULE hMod = NULL;
            // GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS (0x4) | UNCHANGED_REFCOUNT (0x2)
            if (fnMod && fnMod(0x00000006, reinterpret_cast<LPCSTR>(er->ExceptionAddress), &hMod) && hMod) {
                GetModuleFileNameA(hMod, modName, MAX_PATH);
            }
        }
        unsigned long op = (er->NumberParameters >= 1) ? static_cast<unsigned long>(er->ExceptionInformation[0]) : 99UL;
        void* target = (er->NumberParameters >= 2) ? reinterpret_cast<void*>(static_cast<uintptr_t>(er->ExceptionInformation[1])) : NULL;
        printf("PhoenixWin32: CRASH code=0x%08lx rip=%p exeBase=%p op=%lu target=%p mod=%s\n",
               static_cast<unsigned long>(er->ExceptionCode),
               er->ExceptionAddress,
               static_cast<void*>(GetModuleHandleW(NULL)),
               op,
               target,
               modName);
#if defined(_M_X64) || defined(__x86_64__)
        if (ctx) {
            printf("PhoenixWin32: REGS rax=%p rcx=%p rdx=%p r8=%p r9=%p rsp=%p\n",
                   reinterpret_cast<void*>(static_cast<uintptr_t>(ctx->Rax)),
                   reinterpret_cast<void*>(static_cast<uintptr_t>(ctx->Rcx)),
                   reinterpret_cast<void*>(static_cast<uintptr_t>(ctx->Rdx)),
                   reinterpret_cast<void*>(static_cast<uintptr_t>(ctx->R8)),
                   reinterpret_cast<void*>(static_cast<uintptr_t>(ctx->R9)),
                   reinterpret_cast<void*>(static_cast<uintptr_t>(ctx->Rsp)));
        }
#endif
    }
    if (g_prevFilter) {
        return g_prevFilter(ep);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static bool EqualIidPtr(const IID* a, const IID* b)
{
    return (a != NULL && b != NULL && std::memcmp(a, b, sizeof(IID)) == 0);
}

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

static std::wstring GetExeDirectoryW()
{
    wchar_t buf[MAX_PATH] = {0};
    DWORD n = GetModuleFileNameW(NULL, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return std::wstring();
    std::wstring path(buf, n);
    size_t pos = path.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? std::wstring() : path.substr(0, pos);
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
        g_pController->lpVtbl->put_Bounds(g_pController, rc);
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
        if (FAILED(fn(hwnd, 20, &useDark, sizeof(useDark)))) {
            fn(hwnd, 19, &useDark, sizeof(useDark));
        }
    }
    FreeLibrary(hDwm);
}

// ---------------------------------------------------------------------------
// Explicit C-style COM Completion Handlers (zero C++ vtable ambiguity)
// ---------------------------------------------------------------------------

static HRESULT STDMETHODCALLTYPE CtrlHandler_QI(WV2CtrlHandler* This, const IID* riid, void** ppv)
{
    if (!ppv) return E_POINTER;
    if (EqualIidPtr(riid, &kIID_IUnknown) || EqualIidPtr(riid, &kIID_CtrlCompleted)) {
        *ppv = This;
        InterlockedIncrement(&This->refCount);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE CtrlHandler_AddRef(WV2CtrlHandler* This)
{
    return static_cast<ULONG>(InterlockedIncrement(&This->refCount));
}

static ULONG STDMETHODCALLTYPE CtrlHandler_Release(WV2CtrlHandler* This)
{
    ULONG r = static_cast<ULONG>(InterlockedDecrement(&This->refCount));
    if (r == 0) delete This;
    return r;
}

static HRESULT STDMETHODCALLTYPE CtrlHandler_Invoke(WV2CtrlHandler* This, HRESULT errorCode, WV2Ctrl* createdController)
{
    printf("PhoenixWin32: Step 4 CtrlCompleted hr=0x%08lx ctrl=%p\n",
           static_cast<unsigned long>(errorCode), static_cast<void*>(createdController));
    if (FAILED(errorCode) || !createdController) {
        PostMessageW(This->hwnd, WM_PHOENIX_FALLBACK, 0, 0);
        return S_OK;
    }
    g_pController = createdController;
    g_pController->lpVtbl->AddRef(g_pController);
    PostMessageW(This->hwnd, WM_PHOENIX_SETUP_VIEW, 0, 0);
    return S_OK;
}

static const WV2CtrlHandlerVtbl kCtrlHandlerVtbl = {
    &CtrlHandler_QI,
    &CtrlHandler_AddRef,
    &CtrlHandler_Release,
    &CtrlHandler_Invoke
};

static WV2CtrlHandler* CreateCtrlHandler(HWND hwnd)
{
    WV2CtrlHandler* obj = new WV2CtrlHandler();
    obj->lpVtbl = &kCtrlHandlerVtbl;
    obj->refCount = 1;
    obj->hwnd = hwnd;
    return obj;
}

static HRESULT STDMETHODCALLTYPE EnvHandler_QI(WV2EnvHandler* This, const IID* riid, void** ppv)
{
    if (!ppv) return E_POINTER;
    if (EqualIidPtr(riid, &kIID_IUnknown) || EqualIidPtr(riid, &kIID_EnvCompleted)) {
        *ppv = This;
        InterlockedIncrement(&This->refCount);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE EnvHandler_AddRef(WV2EnvHandler* This)
{
    return static_cast<ULONG>(InterlockedIncrement(&This->refCount));
}

static ULONG STDMETHODCALLTYPE EnvHandler_Release(WV2EnvHandler* This)
{
    ULONG r = static_cast<ULONG>(InterlockedDecrement(&This->refCount));
    if (r == 0) delete This;
    return r;
}

static HRESULT STDMETHODCALLTYPE EnvHandler_Invoke(WV2EnvHandler* This, HRESULT errorCode, WV2Env* createdEnvironment)
{
    printf("PhoenixWin32: Step 2 EnvCompleted hr=0x%08lx env=%p vtbl=%p\n",
           static_cast<unsigned long>(errorCode),
           static_cast<void*>(createdEnvironment),
           createdEnvironment ? static_cast<const void*>(createdEnvironment->lpVtbl) : NULL);
    if (FAILED(errorCode) || !createdEnvironment) {
        PostMessageW(This->hwnd, WM_PHOENIX_FALLBACK, 0, 0);
        return S_OK;
    }
    g_pEnvironment = createdEnvironment;
    printf("PhoenixWin32: Step 2a calling env->AddRef fn=%p\n",
           reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(g_pEnvironment->lpVtbl->AddRef)));
    g_pEnvironment->lpVtbl->AddRef(g_pEnvironment);
    printf("PhoenixWin32: Step 2b env->AddRef OK, posting CREATE_CTRL\n");
    PostMessageW(This->hwnd, WM_PHOENIX_CREATE_CTRL, 0, 0);
    return S_OK;
}

static const WV2EnvHandlerVtbl kEnvHandlerVtbl = {
    &EnvHandler_QI,
    &EnvHandler_AddRef,
    &EnvHandler_Release,
    &EnvHandler_Invoke
};

static WV2EnvHandler* CreateEnvHandler(HWND hwnd)
{
    WV2EnvHandler* obj = new WV2EnvHandler();
    obj->lpVtbl = &kEnvHandlerVtbl;
    obj->refCount = 1;
    obj->hwnd = hwnd;
    return obj;
}

// ---------------------------------------------------------------------------
// Staged WebView2 lifecycle (each stage runs cleanly on active message pump)
// ---------------------------------------------------------------------------

static bool InitWebView2(HWND hwnd, const std::wstring& userDataDirW)
{
    CreateDirectoryW(userDataDirW.c_str(), NULL);

    WV2EnvHandler* envHandler = CreateEnvHandler(hwnd);
    if (g_pEnvHandler) g_pEnvHandler->lpVtbl->Release(g_pEnvHandler);
    g_pEnvHandler = envHandler;

    HRESULT hr = E_FAIL;

    // 1. Try optional WebView2Loader.dll beside executable if present
    std::wstring exeDir = GetExeDirectoryW();
    std::wstring loaderPath = exeDir.empty() ? L"WebView2Loader.dll" : (exeDir + L"\\WebView2Loader.dll");
    if (FileExistsW(loaderPath)) {
        HMODULE hLoader = LoadLibraryW(loaderPath.c_str());
        if (hLoader) {
            PFN_CreateCoreWebView2EnvironmentWithOptions fn =
                reinterpret_cast<PFN_CreateCoreWebView2EnvironmentWithOptions>(
                    GetProcAddress(hLoader, "CreateCoreWebView2EnvironmentWithOptions"));
            if (fn) {
                printf("PhoenixWin32: Step 1 calling WebView2Loader\n");
                hr = fn(NULL, userDataDirW.c_str(), NULL, envHandler);
                printf("PhoenixWin32: Step 1 WebView2Loader returned hr=0x%08lx\n", static_cast<unsigned long>(hr));
                if (SUCCEEDED(hr)) {
                    g_hWebViewDll = hLoader;
                    return true;
                }
            }
            // Do not unload if it partially initialized
            g_hWebViewDll = hLoader;
        }
    }

    // 2. Built-in zero-DLL loader: load EmbeddedBrowserWebView.dll from Windows' WebView2 Runtime
    std::wstring dllPath = FindEmbeddedWebViewDll();
    if (!dllPath.empty()) {
        printf("PhoenixWin32: Step 1 found EmbeddedBrowserWebView.dll\n");
        HMODULE hEmbedded = LoadLibraryW(dllPath.c_str());
        if (hEmbedded) {
            PFN_CreateWebViewEnvironmentWithOptionsInternal fn =
                reinterpret_cast<PFN_CreateWebViewEnvironmentWithOptionsInternal>(
                    GetProcAddress(hEmbedded, "CreateWebViewEnvironmentWithOptionsInternal"));
            if (fn) {
                printf("PhoenixWin32: Step 1 calling CreateWebViewEnvironmentWithOptionsInternal\n");
                hr = fn(true, 0, userDataDirW.c_str(), NULL, envHandler);
                printf("PhoenixWin32: Step 1 CreateWebViewEnvironmentWithOptionsInternal returned hr=0x%08lx\n",
                       static_cast<unsigned long>(hr));
                if (SUCCEEDED(hr)) {
                    g_hWebViewDll = hEmbedded;
                    return true;
                }
            } else {
                printf("PhoenixWin32: Export CreateWebViewEnvironmentWithOptionsInternal missing\n");
            }
            g_hWebViewDll = hEmbedded;
        } else {
            printf("PhoenixWin32: LoadLibraryW failed err=%lu\n", static_cast<unsigned long>(GetLastError()));
        }
    } else {
        printf("PhoenixWin32: EmbeddedBrowserWebView.dll not found\n");
    }

    return false;
}

static void BeginCreateController(HWND hwnd)
{
    if (!g_pEnvironment) {
        PostMessageW(hwnd, WM_PHOENIX_FALLBACK, 0, 0);
        return;
    }

    WV2CtrlHandler* ctrlHandler = CreateCtrlHandler(hwnd);
    if (g_pCtrlHandler) g_pCtrlHandler->lpVtbl->Release(g_pCtrlHandler);
    g_pCtrlHandler = ctrlHandler;

    printf("PhoenixWin32: Step 3 calling CreateCoreWebView2Controller fn=%p hwnd=%p handler=%p\n",
           reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(g_pEnvironment->lpVtbl->CreateCoreWebView2Controller)),
           static_cast<void*>(hwnd),
           static_cast<void*>(ctrlHandler));
    HRESULT hr = g_pEnvironment->lpVtbl->CreateCoreWebView2Controller(g_pEnvironment, hwnd, ctrlHandler);
    printf("PhoenixWin32: Step 3 CreateCoreWebView2Controller returned hr=0x%08lx\n", static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        PostMessageW(hwnd, WM_PHOENIX_FALLBACK, 0, 0);
    }
}

static void CompleteWebViewSetup(HWND hwnd)
{
    if (!g_pController) {
        PostMessageW(hwnd, WM_PHOENIX_FALLBACK, 0, 0);
        return;
    }

    printf("PhoenixWin32: Step 5 SetupView starting\n");

    // Set dark #0b0d0e default background via ICoreWebView2Controller2 (zero white flash)
    WV2Ctrl2* ctrl2 = NULL;
    if (SUCCEEDED(g_pController->lpVtbl->QueryInterface(g_pController, &kIID_Controller2, reinterpret_cast<void**>(&ctrl2))) && ctrl2) {
        COREWEBVIEW2_COLOR darkBg;
        darkBg.A = 255;
        darkBg.R = 11;
        darkBg.G = 13;
        darkBg.B = 14;
        ctrl2->lpVtbl->put_DefaultBackgroundColor(ctrl2, darkBg);
        ctrl2->lpVtbl->base.Release(reinterpret_cast<WV2Ctrl*>(ctrl2));
    }

    if (SUCCEEDED(g_pController->lpVtbl->get_CoreWebView2(g_pController, &g_pWebView)) && g_pWebView) {
        WV2Settings* settings = NULL;
        if (SUCCEEDED(g_pWebView->lpVtbl->get_Settings(g_pWebView, &settings)) && settings) {
            settings->lpVtbl->put_IsScriptEnabled(settings, TRUE);
            settings->lpVtbl->put_AreDefaultScriptDialogsEnabled(settings, TRUE);
            settings->lpVtbl->put_IsStatusBarEnabled(settings, FALSE);
            settings->lpVtbl->put_AreDefaultContextMenusEnabled(settings, TRUE);
            settings->lpVtbl->put_IsZoomControlEnabled(settings, TRUE);
            settings->lpVtbl->Release(settings);
        }

        ResizeWebViewToClient(hwnd);
        g_pController->lpVtbl->put_IsVisible(g_pController, TRUE);

        std::wstring urlW = Utf8ToWide(g_strLaunchUrl);
        HRESULT navHr = g_pWebView->lpVtbl->Navigate(g_pWebView, urlW.c_str());
        printf("PhoenixWin32: Step 6 Navigate hr=0x%08lx\n", static_cast<unsigned long>(navHr));
    } else {
        printf("PhoenixWin32: Step 5 get_CoreWebView2 failed\n");
        PostMessageW(hwnd, WM_PHOENIX_FALLBACK, 0, 0);
    }
}

static void CleanupWebViewObjects()
{
    if (g_pWebView) {
        g_pWebView->lpVtbl->Release(g_pWebView);
        g_pWebView = NULL;
    }
    if (g_pController) {
        g_pController->lpVtbl->Close(g_pController);
        g_pController->lpVtbl->Release(g_pController);
        g_pController = NULL;
    }
    if (g_pEnvironment) {
        g_pEnvironment->lpVtbl->Release(g_pEnvironment);
        g_pEnvironment = NULL;
    }
    if (g_pCtrlHandler) {
        g_pCtrlHandler->lpVtbl->Release(g_pCtrlHandler);
        g_pCtrlHandler = NULL;
    }
    if (g_pEnvHandler) {
        g_pEnvHandler->lpVtbl->Release(g_pEnvHandler);
        g_pEnvHandler = NULL;
    }
}

static LRESULT CALLBACK PhoenixWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
        case WM_PHOENIX_INIT_WV2:
            if (!InitWebView2(hwnd, g_wstrUserDataDir)) {
                PostMessageW(hwnd, WM_PHOENIX_FALLBACK, 0, 0);
            }
            return 0;

        case WM_PHOENIX_CREATE_CTRL:
            BeginCreateController(hwnd);
            return 0;

        case WM_PHOENIX_SETUP_VIEW:
            CompleteWebViewSetup(hwnd);
            return 0;

        case WM_SIZE:
            ResizeWebViewToClient(hwnd);
            return 0;

        case WM_MOVE:
        case WM_MOVING:
            if (g_pController) {
                g_pController->lpVtbl->NotifyParentWindowPositionChanged(g_pController);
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
    g_prevFilter = SetUnhandledExceptionFilter(PhoenixCrashLogger);

    PhoenixWindowParams* params = static_cast<PhoenixWindowParams*>(lpParam);
    g_strLaunchUrl = params->url;
    g_wstrUserDataDir = Utf8ToWide(params->userDataDir);
    g_pFallbackFn = params->fallbackFn;
    delete params;

    // Enable crisp HiDPI scaling on Windows Vista+/10/11 displays (dynamic lookup since compat.h sets _WIN32_WINNT=0x0501)
    if (HMODULE hUser32 = GetModuleHandleA("user32.dll")) {
        typedef BOOL (WINAPI *PFN_SetProcessDPIAware)(void);
        PFN_SetProcessDPIAware fnDpi = reinterpret_cast<PFN_SetProcessDPIAware>(GetProcAddress(hUser32, "SetProcessDPIAware"));
        if (fnDpi) fnDpi();
    }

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

    // Kick off WebView2 ONLY after GetMessageW is actively running
    PostMessageW(hwnd, WM_PHOENIX_INIT_WV2, 0, 0);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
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
