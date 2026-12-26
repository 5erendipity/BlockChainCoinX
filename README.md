![simple](https://user-images.githubusercontent.com/76568125/216418515-151d7105-14ba-45de-ae8a-03df4ee7f05a.jpg)

# BlockChainCoinX Lite Wallet (`XCCX`) — Fast-Sync Desktop & CLI Edition

> **Branch:** `light-wallet` (`v1.1.1.1XM-lite`)
> **Best for:** Everyday desktop and CLI end users who want fast initial sync, a smaller disk footprint, quick coin transactions, and ShadowSend encrypted messaging.
>
> *Running a production server, staking node, block producer, or public message relay?* See the **[`update-xccx-core` branch](https://github.com/5erendipity/BlockChainCoinX/tree/update-xccx-core)** (full unpruned archival node).

---

## Which Edition Should I Use?

| Feature | **Lite Wallet (`light-wallet`)** *(this branch)* | **Core (`update-xccx-core`)** |
| :--- | :--- | :--- |
| **Best Application** | Everyday desktop & CLI users, fast sync, smaller disk footprint, fast coin transactions & encrypted messaging | Production servers, full-node PoS staking, block production, API/explorer backends, encrypted message relay |
| **Blockchain Storage** | Pruned UTXO chain (`-prune=48`, **~680 MB** on disk) | Full archival chain (`txindex=1`, ~1.6 GB+) |
| **Initial Sync Time** | **~2–3 minutes** via verified HTTPS Fast Bootstrap (or pure P2P) | Pure peer-to-peer full sync (or optional manual bootstrap) |
| **Staking & Block Production** | Disabled by default (`-staking=0`, `-listen=0`) | **Enabled** (full PoW + PoA + PoS staking & block production) |
| **ShadowSend Messaging** | **Enabled** out of the box (fast encrypted messaging) | Full encrypted messaging + public network relay |
| **Binaries** | `blockchaincoinx-qt-lite`, `blockchaincoinxd-lite` | `blockchaincoinx-qt`, `blockchaincoinxd` |

---

## Lite Wallet Highlights

- **2–3 Minute First-Launch Fast Bootstrap (Desktop GUI):** On a fresh install, `blockchaincoinx-qt-lite` automatically fetches a daily pruned snapshot (~500 MB) over HTTPS TLS 1.2, verifies its SHA-256 checksum, extracts it with live `%` progress, and syncs the latest blocks over P2P. You can click **"Skip (sync via P2P)"** at any time, and any network issue falls back seamlessly to P2P.
- **Compact Pruned Footprint (~680 MB):** Runs with a dedicated UTXO set (`-prune=48`, `-txindex=0`) that validates PoW + PoS consensus rules and checkpoints while keeping disk usage minimal.
- **Fast Encrypted Messaging & Coin Transactions:** Full ShadowSend (`smsg`) encrypted messaging and native XCCX UTXO send/receive enabled by default.
- **Smooth Startup Progress:** Gold progress bar on the splash screen reports live `0%–100%` block index loading and verification.
- **Safe Side-by-Side Data Directory:** Stores its data in its own isolated folder (`%APPDATA%\blockchaincoinx-qt-lite` on Windows, `~/.blockchaincoinx-qt-lite` on Linux) so it never touches an existing Core `wallet.dat` or full chaindata.
- **Static 64-Bit Binaries:** Standalone Windows (`win64`) and Linux (`x86_64`) builds with zero extra runtime libraries required.

### Quick Start

- **Desktop GUI (Windows / Linux):** Extract the archive and launch `blockchaincoinx-qt-lite.exe` (Windows) or `./blockchaincoinx-qt-lite` (Linux). First launch runs Fast Bootstrap automatically and syncs to the live tip in minutes.
- **CLI Daemon (Linux / Windows):**
  ```bash
  ./blockchaincoinxd-lite -daemon
  ./blockchaincoinxd-lite getinfo
  ```

> **Note:** Lite pruned data directories are **not** interchangeable with Core's full `txindex` data directories. Always keep a backup of your `wallet.dat`.

---

## About BlockChainCoinX (`XCCX`)

A free community coin, supported exclusively by volunteers in our community.

A secure, transparent, digital medium of exchange for non-reversible intellectual property services.

*XCCX* is a cryptocurrency blockchain purely designed to secure an on-chain, distributed UTXO ledger. The transaction protocol provides a dynamic, automated, intelligent system for chain validators to create value with staking incentives.

*XCCX* is a Secure, Hybrid *PoW+PoA+PoS* coin-chain with a dynamic, free-market driven value.

*Vires In Numeris*

### Official Links

- **Website:** https://www.blockchaincoin.dev/
- **Block Explorer:** https://chainz.cryptoid.info/xccx/
- **Releases:** https://github.com/5erendipity/BlockChainCoinX/releases
- **X (Twitter):** https://x.com/blockchaincoinx
- **Telegram:** https://t.me/blockchaincoinxcore

---

## Tokenized BlockChainCoinX (`XCCX`)

![baselilogo](https://github.com/user-attachments/assets/73d6c6fc-5037-4df8-9501-a1dd60051657)
**BASE TOKEN CONTRACT:** https://basescan.org/token/0x6f8c1de07c9e59a8289705b1033af383dc3681b1

![image](https://github.com/5erendipity/BlockChainCoinX/assets/76568125/2a2e259f-efa6-4eea-b885-0c529b77375a)
**POL ERC-20 TOKEN CONTRACT:** https://polygonscan.com/token/0x2075828cdedc356b5358d979cfd314548842e4a2e

![image](https://github.com/5erendipity/BlockChainCoinX/assets/76568125/640f85a3-309d-487b-b69b-69f587be37fe)
**ERC-20 TOKEN CONTRACT:** https://etherscan.org/token/0x7df4122d3eae29fc8fb6be58d9177e8e560be4fb

![image](https://github.com/5erendipity/BlockChainCoinX/assets/76568125/2378820a-446f-4505-9dff-4737ff56f8e5)
**BEP-20 TOKEN CONTRACT:** https://bscscan.org/token/0x5db5efaea47662677f2d401504520ce2ea866638
