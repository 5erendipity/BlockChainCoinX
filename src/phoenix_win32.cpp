// Copyright (c) 2026 BlockChainCoinX Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
//
// Lightweight Native Win32 System Tray Controller & Safe Location Guard for PhoeniX.
// - Zero WebView2, zero COM, zero external DLLs (pure kernel32 + user32 + shell32, _WIN32_WINNT=0x0501 safe).
// - Protects everyday users who launch blockchaincoinx.exe loose from Desktop, Downloads,
//   Temp (ZIP preview), or OneDrive-synced folders while keeping USB drives & dedicated
//   folders zero-prompt portable (./xccx-phoenix).
// - Single-instance detection per datadir: double-clicking blockchaincoinx.exe while running
//   reopens the browser tab cleanly instead of colliding on txleveldb/LOCK.
// - Opens the host OS default browser immediately on launch.
// - Displays a persistent system tray icon reminding the user not to unplug the USB drive.
// - Left-click / double-click reopens the wallet in the default browser with a fresh launch token.
// - Right-click menu offers "Open Wallet in Browser" and "Safe Shutdown (Flush & Eject USB)".
// - Handles Windows logoff/shutdown (WM_QUERYENDSESSION) cleanly via StartShutdown().

#ifdef WIN32

#include "compat.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <shellapi.h>

#include "phoenix_win32.h"
#include "init.h"
#include "sync.h"
#include "util.h"

#include <objbase.h>

#include <stdint.h>
#include <cctype>
#include <cstring>
#include <cwchar>
#include <sstream>
#include <string>
#include <vector>

namespace {

// Resource ID matching src/phoenix-res.rc
static const WORD kPhoenixIconResId = 101;

// Tray & splash window constants
static const UINT kTrayIconId               = 1;
static const UINT WM_PHOENIX_TRAY           = WM_APP + 201;
static const UINT WM_PHOENIX_SHUTDOWN       = WM_APP + 202;
static const UINT WM_PHOENIX_REOPEN         = WM_APP + 203;
static const UINT WM_PHOENIX_SPLASH_UPDATE  = WM_APP + 204;
static const UINT WM_PHOENIX_SPLASH_CLOSE   = WM_APP + 205;
static const UINT IDM_PHOENIX_OPEN          = 40001;
static const UINT IDM_PHOENIX_SHUTDOWN      = 40002;

static const wchar_t* kTrayClassName        = L"XCCXPhoenixTrayWindow";
static const wchar_t* kSplashClassName      = L"XCCXPhoenixSplashWindow";

struct PhoenixTrayParams {
    std::string url;
    std::string dataDir;
    PhoenixOpenBrowserFn openBrowserFn;
    PhoenixIssueUrlFn issueUrlFn;
};

static CCriticalSection cs_phoenixWin32;
static HWND g_hwndTray = NULL;
static HANDLE g_hTrayThread = NULL;
static NOTIFYICONDATAW g_nid;
static bool g_fTrayAdded = false;
static std::string g_strInitialUrl;
static PhoenixOpenBrowserFn g_pOpenBrowserFn = NULL;
static PhoenixIssueUrlFn g_pIssueUrlFn = NULL;

static std::string NormalizeWinPathLower(const std::string& in)
{
    std::string norm;
    norm.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        char c = in[i];
        if (c == '/') c = '\\';
        norm.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    while (norm.size() > 3 && norm[norm.size() - 1] == '\\') {
        norm.erase(norm.size() - 1);
    }
    return norm;
}

static bool DirExistsA(const std::string& path)
{
    DWORD attrs = GetFileAttributesA(path.c_str());
    return (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0);
}

static bool EndsWithPathSegment(const std::string& normLower, const char* suffix)
{
    std::string s(suffix);
    if (normLower.size() < s.size()) return false;
    return normLower.compare(normLower.size() - s.size(), s.size(), s) == 0;
}

static bool IsHazardousDesktopOrSyncPath(const std::string& exeDir)
{
    // If on a removable USB drive, always allow portable ./xccx-phoenix without prompting
    if (exeDir.size() >= 2 && exeDir[1] == ':') {
        char root[4] = { exeDir[0], ':', '\\', '\0' };
        UINT driveType = GetDriveTypeA(root);
        if (driveType == DRIVE_REMOVABLE) {
            return false;
        }
    }

    std::string norm = NormalizeWinPathLower(exeDir);

    // OneDrive-synced directories (e.g. C:\Users\Name\OneDrive\Desktop) can corrupt live LevelDB
    if (norm.find("\\onedrive") != std::string::npos) {
        return true;
    }
    // Loose directly on Desktop or Downloads
    if (EndsWithPathSegment(norm, "\\desktop") || EndsWithPathSegment(norm, "\\downloads")) {
        return true;
    }
    // Running inside Windows Temp (e.g. user double-clicked straight from a ZIP preview)
    if (norm.find("\\appdata\\local\\temp") != std::string::npos ||
        norm.find("\\windows\\temp") != std::string::npos) {
        return true;
    }
    return false;
}

static std::string GetSafeLocalAppDataFallbackDir()
{
    char buf[MAX_PATH] = {0};
    DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        n = GetEnvironmentVariableA("APPDATA", buf, MAX_PATH);
    }
    if (n == 0 || n >= MAX_PATH) {
        return "";
    }
    std::string base(buf, n);
    if (!base.empty() && base[base.size() - 1] != '\\' && base[base.size() - 1] != '/') {
        base.push_back('\\');
    }
    return base + "xccx-phoenix";
}

// Deterministic 64-bit FNV-1a hash of normalized dataDir so each USB folder has
// a unique hidden tray window title without exposing filesystem paths.
static std::wstring MakeInstanceWindowTitleW(const std::string& dataDir)
{
    std::string norm = NormalizeWinPathLower(dataDir);
    while (!norm.empty() && norm[norm.size() - 1] == '\\') {
        norm.erase(norm.size() - 1);
    }

    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < norm.size(); ++i) {
        h ^= static_cast<unsigned char>(norm[i]);
        h *= 1099511628211ULL;
    }

    static const wchar_t* kHex = L"0123456789abcdef";
    std::wstring title = L"XCCX_PHOENIX_";
    for (int shift = 60; shift >= 0; shift -= 4) {
        title.push_back(kHex[(h >> shift) & 0x0F]);
    }
    return title;
}

