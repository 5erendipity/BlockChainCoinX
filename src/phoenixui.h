// Copyright (c) 2026 BlockChainCoinX Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_PHOENIXUI_H
#define BITCOIN_PHOENIXUI_H

#include <boost/filesystem.hpp>
#include <string>

/**
 * Returns the directory containing the currently running executable
 * (used for portable USB ./data storage).
 */
boost::filesystem::path GetExecutableDirectory();

/**
 * Configures portable ./data datadir when running standalone blockchaincoinx
 * or when -portable is enabled and no explicit -datadir was provided.
 * Must be called right after ParseParameters() and before the first GetDataDir().
 */
bool ConfigurePortableDataDir(bool fDefaultPortable);

/** Returns true if this process is running in portable same-folder ./data mode. */
bool IsPortableModeActive();

/**
 * Starts the embedded loopback-only PhoeniX browser UI server on 127.0.0.1
 * and (unless -phoenixnobrowser is set) opens the system browser to the
 * one-time launch token URL.
 */
bool StartPhoenixUI();

/** Gracefully stops the embedded PhoeniX HTTP server during daemon shutdown. */
void StopPhoenixUI();

#endif // BITCOIN_PHOENIXUI_H
