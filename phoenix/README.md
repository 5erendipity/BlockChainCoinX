# BlockChainCoinX — PhoeniX (Stage 1B Local Browser-UI Wallet)

**PhoeniX** is a strictly additive, zero-dependency static browser wallet UI (`phoenix/web-ui/`) paired with a loopback-only local HTTP bridge (`phoenix/bridge/`) that talks directly to your local `blockchaincoinxd` or `blockchaincoinxd-lite` daemon over `127.0.0.1` JSON-RPC.

It leaves existing Qt wallets (`blockchaincoinx-qt`, `blockchaincoinx-qt-lite`), `wallet.dat`, consensus rules, and live `WebWaL` completely untouched, while unlocking clean **macOS Universal (`arm64` + `x86_64`)** desktop support and a shared UI layer across Windows, Linux, macOS, and Web.

---

## Directory Layout

- `phoenix/web-ui/` — Self-contained static HTML/CSS/JS wallet (Overview, Send, Receive + offline SVG QR, Transactions, Staking & UTXOs + live `reservebalance`, ShadowSend SMSG chat, Node & Peers). Zero build step, zero npm packages, zero external CDN requests.
- `phoenix/bridge/phoenix_bridge.py` — Pure Python 3 stdlib loopback bridge (`127.0.0.1:33180`).
- `phoenix/bridge/phoenix-bridge.mjs` — Pure Node.js (>= 18) loopback bridge with identical security & API parity.
- `phoenix/launch-phoenix.sh` / `phoenix/launch-phoenix.bat` — One-click launchers (auto-selects Python 3 or Node.js).
- `phoenix/macos/makefile.macos` & `phoenix/macos/build-phoenix-app.sh` — Headless macOS daemon build & `PhoeniX.app` packager.
- `.github/workflows/phoenix-macos.yml` — Automated GitHub Actions workflow compiling `arm64` + `x86_64` Universal Binary `PhoeniX.app`.

---

## Quick Start (Windows / Linux / macOS)

1. Make sure `blockchaincoinxd` (or `blockchaincoinxd-lite`) is running locally with `server=1`, `rpcbind=127.0.0.1`, `rpcuser`, and `rpcpassword` in `blockchaincoinx.conf`.
2. Launch PhoeniX:
   - **macOS / Linux:**
     ```bash
     ./phoenix/launch-phoenix.sh
     # Or for Lite wallet datadir:
     ./phoenix/launch-phoenix.sh --lite
     ```
   - **Windows:**
     ```bat
     phoenix\launch-phoenix.bat
     ```
3. Your default browser opens `http://127.0.0.1:33180/#token=<ephemeral-256-bit-token>`, which immediately exchanges the one-time token into an `HttpOnly; SameSite=Strict` loopback session and scrubs the URL fragment.

---

## Security Safeguards

- **Loopback-only binding:** Binds strictly to `127.0.0.1` and connects strictly to `127.0.0.1` daemon RPC.
- **DNS rebinding defense:** Rejects any request whose `Host` header is not `127.0.0.1:<port>` or `localhost:<port>`.
- **CSRF defense:** Enforces strict same-origin `Origin`, `Sec-Fetch-Site`, and `X-Requested-With: PhoeniX` headers on all `POST` routes with zero wildcard CORS.
- **Per-launch ephemeral authentication:** Generates a fresh 256-bit one-time bootstrap token and 256-bit session token in memory on every launch, compared in constant time.
- **Authenticated RPC allowlist:** Executes only allowlisted wallet, Coin Control (`createrawtransaction` / `signrawtransaction` / `sendrawtransaction`), and Console RPCs over the per-launch authenticated loopback session (gating daemon shutdown behind `/api/shutdown` and blocking `sendalert`).
- **XSS-safe SMSG rendering:** `phoenix/web-ui/app.js` uses zero `innerHTML`/`outerHTML` and enforces a strict `Content-Security-Policy` (`default-src 'self'`).
- **XCCX `json_spirit` duplicate-key preservation:** Correctly extracts all repeated `"message"`, `"key"`, and `"bucket"` pairs from `smsginbox`, `smsgoutbox`, `smsglocalkeys`, and `smsgbuckets`.