static void SetTrayTip(const wchar_t* tip)
{
    if (!g_fTrayAdded || !tip) return;
    std::wcsncpy(g_nid.szTip, tip, (sizeof(g_nid.szTip) / sizeof(g_nid.szTip[0])) - 1);
    g_nid.szTip[(sizeof(g_nid.szTip) / sizeof(g_nid.szTip[0])) - 1] = L'\0';
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

static void ReopenWalletInBrowser()
{
    if (!g_pOpenBrowserFn) return;
    std::string targetUrl = g_pIssueUrlFn ? g_pIssueUrlFn() : g_strInitialUrl;
    if (!targetUrl.empty()) {
        g_pOpenBrowserFn(targetUrl);
    }
}

static void RemoveTrayIcon()
{
    if (g_fTrayAdded) {
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        g_fTrayAdded = false;
    }
}

static void ShowTrayContextMenu(HWND hwnd)
{
    HMENU hMenu = CreatePopupMenu();
    if (!hMenu) return;

    AppendMenuW(hMenu, MF_STRING, IDM_PHOENIX_OPEN, L"Open XCCX Wallet in Browser");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(hMenu, MF_STRING, IDM_PHOENIX_SHUTDOWN, L"Safe Shutdown (Flush && Eject USB)");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(hMenu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_LEFTALIGN, pt.x, pt.y, 0, hwnd, NULL);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(hMenu);
}

static LRESULT CALLBACK PhoenixTrayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
        case WM_PHOENIX_TRAY:
            if (lParam == WM_LBUTTONDBLCLK || lParam == WM_LBUTTONUP) {
                ReopenWalletInBrowser();
            } else if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
                ShowTrayContextMenu(hwnd);
            }
            return 0;

        case WM_PHOENIX_REOPEN:
            ReopenWalletInBrowser();
            return 0;

        case WM_COMMAND: {
            UINT cmdId = LOWORD(wParam);
            if (cmdId == IDM_PHOENIX_OPEN) {
                ReopenWalletInBrowser();
            } else if (cmdId == IDM_PHOENIX_SHUTDOWN) {
                SetTrayTip(L"XCCX PhoeniX - Flushing wallet.dat... Do NOT Unplug USB");
                StartShutdown();
            }
            return 0;
        }

        case WM_QUERYENDSESSION:
        case WM_ENDSESSION:
            StartShutdown();
            return TRUE;

        case WM_PHOENIX_SHUTDOWN:
            RemoveTrayIcon();
            DestroyWindow(hwnd);
            return 0;

        case WM_CLOSE:
            RemoveTrayIcon();
            DestroyWindow(hwnd);
            StartShutdown();
            return 0;

        case WM_DESTROY: {
            RemoveTrayIcon();
            LOCK(cs_phoenixWin32);
            g_hwndTray = NULL;
            PostQuitMessage(0);
            return 0;
        }

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

