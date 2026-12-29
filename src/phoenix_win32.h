// Copyright (c) 2026 BlockChainCoinX Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_PHOENIX_WIN32_H
#define BITCOIN_PHOENIX_WIN32_H

#include <string>

#ifdef WIN32

typedef void (*PhoenixFallbackBrowserFn)(const std::string& url);

// Launches a self-contained native Win32 window hosting Windows' built-in
// WebView2 runtime (zero external WebView2Loader.dll, zero Edge browser window).
// If WebView2 is unavailable on the host OS, invokes fallbackFn(url).
bool StartPhoenixWin32Window(
    const std::string& url,
    const std::string& userDataDir,
    PhoenixFallbackBrowserFn fallbackFn);

// Closes the native Win32 window cleanly during daemon shutdown.
void StopPhoenixWin32Window();

#endif // WIN32

#endif // BITCOIN_PHOENIX_WIN32_H
