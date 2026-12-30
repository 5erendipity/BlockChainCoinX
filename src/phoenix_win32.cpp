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

#include <stdint.h>
#include <cctype>
#include <cstring>
#include <cwchar>
#include <string>

namespace {

// Resource ID matching src/phoenix-res.rc
static const WORD kPhoenixIconResId = 101;

// Tray icon & menu constants
static const UINT kTrayIconId          = 1;
static const UINT WM_PHOENIX_TRAY      = WM_APP + 201;
static const UINT WM_PHOENIX_SHUTDOWN  = WM_APP + 202;
static const UINT WM_PHOENIX_REOPEN    = WM_APP + 203;
static const UINT IDM_PHOENIX_OPEN     = 40001;
static const UINT IDM_PHOENIX_SHUTDOWN = 40002;

static const wchar_t* kTrayClassName   = L"XCCXPhoenixTrayWindow";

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