static DWORD WINAPI PhoenixTrayThreadProc(LPVOID lpParam)
{
    PhoenixTrayParams* params = static_cast<PhoenixTrayParams*>(lpParam);
    g_strInitialUrl = params->url;
    std::wstring windowTitle = MakeInstanceWindowTitleW(params->dataDir);
    g_pOpenBrowserFn = params->openBrowserFn;
    g_pIssueUrlFn = params->issueUrlFn;
    delete params;

    HINSTANCE hInst = GetModuleHandleW(NULL);

    HICON hIconSmall = static_cast<HICON>(LoadImageW(
        hInst, MAKEINTRESOURCEW(kPhoenixIconResId), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    if (!hIconSmall) {
        hIconSmall = LoadIconA(NULL, IDI_APPLICATION);
    }

    WNDCLASSEXW wc;
    std::memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = PhoenixTrayWndProc;
    wc.hInstance = hInst;
    wc.hIconSm = hIconSmall;
    wc.lpszClassName = kTrayClassName;
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(
        0,
        kTrayClassName,
        windowTitle.c_str(),
        WS_OVERLAPPED,
        0, 0, 0, 0,
        NULL, NULL, hInst, NULL);

    if (!hwnd) {
        if (g_pOpenBrowserFn && !g_strInitialUrl.empty()) {
            g_pOpenBrowserFn(g_strInitialUrl);
        }
        return 0;
    }

    {
        LOCK(cs_phoenixWin32);
        g_hwndTray = hwnd;
    }

    std::memset(&g_nid, 0, sizeof(g_nid));
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = hwnd;
    g_nid.uID = kTrayIconId;
    g_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_nid.uCallbackMessage = WM_PHOENIX_TRAY;
    g_nid.hIcon = hIconSmall;

    const wchar_t* tip = L"XCCX PhoeniX - Running (Do NOT Unplug USB)";
    std::wcsncpy(g_nid.szTip, tip, (sizeof(g_nid.szTip) / sizeof(g_nid.szTip[0])) - 1);
    g_nid.szTip[(sizeof(g_nid.szTip) / sizeof(g_nid.szTip[0])) - 1] = L'\0';

    g_fTrayAdded = (Shell_NotifyIconW(NIM_ADD, &g_nid) == TRUE);

    // Open the host OS default browser immediately on launch
    if (g_pOpenBrowserFn && !g_strInitialUrl.empty()) {
        g_pOpenBrowserFn(g_strInitialUrl);
    }

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    RemoveTrayIcon();
    {
        LOCK(cs_phoenixWin32);
        g_hwndTray = NULL;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Native Win32 Core-Identical Splash Screen (ProgressSplashScreen)
// Dynamically loads gdiplus.dll (zero extra linker flags, Windows XP..11)
// and renders the exact Core Qt splash3.png + gold status line + rounded bar.
// ---------------------------------------------------------------------------

struct GdipStartupInput {
    UINT32 GdiplusVersion;
    void* DebugEventCallback;
    BOOL SuppressBackgroundThread;
    BOOL SuppressExternalCodecs;
};

struct GdipRectF {
    float X;
    float Y;
    float Width;
    float Height;
};

typedef int (WINAPI *FnGdiplusStartup)(ULONG_PTR*, const GdipStartupInput*, void*);
typedef void (WINAPI *FnGdiplusShutdown)(ULONG_PTR);
typedef int (WINAPI *FnGdipCreateBitmapFromStream)(IStream*, void**);
typedef int (WINAPI *FnGdipGetImageWidth)(void*, UINT*);
typedef int (WINAPI *FnGdipGetImageHeight)(void*, UINT*);
typedef int (WINAPI *FnGdipDisposeImage)(void*);
typedef int (WINAPI *FnGdipCreateFromHDC)(HDC, void**);
typedef int (WINAPI *FnGdipDeleteGraphics)(void*);
typedef int (WINAPI *FnGdipSetSmoothingMode)(void*, int);
typedef int (WINAPI *FnGdipSetInterpolationMode)(void*, int);
typedef int (WINAPI *FnGdipSetTextRenderingHint)(void*, int);
typedef int (WINAPI *FnGdipDrawImageRectI)(void*, void*, INT, INT, INT, INT);
typedef int (WINAPI *FnGdipCreatePath)(int, void**);
typedef int (WINAPI *FnGdipDeletePath)(void*);
typedef int (WINAPI *FnGdipAddPathArc)(void*, float, float, float, float, float, float);
typedef int (WINAPI *FnGdipClosePathFigure)(void*);
typedef int (WINAPI *FnGdipCreateSolidFill)(DWORD, void**);
typedef int (WINAPI *FnGdipDeleteBrush)(void*);
typedef int (WINAPI *FnGdipCreatePen1)(DWORD, float, int, void**);
typedef int (WINAPI *FnGdipDeletePen)(void*);
typedef int (WINAPI *FnGdipFillPath)(void*, void*, void*);
typedef int (WINAPI *FnGdipDrawPath)(void*, void*, void*);
typedef int (WINAPI *FnGdipCreateFontFamilyFromName)(const WCHAR*, void*, void**);
typedef int (WINAPI *FnGdipDeleteFontFamily)(void*);
typedef int (WINAPI *FnGdipCreateFont)(const void*, float, INT, int, void**);
typedef int (WINAPI *FnGdipDeleteFont)(void*);
typedef int (WINAPI *FnGdipCreateStringFormat)(INT, LANGID, void**);
typedef int (WINAPI *FnGdipDeleteStringFormat)(void*);
typedef int (WINAPI *FnGdipSetStringFormatAlign)(void*, int);
typedef int (WINAPI *FnGdipSetStringFormatLineAlign)(void*, int);
typedef int (WINAPI *FnGdipSetStringFormatFlags)(void*, INT);
typedef int (WINAPI *FnGdipSetStringFormatTrimming)(void*, INT);
typedef int (WINAPI *FnGdipDrawString)(void*, const WCHAR*, INT, const void*, const GdipRectF*, const void*, const void*);

struct GdipApi {
    HMODULE hMod;
    FnGdiplusStartup Startup;
    FnGdiplusShutdown Shutdown;
    FnGdipCreateBitmapFromStream CreateBitmapFromStream;
    FnGdipGetImageWidth GetImageWidth;
    FnGdipGetImageHeight GetImageHeight;
    FnGdipDisposeImage DisposeImage;
    FnGdipCreateFromHDC CreateFromHDC;
    FnGdipDeleteGraphics DeleteGraphics;
    FnGdipSetSmoothingMode SetSmoothingMode;
    FnGdipSetInterpolationMode SetInterpolationMode;
    FnGdipSetTextRenderingHint SetTextRenderingHint;
    FnGdipDrawImageRectI DrawImageRectI;
    FnGdipCreatePath CreatePath;
    FnGdipDeletePath DeletePath;
    FnGdipAddPathArc AddPathArc;
    FnGdipClosePathFigure ClosePathFigure;
    FnGdipCreateSolidFill CreateSolidFill;
    FnGdipDeleteBrush DeleteBrush;
    FnGdipCreatePen1 CreatePen1;
    FnGdipDeletePen DeletePen;
    FnGdipFillPath FillPath;
    FnGdipDrawPath DrawPath;
    FnGdipCreateFontFamilyFromName CreateFontFamilyFromName;
    FnGdipDeleteFontFamily DeleteFontFamily;
    FnGdipCreateFont CreateFont;
    FnGdipDeleteFont DeleteFont;
    FnGdipCreateStringFormat CreateStringFormat;
    FnGdipDeleteStringFormat DeleteStringFormat;
    FnGdipSetStringFormatAlign SetStringFormatAlign;
    FnGdipSetStringFormatLineAlign SetStringFormatLineAlign;
    FnGdipSetStringFormatFlags SetStringFormatFlags;
    FnGdipSetStringFormatTrimming SetStringFormatTrimming;
    FnGdipDrawString DrawString;
};

struct PhoenixSplashParams {
    const unsigned char* pngData;
    size_t pngSize;
    HANDLE hReadyEvent;
};

struct PhoenixSplashCtx {
    GdipApi gdip;
    ULONG_PTR gdipToken;
    int width;
    int height;
    HDC hdcBg;
    HBITMAP hBmpBg;
    HBITMAP hOldBg;
    HDC hdcBack;
    HBITMAP hBmpBack;
    HBITMAP hOldBack;
    void* fontFamily;
    void* font;
    void* strFormat;
    void* brushShadow;
    void* brushGold;
    void* brushTrack;
    void* penTrack;
};

static CCriticalSection cs_phoenixSplash;
static HWND g_hwndSplash = NULL;
static HANDLE g_hSplashThread = NULL;
static bool g_fSplashStopRequested = false;
static int g_nSplashProgress = 0;
static std::string g_strSplashMessage;

static bool LoadGdipApi(GdipApi& api)
{
    std::memset(&api, 0, sizeof(api));
    api.hMod = LoadLibraryW(L"gdiplus.dll");
    if (!api.hMod) {
        return false;
    }

    api.Startup = reinterpret_cast<FnGdiplusStartup>(GetProcAddress(api.hMod, "GdiplusStartup"));
    api.Shutdown = reinterpret_cast<FnGdiplusShutdown>(GetProcAddress(api.hMod, "GdiplusShutdown"));
    api.CreateBitmapFromStream = reinterpret_cast<FnGdipCreateBitmapFromStream>(GetProcAddress(api.hMod, "GdipCreateBitmapFromStream"));
    api.GetImageWidth = reinterpret_cast<FnGdipGetImageWidth>(GetProcAddress(api.hMod, "GdipGetImageWidth"));
    api.GetImageHeight = reinterpret_cast<FnGdipGetImageHeight>(GetProcAddress(api.hMod, "GdipGetImageHeight"));
    api.DisposeImage = reinterpret_cast<FnGdipDisposeImage>(GetProcAddress(api.hMod, "GdipDisposeImage"));
    api.CreateFromHDC = reinterpret_cast<FnGdipCreateFromHDC>(GetProcAddress(api.hMod, "GdipCreateFromHDC"));
    api.DeleteGraphics = reinterpret_cast<FnGdipDeleteGraphics>(GetProcAddress(api.hMod, "GdipDeleteGraphics"));
    api.SetSmoothingMode = reinterpret_cast<FnGdipSetSmoothingMode>(GetProcAddress(api.hMod, "GdipSetSmoothingMode"));
    api.SetInterpolationMode = reinterpret_cast<FnGdipSetInterpolationMode>(GetProcAddress(api.hMod, "GdipSetInterpolationMode"));
    api.SetTextRenderingHint = reinterpret_cast<FnGdipSetTextRenderingHint>(GetProcAddress(api.hMod, "GdipSetTextRenderingHint"));
    api.DrawImageRectI = reinterpret_cast<FnGdipDrawImageRectI>(GetProcAddress(api.hMod, "GdipDrawImageRectI"));
    api.CreatePath = reinterpret_cast<FnGdipCreatePath>(GetProcAddress(api.hMod, "GdipCreatePath"));
    api.DeletePath = reinterpret_cast<FnGdipDeletePath>(GetProcAddress(api.hMod, "GdipDeletePath"));
    api.AddPathArc = reinterpret_cast<FnGdipAddPathArc>(GetProcAddress(api.hMod, "GdipAddPathArc"));
    api.ClosePathFigure = reinterpret_cast<FnGdipClosePathFigure>(GetProcAddress(api.hMod, "GdipClosePathFigure"));
    api.CreateSolidFill = reinterpret_cast<FnGdipCreateSolidFill>(GetProcAddress(api.hMod, "GdipCreateSolidFill"));
    api.DeleteBrush = reinterpret_cast<FnGdipDeleteBrush>(GetProcAddress(api.hMod, "GdipDeleteBrush"));
    api.CreatePen1 = reinterpret_cast<FnGdipCreatePen1>(GetProcAddress(api.hMod, "GdipCreatePen1"));
    api.DeletePen = reinterpret_cast<FnGdipDeletePen>(GetProcAddress(api.hMod, "GdipDeletePen"));
    api.FillPath = reinterpret_cast<FnGdipFillPath>(GetProcAddress(api.hMod, "GdipFillPath"));
    api.DrawPath = reinterpret_cast<FnGdipDrawPath>(GetProcAddress(api.hMod, "GdipDrawPath"));
    api.CreateFontFamilyFromName = reinterpret_cast<FnGdipCreateFontFamilyFromName>(GetProcAddress(api.hMod, "GdipCreateFontFamilyFromName"));
    api.DeleteFontFamily = reinterpret_cast<FnGdipDeleteFontFamily>(GetProcAddress(api.hMod, "GdipDeleteFontFamily"));
    api.CreateFont = reinterpret_cast<FnGdipCreateFont>(GetProcAddress(api.hMod, "GdipCreateFont"));
    api.DeleteFont = reinterpret_cast<FnGdipDeleteFont>(GetProcAddress(api.hMod, "GdipDeleteFont"));
    api.CreateStringFormat = reinterpret_cast<FnGdipCreateStringFormat>(GetProcAddress(api.hMod, "GdipCreateStringFormat"));
    api.DeleteStringFormat = reinterpret_cast<FnGdipDeleteStringFormat>(GetProcAddress(api.hMod, "GdipDeleteStringFormat"));
    api.SetStringFormatAlign = reinterpret_cast<FnGdipSetStringFormatAlign>(GetProcAddress(api.hMod, "GdipSetStringFormatAlign"));
    api.SetStringFormatLineAlign = reinterpret_cast<FnGdipSetStringFormatLineAlign>(GetProcAddress(api.hMod, "GdipSetStringFormatLineAlign"));
    api.SetStringFormatFlags = reinterpret_cast<FnGdipSetStringFormatFlags>(GetProcAddress(api.hMod, "GdipSetStringFormatFlags"));
    api.SetStringFormatTrimming = reinterpret_cast<FnGdipSetStringFormatTrimming>(GetProcAddress(api.hMod, "GdipSetStringFormatTrimming"));
    api.DrawString = reinterpret_cast<FnGdipDrawString>(GetProcAddress(api.hMod, "GdipDrawString"));

    if (!api.Startup || !api.Shutdown || !api.CreateBitmapFromStream ||
        !api.GetImageWidth || !api.GetImageHeight || !api.DisposeImage ||
        !api.CreateFromHDC || !api.DeleteGraphics || !api.SetSmoothingMode ||
        !api.DrawImageRectI || !api.CreatePath || !api.DeletePath ||
        !api.AddPathArc || !api.ClosePathFigure || !api.CreateSolidFill ||
        !api.DeleteBrush || !api.CreatePen1 || !api.DeletePen ||
        !api.FillPath || !api.DrawPath || !api.CreateFontFamilyFromName ||
        !api.DeleteFontFamily || !api.CreateFont || !api.DeleteFont ||
        !api.CreateStringFormat || !api.DeleteStringFormat ||
        !api.SetStringFormatAlign || !api.SetStringFormatLineAlign ||
        !api.DrawString) {
        FreeLibrary(api.hMod);
        std::memset(&api, 0, sizeof(api));
        return false;
    }
    return true;
}

static std::wstring Utf8ToWideSplash(const std::string& utf8)
{
    if (utf8.empty()) return std::wstring();
    int len = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), NULL, 0);
    if (len <= 0) {
        len = MultiByteToWideChar(CP_ACP, 0, utf8.c_str(), static_cast<int>(utf8.size()), NULL, 0);
        if (len <= 0) return std::wstring();
        std::vector<wchar_t> buf(static_cast<size_t>(len));
        MultiByteToWideChar(CP_ACP, 0, utf8.c_str(), static_cast<int>(utf8.size()), &buf[0], len);
        return std::wstring(&buf[0], static_cast<size_t>(len));
    }
    std::vector<wchar_t> buf(static_cast<size_t>(len));
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), &buf[0], len);
    return std::wstring(&buf[0], static_cast<size_t>(len));
}

