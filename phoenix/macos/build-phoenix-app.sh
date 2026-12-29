#!/usr/bin/env bash
# Packages a self-contained macOS PhoeniX.app bundle from a compiled blockchaincoinxd binary
# (arm64, x86_64, or Universal Binary combined via lipo) + phoenix/bridge + phoenix/web-ui.
set -euo pipefail

if [ $# -lt 2 ]; then
  echo "Usage: $0 <path-to-blockchaincoinxd> <output-dir>" >&2
  exit 1
fi

DAEMON_BIN="$1"
OUT_DIR="$2"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PHOENIX_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
APP_DIR="$OUT_DIR/PhoeniX.app"

if [ ! -f "$DAEMON_BIN" ]; then
  echo "Error: daemon binary not found at $DAEMON_BIN" >&2
  exit 1
fi

rm -rf "$APP_DIR"
mkdir -p "$APP_DIR/Contents/MacOS" "$APP_DIR/Contents/Resources/phoenix"

cp "$DAEMON_BIN" "$APP_DIR/Contents/MacOS/blockchaincoinxd"
chmod +x "$APP_DIR/Contents/MacOS/blockchaincoinxd"

cp -R "$PHOENIX_DIR/bridge" "$APP_DIR/Contents/Resources/phoenix/bridge"
cp -R "$PHOENIX_DIR/web-ui" "$APP_DIR/Contents/Resources/phoenix/web-ui"

if [ -f "$PHOENIX_DIR/web-ui/xccx-desktop.png" ] && command -v sips >/dev/null 2>&1 && command -v iconutil >/dev/null 2>&1; then
  ICONSET_DIR="$OUT_DIR/XCCX.iconset"
  rm -rf "$ICONSET_DIR"
  mkdir -p "$ICONSET_DIR"
  for sz in 16 32 128 256; do
    sips -z "$sz" "$sz" "$PHOENIX_DIR/web-ui/xccx-desktop.png" --out "$ICONSET_DIR/icon_${sz}x${sz}.png" >/dev/null
    sz2=$((sz * 2))
    sips -z "$sz2" "$sz2" "$PHOENIX_DIR/web-ui/xccx-desktop.png" --out "$ICONSET_DIR/icon_${sz}x${sz}@2x.png" >/dev/null
  done
  iconutil -c icns "$ICONSET_DIR" -o "$APP_DIR/Contents/Resources/XCCX.icns"
  rm -rf "$ICONSET_DIR"
fi

cat > "$APP_DIR/Contents/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleName</key>
  <string>XCCX</string>
  <key>CFBundleDisplayName</key>
  <string>BlockChainCoinX</string>
  <key>CFBundleIdentifier</key>
  <string>dev.blockchaincoin.phoenix</string>
  <key>CFBundleIconFile</key>
  <string>XCCX</string>
  <key>CFBundleVersion</key>
  <string>1.1.1.1</string>
  <key>CFBundleShortVersionString</key>
  <string>1.1.1.1</string>
  <key>CFBundlePackageType</key>
  <string>APPL</string>
  <key>CFBundleExecutable</key>
  <string>phoenix-launcher</string>
  <key>LSMinimumSystemVersion</key>
  <string>11.0</string>
</dict>
</plist>
EOF

cat > "$APP_DIR/Contents/MacOS/phoenix-launcher" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail

MACOS_DIR="$(cd "$(dirname "$0")" && pwd)"
RES_DIR="$(cd "$MACOS_DIR/../Resources/phoenix" && pwd)"
DATADIR="$HOME/Library/Application Support/blockchaincoinx"
CONF="$DATADIR/blockchaincoinx.conf"

mkdir -p "$DATADIR"
if [ ! -f "$CONF" ]; then
  RAND_PASS="$(python3 -c 'import secrets; print(secrets.token_urlsafe(32))')"
  cat > "$CONF" <<CONFEOF
server=1
rpcbind=127.0.0.1
rpcallowip=127.0.0.1
rpcport=33100
rpcuser=phoenixrpc
rpcpassword=$RAND_PASS
smsg=1
CONFEOF
  chmod 600 "$CONF"
fi

if ! pgrep -f "[b]lockchaincoinxd" >/dev/null 2>&1; then
  "$MACOS_DIR/blockchaincoinxd" -daemon -datadir="$DATADIR" -conf="$CONF"
  sleep 2
fi

exec python3 "$RES_DIR/bridge/phoenix_bridge.py" --datadir "$DATADIR" --conf "$CONF"
EOF

chmod +x "$APP_DIR/Contents/MacOS/phoenix-launcher"
echo "[PhoeniX] Packaged macOS app bundle at: $APP_DIR"
