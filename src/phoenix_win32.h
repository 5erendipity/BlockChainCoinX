// Copyright (c) 2026 BlockChainCoinX Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_PHOENIX_WIN32_H
#define BITCOIN_PHOENIX_WIN32_H

#include <string>

#ifdef WIN32

typedef void (*PhoenixOpenBrowserFn)(const std::string& url);
typedef std::string (*PhoenixIssueUrlFn)(void);

/**
 * Resolves the safest data directory for standalone Windows PhoeniX launches:
 *  - Uses adjacent <exeDir>\data when on a removable USB drive, when <exeDir>\data
 *    already exists, or when in a normal dedicated folder (including USB SSDs).
 *  - Guards against running loose from Desktop, Downloads, Temp, or OneDrive-synced
 *    folders: offers to exit cleanly so the user can move blockchaincoinx.exe to an
 *    encrypted USB drive, or safely store data in %LOCALAPPDATA%\BlockChainCoinX-PhoeniX
 *    (outside OneDrive and isolated from %APPDATA%\blockchaincoinx).
 *
 * Returns false if the user chose to exit cleanly to relocate the executable.
 */
bool ResolvePhoenixWindowsDataDir(
    const std::string& exeDir,
    std::string& outDataDir,
    bool& outIsPortable);

/**
 * Checks whether another PhoeniX instance is already running for dataDir.
 * If found, signals that instance to reopen the wallet in the default browser
 * with a fresh launch token and returns true so the duplicate launch can exit
 * cleanly before touching txleveldb/LOCK.
 */
bool TryReopenExistingPhoenixInstance(const std::string& dataDir);

/**
 * Starts the lightweight native Win32 system tray controller for PhoeniX
 * (zero WebView2, zero external DLLs) and opens the default browser to url.
 *
 * Provides:
 *  - Native tray icon ("XCCX PhoeniX - Running (Do NOT Unplug USB)").
 *  - Left-click / "Open Wallet in Browser" to reopen the UI with a fresh launch token.
 *  - Right-click "Safe Shutdown (Flush & Eject USB)" invoking StartShutdown().
 *  - Graceful StartShutdown() on Windows logoff/shutdown (WM_QUERYENDSESSION).
 */
bool StartPhoenixWin32Window(
    const std::string& url,
    const std::string& dataDir,
    PhoenixOpenBrowserFn openBrowserFn,
    PhoenixIssueUrlFn issueUrlFn = NULL);

/** Removes the tray icon and closes the native tray thread cleanly during daemon shutdown. */
void StopPhoenixWin32Window();

#endif // WIN32

#endif // BITCOIN_PHOENIX_WIN32_H