static HBITMAP Create32BitDibSection(HDC hdc, int w, int h)
{
    BITMAPINFO bmi;
    std::memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = NULL;
    return CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
}

static void AddRoundedRectPath(const GdipApi& gdip, void* path, float x, float y, float w, float h, float r)
{
    if (r * 2.0f > w) r = w * 0.5f;
    if (r * 2.0f > h) r = h * 0.5f;
    float d = r * 2.0f;
    if (d <= 0.1f) {
        return;
    }
    gdip.AddPathArc(path, x,         y,         d, d, 180.0f, 90.0f);
    gdip.AddPathArc(path, x + w - d, y,         d, d, 270.0f, 90.0f);
    gdip.AddPathArc(path, x + w - d, y + h - d, d, d,   0.0f, 90.0f);
    gdip.AddPathArc(path, x,         y + h - d, d, d,  90.0f, 90.0f);
    gdip.ClosePathFigure(path);
}

static void PaintPhoenixSplash(PhoenixSplashCtx* ctx, HDC hdcPaint)
{
    if (!ctx || !ctx->hdcBg || !ctx->hdcBack) return;

    // 1. Blit cached splash3.png artwork onto the offscreen backbuffer
    BitBlt(ctx->hdcBack, 0, 0, ctx->width, ctx->height, ctx->hdcBg, 0, 0, SRCCOPY);

    int nProgress = 0;
    std::string strMsg;
    {
        LOCK(cs_phoenixSplash);
        nProgress = g_nSplashProgress;
        strMsg = g_strSplashMessage;
    }

    // 2. Render the exact Core Qt ProgressSplashScreen overlay with antialiased GDI+
    void* graphics = NULL;
    if (ctx->gdip.CreateFromHDC(ctx->hdcBack, &graphics) == 0 && graphics) {
        ctx->gdip.SetSmoothingMode(graphics, 4); // SmoothingModeAntiAlias
        if (ctx->gdip.SetTextRenderingHint) {
            ctx->gdip.SetTextRenderingHint(graphics, 3); // TextRenderingHintAntiAliasGridFit
        }

        const float margin = 24.0f;
        const float barHeight = 8.0f;
        const float barWidth = static_cast<float>(ctx->width) - margin * 2.0f;
        const float barY = static_cast<float>(ctx->height) - 16.0f;

        if (!strMsg.empty() && ctx->font && ctx->strFormat) {
            std::wstring wmsg = Utf8ToWideSplash(strMsg);
            if (!wmsg.empty()) {
                GdipRectF shadowRect = { margin + 1.0f, barY - 22.0f + 1.0f, barWidth, 18.0f };
                GdipRectF textRect   = { margin,        barY - 22.0f,        barWidth, 18.0f };
                if (ctx->brushShadow) {
                    ctx->gdip.DrawString(graphics, wmsg.c_str(), static_cast<INT>(wmsg.size()),
                                         ctx->font, &shadowRect, ctx->strFormat, ctx->brushShadow);
                }
                if (ctx->brushGold) {
                    ctx->gdip.DrawString(graphics, wmsg.c_str(), static_cast<INT>(wmsg.size()),
                                         ctx->font, &textRect, ctx->strFormat, ctx->brushGold);
                }
            }
        }

        // Progress track: rounded rect (margin, barY, barWidth, barHeight), radius 4.0
        void* trackPath = NULL;
        if (ctx->gdip.CreatePath(0, &trackPath) == 0 && trackPath) {
            AddRoundedRectPath(ctx->gdip, trackPath, margin, barY, barWidth, barHeight, 4.0f);
            if (ctx->brushTrack) {
                ctx->gdip.FillPath(graphics, ctx->brushTrack, trackPath);
            }
            if (ctx->penTrack) {
                ctx->gdip.DrawPath(graphics, ctx->penTrack, trackPath);
            }
            ctx->gdip.DeletePath(trackPath);
        }

        // Progress fill: rounded rect (margin + 1, barY + 1, fillW, barHeight - 2), radius 3.0
        if (nProgress > 0 && barWidth > 2.0f && ctx->brushGold) {
            float maxFillW = barWidth - 2.0f;
            float fillW = maxFillW * (static_cast<float>(nProgress) / 100.0f);
            if (fillW < 6.0f) fillW = 6.0f;
            if (fillW > maxFillW) fillW = maxFillW;

            void* fillPath = NULL;
            if (ctx->gdip.CreatePath(0, &fillPath) == 0 && fillPath) {
                AddRoundedRectPath(ctx->gdip, fillPath, margin + 1.0f, barY + 1.0f, fillW, barHeight - 2.0f, 3.0f);
                ctx->gdip.FillPath(graphics, ctx->brushGold, fillPath);
                ctx->gdip.DeletePath(fillPath);
            }
        }

        ctx->gdip.DeleteGraphics(graphics);
    }

    // 3. Present complete frame in one atomic BitBlt (zero flicker)
    BitBlt(hdcPaint, 0, 0, ctx->width, ctx->height, ctx->hdcBack, 0, 0, SRCCOPY);
}

