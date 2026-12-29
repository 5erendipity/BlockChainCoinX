#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if command -v python3 >/dev/null 2>&1; then
  exec python3 "$SCRIPT_DIR/bridge/phoenix_bridge.py" "$@"
elif command -v node >/dev/null 2>&1; then
  exec node "$SCRIPT_DIR/bridge/phoenix-bridge.mjs" "$@"
else
  echo "[PhoeniX] Error: Python 3 or Node.js (>= 18) is required to run the local loopback bridge." >&2
  exit 1
fi
