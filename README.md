![simple](https://user-images.githubusercontent.com/76568125/216418515-151d7105-14ba-45de-ae8a-03df4ee7f05a.jpg)

# BlockChainCoinX Core (`XCCX`) — Full Node & Staking Edition

> **Branch:** `update-xccx-core` (`v1.1.1.1XM`)
> **Best for:** Production server deployments, full-node Proof-of-Stake (PoS) staking, block production, RPC/API/explorer backends, and ShadowSend encrypted message relay.
>
> *Looking for a fast-syncing desktop or CLI wallet for everyday transactions and encrypted messaging?* See the **[`light-wallet` branch](https://github.com/5erendipity/BlockChainCoinX/tree/light-wallet)** (~2–3 minute setup, ~680 MB pruned footprint).

---

## Which Edition Should I Use?

| Feature | **Core (`update-xccx-core`)** *(this branch)* | **Lite Wallet (`light-wallet`)** |
| :--- | :--- | :--- |
| **Best Application** | Production servers, full-node PoS staking, block production, API/explorer backends, encrypted message relay | Everyday desktop & CLI users, fast sync, smaller disk footprint, fast coin transactions & encrypted messaging |
| **Blockchain Storage** | Full archival chain (`txindex=1`, ~1.6 GB+) | Pruned UTXO chain (`-prune=48`, ~680 MB) |
| **Staking & Block Production** | **Enabled** (full PoW + PoA + PoS validation & staking) | Disabled by default (`-staking=0`) |
| **Sync Method** | Strictly pure peer-to-peer (optional manual full bootstrap via GitHub Releases) | Automatic HTTPS Fast Bootstrap (~2–3 min) with P2P fallback |
| **ShadowSend Messaging** | Full encrypted messaging + public network relay | Full encrypted messaging (client mode) |
| **Binaries** | `blockchaincoinxd`, `blockchaincoinx-qt` | `blockchaincoinxd-lite`, `blockchaincoinx-qt-lite` |

---

## Core Highlights (`v1.1.1.1XM`)

- **Full-Node Production & Staking:** Maintains the complete transaction index (`txindex=1`) and full block history for PoS minting, mining/pool backends, block explorers, and non-custodial web wallet APIs.
- **Pure Peer-to-Peer Architecture:** Connects directly to the XCCX peer network with no third-party bootstrap dependencies.
- **ShadowSend (`smsg`) Relay & Messaging:** Built-in end-to-end encrypted messaging protocol and relay support (`smsg=1`).
- **Separated Network Ports:** Default P2P port **`33090`** and JSON-RPC port **`33100`** (bind RPC to `127.0.0.1` on servers).
- **Desktop Qt Progress Splash:** Live `0%–100%` startup progress bar during block index loading and verification.
- **Static 64-Bit Releases:** Standalone Linux (`x86_64`) and Windows (`win64`) builds with no external runtime library dependencies.

### Quick Start (Server Daemon)

```bash
./blockchaincoinxd -daemon
./blockchaincoinxd getinfo
./blockchaincoinxd getstakinginfo
```

> **Note:** Core full-node data directories (`~/.blockchaincoinx` / `%APPDATA%\blockchaincoinx`) are **not** interchangeable with pruned `light-wallet` data directories.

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

## Protocol History

- **XCCX `v1.1.1.1XM` Core & Lite (Current)** — ShadowSend (`smsg`) integration, P2P/RPC port separation (`33090`/`33100`), block `807,152` `EC_POINT` crash fix, Qt startup progress bar, static 64-bit Linux/Windows builds.
- **XCCX `v1.1.1.1x` (`61116`) XOOX — 02/03/23** *(v1.1.1 retired by U.A.S.F.)*
- **XCCX Infinity (`61116`) !YaY! — 03/20/22 (Mandatory)** *(1.1.0 retired by U.A.S.F.)*
- **XCCX Infinity Update — 11/11/21 (Mandatory)** *(1.0.0 / 60016 retired 12/11/21)*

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