static LRESULT CALLBACK PhoenixSplashWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    PhoenixSplashCtx* ctx = reinterpret_cast<PhoenixSplashCtx*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;

        case WM_PHOENIX_SPLASH_UPDATE:
            InvalidateRect(hwnd, NULL, FALSE);
            UpdateWindow(hwnd);
            return 0;

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            if (ctx && hdc) {
                PaintPhoenixSplash(ctx, hdc);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_PHOENIX_SPLASH_CLOSE:
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY: {
            LOCK(cs_phoenixSplash);
            g_hwndSplash = NULL;
            PostQuitMessage(0);
            return 0;
        }

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

static void DestroyPhoenixSplashCtx(PhoenixSplashCtx& ctx)
{
    if (ctx.penTrack) { ctx.gdip.DeletePen(ctx.penTrack); ctx.penTrack = NULL; }
    if (ctx.brushTrack) { ctx.gdip.DeleteBrush(ctx.brushTrack); ctx.brushTrack = NULL; }
    if (ctx.brushGold) { ctx.gdip.DeleteBrush(ctx.brushGold); ctx.brushGold = NULL; }
    if (ctx.brushShadow) { ctx.gdip.DeleteBrush(ctx.brushShadow); ctx.brushShadow = NULL; }
    if (ctx.strFormat) { ctx.gdip.DeleteStringFormat(ctx.strFormat); ctx.strFormat = NULL; }
    if (ctx.font) { ctx.gdip.DeleteFont(ctx.font); ctx.font = NULL; }
    if (ctx.fontFamily) { ctx.gdip.DeleteFontFamily(ctx.fontFamily); ctx.fontFamily = NULL; }

    if (ctx.hdcBack) {
        if (ctx.hOldBack) SelectObject(ctx.hdcBack, ctx.hOldBack);
        if (ctx.hBmpBack) DeleteObject(ctx.hBmpBack);
        DeleteDC(ctx.hdcBack);
        ctx.hdcBack = NULL;
        ctx.hBmpBack = NULL;
        ctx.hOldBack = NULL;
    }
    if (ctx.hdcBg) {
        if (ctx.hOldBg) SelectObject(ctx.hdcBg, ctx.hOldBg);
        if (ctx.hBmpBg) DeleteObject(ctx.hBmpBg);
        DeleteDC(ctx.hdcBg);
        ctx.hdcBg = NULL;
        ctx.hBmpBg = NULL;
        ctx.hOldBg = NULL;
    }
    if (ctx.gdipToken && ctx.gdip.Shutdown) {
        ctx.gdip.Shutdown(ctx.gdipToken);
        ctx.gdipToken = 0;
    }
    if (ctx.gdip.hMod) {
        FreeLibrary(ctx.gdip.hMod);
        ctx.gdip.hMod = NULL;
    }
}

static DWORD WINAPI PhoenixSplashThreadProc(LPVOID lpParam)
{
    PhoenixSplashParams* params = static_cast<PhoenixSplashParams*>(lpParam);
    const unsigned char* pngData = params->pngData;
    size_t pngSize = params->pngSize;
    HANDLE hReadyEvent = params->hReadyEvent;
    delete params;

    PhoenixSplashCtx ctx;
    std::memset(&ctx, 0, sizeof(ctx));

    if (!pngData || pngSize == 0 || !LoadGdipApi(ctx.gdip)) {
        if (hReadyEvent) SetEvent(hReadyEvent);
        return 0;
    }

    GdipStartupInput gdipIn;
    std::memset(&gdipIn, 0, sizeof(gdipIn));
    gdipIn.GdiplusVersion = 1;
    if (ctx.gdip.Startup(&ctx.gdipToken, &gdipIn, NULL) != 0) {
        DestroyPhoenixSplashCtx(ctx);
        if (hReadyEvent) SetEvent(hReadyEvent);
        return 0;
    }

    // Decode embedded splash3.png via IStream
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, pngSize);
    if (!hMem) {
        DestroyPhoenixSplashCtx(ctx);
        if (hReadyEvent) SetEvent(hReadyEvent);
        return 0;
    }
    void* pLocked = GlobalLock(hMem);
    if (pLocked) {
        std::memcpy(pLocked, pngData, pngSize);
        GlobalUnlock(hMem);
    }

    IStream* pStream = NULL;
    if (FAILED(CreateStreamOnHGlobal(hMem, TRUE, &pStream)) || !pStream) {
        GlobalFree(hMem);
        DestroyPhoenixSplashCtx(ctx);
        if (hReadyEvent) SetEvent(hReadyEvent);
        return 0;
    }

    void* pImg = NULL;
    UINT imgW = 0;
    UINT imgH = 0;
    bool imgOk = (ctx.gdip.CreateBitmapFromStream(pStream, &pImg) == 0 && pImg != NULL);
    if (imgOk) {
        ctx.gdip.GetImageWidth(pImg, &imgW);
        ctx.gdip.GetImageHeight(pImg, &imgH);
    }
    if (!imgOk || imgW == 0 || imgH == 0) {
        if (pImg) ctx.gdip.DisposeImage(pImg);
        pStream->Release();
        DestroyPhoenixSplashCtx(ctx);
        if (hReadyEvent) SetEvent(hReadyEvent);
        return 0;
    }

    int screenW = GetSystemMetrics(SM_CXSCREEN);
    int screenH = GetSystemMetrics(SM_CYSCREEN);
    int winW = static_cast<int>(imgW);
    int winH = static_cast<int>(imgH);
    if (screenW > 120 && winW > screenW - 40) {
        double scale = static_cast<double>(screenW - 40) / static_cast<double>(winW);
        winW = static_cast<int>(winW * scale);
        winH = static_cast<int>(winH * scale);
    }
    if (screenH > 120 && winH > screenH - 40) {
        double scale = static_cast<double>(screenH - 40) / static_cast<double>(winH);
        winW = static_cast<int>(winW * scale);
        winH = static_cast<int>(winH * scale);
    }
    if (winW < 160) winW = 160;
    if (winH < 80) winH = 80;
    ctx.width = winW;
    ctx.height = winH;

    // Pre-render decoded splash3.png into a cached 32-bit DIB so repaints never re-decode PNG
    HDC hdcScreen = GetDC(NULL);
    ctx.hdcBg = CreateCompatibleDC(hdcScreen);
    ctx.hBmpBg = Create32BitDibSection(hdcScreen, winW, winH);
    ctx.hdcBack = CreateCompatibleDC(hdcScreen);
    ctx.hBmpBack = Create32BitDibSection(hdcScreen, winW, winH);
    ReleaseDC(NULL, hdcScreen);

    if (!ctx.hdcBg || !ctx.hBmpBg || !ctx.hdcBack || !ctx.hBmpBack) {
        ctx.gdip.DisposeImage(pImg);
        pStream->Release();
        DestroyPhoenixSplashCtx(ctx);
        if (hReadyEvent) SetEvent(hReadyEvent);
        return 0;
    }

    ctx.hOldBg = static_cast<HBITMAP>(SelectObject(ctx.hdcBg, ctx.hBmpBg));
    ctx.hOldBack = static_cast<HBITMAP>(SelectObject(ctx.hdcBack, ctx.hBmpBack));

    void* gBg = NULL;
    if (ctx.gdip.CreateFromHDC(ctx.hdcBg, &gBg) == 0 && gBg) {
        if (ctx.gdip.SetInterpolationMode) {
            ctx.gdip.SetInterpolationMode(gBg, 7); // InterpolationModeHighQualityBicubic
        }
        ctx.gdip.DrawImageRectI(gBg, pImg, 0, 0, winW, winH);
        ctx.gdip.DeleteGraphics(gBg);
    }
    ctx.gdip.DisposeImage(pImg);
    pStream->Release();

    // Create reusable Core ProgressSplashScreen brushes, pen, and typography
    // Exact colors from Core Qt ProgressSplashScreen:
    //   shadow: RGBA(0, 0, 0, 190)       -> 0xBE000000
    //   gold:   RGB(232, 186, 63)        -> 0xFFE8BA3F
    //   track:  RGBA(0, 0, 0, 170)       -> 0xAA000000
    //   border: RGBA(232, 186, 63, 150)  -> 0x96E8BA3F
    ctx.gdip.CreateSolidFill(0xBE000000UL, &ctx.brushShadow);
    ctx.gdip.CreateSolidFill(0xFFE8BA3FUL, &ctx.brushGold);
    ctx.gdip.CreateSolidFill(0xAA000000UL, &ctx.brushTrack);
    ctx.gdip.CreatePen1(0x96E8BA3FUL, 1.0f, 2, &ctx.penTrack);

    if (ctx.gdip.CreateFontFamilyFromName(L"Segoe UI", NULL, &ctx.fontFamily) != 0 || !ctx.fontFamily) {
        if (ctx.gdip.CreateFontFamilyFromName(L"MS Shell Dlg 2", NULL, &ctx.fontFamily) != 0 || !ctx.fontFamily) {
            ctx.gdip.CreateFontFamilyFromName(L"Arial", NULL, &ctx.fontFamily);
        }
    }
    if (ctx.fontFamily) {
        // 12px matches Qt's 9pt default Windows UI font at 96 DPI (UnitPixel = 2)
        ctx.gdip.CreateFont(ctx.fontFamily, 12.0f, 0, 2, &ctx.font);
    }
    if (ctx.gdip.CreateStringFormat(0, 0, &ctx.strFormat) == 0 && ctx.strFormat) {
        ctx.gdip.SetStringFormatAlign(ctx.strFormat, 1);     // StringAlignmentCenter
        ctx.gdip.SetStringFormatLineAlign(ctx.strFormat, 1); // StringAlignmentCenter
        if (ctx.gdip.SetStringFormatFlags) {
            ctx.gdip.SetStringFormatFlags(ctx.strFormat, 0x00001000); // StringFormatFlagsNoWrap
        }
        if (ctx.gdip.SetStringFormatTrimming) {
            ctx.gdip.SetStringFormatTrimming(ctx.strFormat, 3); // StringTrimmingEllipsisCharacter
        }
    }

    {
        LOCK(cs_phoenixSplash);
        if (g_fSplashStopRequested) {
            DestroyPhoenixSplashCtx(ctx);
            if (hReadyEvent) SetEvent(hReadyEvent);
            return 0;
        }
    }

    HINSTANCE hInst = GetModuleHandleW(NULL);
    WNDCLASSEXW wc;
    std::memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = PhoenixSplashWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(NULL, IDC_WAIT);
    wc.lpszClassName = kSplashClassName;
    RegisterClassExW(&wc);

    int posX = (screenW - winW) / 2;
    int posY = (screenH - winH) / 2;
    if (posX < 0) posX = 0;
    if (posY < 0) posY = 0;

    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kSplashClassName,
        L"BlockChainCoinX",
        WS_POPUP,
        posX, posY, winW, winH,
        NULL, NULL, hInst, NULL);

    if (!hwnd) {
        DestroyPhoenixSplashCtx(ctx);
        if (hReadyEvent) SetEvent(hReadyEvent);
        return 0;
    }

    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&ctx));

    bool alreadyStopped = false;
    {
        LOCK(cs_phoenixSplash);
        if (g_fSplashStopRequested) {
            alreadyStopped = true;
        } else {
            g_hwndSplash = hwnd;
        }
    }

    if (alreadyStopped) {
        DestroyWindow(hwnd);
        DestroyPhoenixSplashCtx(ctx);
        if (hReadyEvent) SetEvent(hReadyEvent);
        return 0;
    }

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    if (hReadyEvent) SetEvent(hReadyEvent);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    {
        LOCK(cs_phoenixSplash);
        g_hwndSplash = NULL;
    }
    DestroyPhoenixSplashCtx(ctx);
    return 0;
}

} // namespace

bool ResolvePhoenixWindowsDataDir(
    const std::string& exeDir,
    std::string& outDataDir,
    bool& outIsPortable)
{
    std::string portableDir = exeDir;
    if (!portableDir.empty() && portableDir[portableDir.size() - 1] != '\\' && portableDir[portableDir.size() - 1] != '/') {
        portableDir.push_back('\\');
    }
    portableDir += "xccx-phoenix";

    // 1. If ./xccx-phoenix already exists beside the .exe, or location is safe (USB drive / dedicated folder), use portable ./xccx-phoenix
    if (DirExistsA(portableDir) || !IsHazardousDesktopOrSyncPath(exeDir)) {
        outDataDir = portableDir;
        outIsPortable = true;
        return true;
    }

    // 2. If user previously chose safe local AppData storage on this PC, reuse it silently without re-prompting
    std::string safeLocalDir = GetSafeLocalAppDataFallbackDir();
    if (!safeLocalDir.empty() && DirExistsA(safeLocalDir)) {
        outDataDir = safeLocalDir;
        outIsPortable = false;
        return true;
    }

    // 3. First run loose from Desktop / Downloads / Temp / OneDrive: warn and let user choose
    const wchar_t* msg =
        L"PhoeniX was launched from Desktop, Downloads, Temp,\n"
        L"or a OneDrive-synced folder.\n\n"
        L"Storing a live blockchain database inside OneDrive or\n"
        L"Downloads can cause sync locks or accidental deletion\n"
        L"of wallet.dat.\n\n"
        L"For portable USB mode (recommended):\n"
        L"  Click NO to exit, move blockchaincoinx.exe onto an\n"
        L"  encrypted USB drive (or a folder like C:\\PhoeniX\\),\n"
        L"  and run it there.\n\n"
        L"To run on this PC right now instead:\n"
        L"  Click YES to safely store wallet data in Local AppData\n"
        L"  (outside OneDrive and Downloads).";

    int choice = MessageBoxW(
        NULL,
        msg,
        L"XCCX PhoeniX - Recommended Folder Check",
        MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_SETFOREGROUND);

    if (choice != IDYES) {
        return false;
    }

    if (!safeLocalDir.empty()) {
        outDataDir = safeLocalDir;
        outIsPortable = false;
        return true;
    }

    outDataDir = portableDir;
    outIsPortable = true;
    return true;
}

bool TryReopenExistingPhoenixInstance(const std::string& dataDir)
{
    std::wstring title = MakeInstanceWindowTitleW(dataDir);
    HWND existing = FindWindowW(kTrayClassName, title.c_str());
    if (!existing) {
        return false;
    }
    PostMessageW(existing, WM_PHOENIX_REOPEN, 0, 0);
    return true;
}

bool StartPhoenixWin32Splash(const unsigned char* pngData, size_t pngSize)
{
    if (!pngData || pngSize == 0) {
        return false;
    }

    StopPhoenixWin32Splash();

    {
        LOCK(cs_phoenixSplash);
        g_fSplashStopRequested = false;
        g_nSplashProgress = 0;
        g_strSplashMessage = "Initializing BlockChainCoinX...";
    }

    HANDLE hReadyEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    PhoenixSplashParams* params = new PhoenixSplashParams();
    params->pngData = pngData;
    params->pngSize = pngSize;
    params->hReadyEvent = hReadyEvent;

    g_hSplashThread = CreateThread(NULL, 0, PhoenixSplashThreadProc, params, 0, NULL);
    if (!g_hSplashThread) {
        delete params;
        if (hReadyEvent) CloseHandle(hReadyEvent);
        return false;
    }

    if (hReadyEvent) {
        WaitForSingleObject(hReadyEvent, 500);
        CloseHandle(hReadyEvent);
    }
    return true;
}

void UpdatePhoenixWin32SplashMessage(const std::string& message)
{
    HWND hwnd = NULL;
    {
        LOCK(cs_phoenixSplash);
        g_strSplashMessage = message;
        hwnd = g_hwndSplash;
    }
    if (hwnd && IsWindow(hwnd)) {
        PostMessageW(hwnd, WM_PHOENIX_SPLASH_UPDATE, 0, 0);
    }
}

void UpdatePhoenixWin32SplashProgress(int nProgress)
{
    if (nProgress < 0) nProgress = 0;
    if (nProgress > 100) nProgress = 100;
    HWND hwnd = NULL;
    {
        LOCK(cs_phoenixSplash);
        g_nSplashProgress = nProgress;
        hwnd = g_hwndSplash;
    }
    if (hwnd && IsWindow(hwnd)) {
        PostMessageW(hwnd, WM_PHOENIX_SPLASH_UPDATE, 0, 0);
    }
}

void StopPhoenixWin32Splash()
{
    HWND hwnd = NULL;
    HANDLE hThread = NULL;
    {
        LOCK(cs_phoenixSplash);
        g_fSplashStopRequested = true;
        hwnd = g_hwndSplash;
        hThread = g_hSplashThread;
        g_hSplashThread = NULL;
    }
    if (hwnd && IsWindow(hwnd)) {
        PostMessageW(hwnd, WM_PHOENIX_SPLASH_CLOSE, 0, 0);
    }
    if (hThread) {
        WaitForSingleObject(hThread, 3000);
        CloseHandle(hThread);
    }
}

void ShowPhoenixWin32Alert(const std::string& title, const std::string& message, bool isWarning)
{
    StopPhoenixWin32Splash();
    std::wstring wTitle = Utf8ToWideSplash(title.empty() ? "BlockChainCoinX PhoeniX" : title);
    std::wstring wMsg = Utf8ToWideSplash(message);
    UINT flags = MB_OK | (isWarning ? MB_ICONWARNING : MB_ICONERROR) | MB_SETFOREGROUND | MB_TOPMOST;
    MessageBoxW(NULL, wMsg.c_str(), wTitle.c_str(), flags);
}

bool ConfirmPhoenixWin32PortConflict(int port)
{
    StopPhoenixWin32Splash();
    std::ostringstream titleOss;
    titleOss << "XCCX PhoeniX - Port " << port << " Already In Use";

    std::ostringstream msgOss;
    msgOss << "P2P network port " << port << " is already in use on this computer.\n"
           << "Another BlockChainCoinX wallet (such as Core Qt) is probably running.\n\n"
           << "How would you like to proceed?\n\n"
           << "  Click YES to start PhoeniX alongside it in outbound-only mode\n"
           << "  (-listen=0: connects to peers normally without a port conflict).\n\n"
           << "  Click NO to exit cleanly so you can close the other wallet first.";

    std::wstring wTitle = Utf8ToWideSplash(titleOss.str());
    std::wstring wMsg = Utf8ToWideSplash(msgOss.str());

    int choice = MessageBoxW(
        NULL,
        wMsg.c_str(),
        wTitle.c_str(),
        MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_SETFOREGROUND | MB_TOPMOST);
    return (choice == IDYES);
}

bool StartPhoenixWin32Window(
    const std::string& url,
    const std::string& dataDir,
    PhoenixOpenBrowserFn openBrowserFn,
    PhoenixIssueUrlFn issueUrlFn)
{
    PhoenixTrayParams* params = new PhoenixTrayParams();
    params->url = url;
    params->dataDir = dataDir;
    params->openBrowserFn = openBrowserFn;
    params->issueUrlFn = issueUrlFn;

    g_hTrayThread = CreateThread(NULL, 0, PhoenixTrayThreadProc, params, 0, NULL);
    if (!g_hTrayThread) {
        delete params;
        return false;
    }
    return true;
}

void StopPhoenixWin32Window()
{
    StopPhoenixWin32Splash();
    HWND hwnd = NULL;
    {
        LOCK(cs_phoenixWin32);
        hwnd = g_hwndTray;
    }
    if (hwnd && IsWindow(hwnd)) {
        PostMessageW(hwnd, WM_PHOENIX_SHUTDOWN, 0, 0);
    }
    if (g_hTrayThread) {
        WaitForSingleObject(g_hTrayThread, 3000);
        CloseHandle(g_hTrayThread);
        g_hTrayThread = NULL;
    }
}

#endif // WIN32
