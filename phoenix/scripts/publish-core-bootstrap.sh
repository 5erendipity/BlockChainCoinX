#!/usr/bin/env bash
# XCCX Full Archival Core Bootstrap Publisher for WebWaL (139.180.174.204)
# Safely produces SHA-256 verified xccx-core-latest.tar.gz containing ONLY blk*.dat and txleveldb/.
# Never touches wallet.dat, never uses kill -9, and minimizes daemon downtime (~5-10s NVMe copy).

set -euo pipefail

DATADIR="${XCCX_DATADIR:-/home/xccx/.blockchaincoinx}"
SERVICE_NAME="${XCCX_SERVICE:-blockchaincoinxd}"
STAGE_DIR="/var/tmp/xccx-core-bootstrap-stage"
LOG_FILE="/var/log/xccx-bootstrap.log"
LOCK_FILE="/var/lock/xccx-core-bootstrap.lock"

# Auto-detect existing nginx bootstrap webroot if BOOTSTRAP_DIR is not explicitly set
detect_bootstrap_dir() {
  if [ -n "${BOOTSTRAP_DIR:-}" ]; then
    echo "$BOOTSTRAP_DIR"
    return
  fi
  for cand in \
    /var/www/bootstrap \
    /var/www/html/bootstrap \
    /var/www/xccx/bootstrap \
    /srv/xccx/bootstrap; do
    if [ -d "$cand" ]; then
      echo "$cand"
      return
    fi
  done
  # Fallback: inspect nginx config for /bootstrap alias/root
  local found
  found="$(grep -RhoE '(alias|root)[[:space:]]+[^;]*bootstrap[^;]*' /etc/nginx/ 2>/dev/null | awk '{print $2}' | sed 's:/*$::' | head -n 1 || true)"
  if [ -n "$found" ] && [ -d "$found" ]; then
    echo "$found"
    return
  fi
  echo "/var/www/bootstrap"
}

OUT_DIR="$(detect_bootstrap_dir)"
ARCHIVE_NAME="xccx-core-latest.tar.gz"
SHA_NAME="xccx-core-latest.sha256"

log() {
  printf '[%s] %s\n' "$(date -u '+%Y-%m-%d %H:%M:%S UTC')" "$*" | tee -a "$LOG_FILE"
}

# Prevent overlapping runs
exec 9>"$LOCK_FILE"
if ! flock -n 9; then
  log "Another bootstrap publish is already running; exiting."
  exit 0
fi

DAEMON_STOPPED=0
cleanup() {
  local rc=$?
  if [ "$DAEMON_STOPPED" -eq 1 ]; then
    log "Ensuring $SERVICE_NAME is restarted..."
    systemctl start "$SERVICE_NAME" || true
    DAEMON_STOPPED=0
  fi
  rm -rf "$STAGE_DIR" "$OUT_DIR/.${ARCHIVE_NAME}.tmp" "$OUT_DIR/.${SHA_NAME}.tmp"
  if [ "$rc" -ne 0 ]; then
    log "ERROR: Core bootstrap publish failed with exit code $rc."
  fi
}
trap cleanup EXIT

if [ ! -d "$DATADIR/txleveldb" ]; then
  log "ERROR: Datadir $DATADIR/txleveldb not found."
  exit 1
fi

mkdir -p "$OUT_DIR"
rm -rf "$STAGE_DIR"
mkdir -p "$STAGE_DIR"

log "Starting full Core bootstrap publish (datadir=$DATADIR, out=$OUT_DIR)"

# 1. Verify chain height >= MIN_HEIGHT before stopping, then cleanly stop daemon (NEVER kill -9)
MIN_HEIGHT="${XCCX_MIN_HEIGHT:-1989000}"
if systemctl is-active --quiet "$SERVICE_NAME"; then
  CUR_HEIGHT="$(su - xccx -c "/home/xccx/blockchaincoinxd -datadir=$DATADIR getblockcount" 2>/dev/null | tr -dc '0-9' || true)"
  if [ -z "$CUR_HEIGHT" ] || [ "$CUR_HEIGHT" -lt "$MIN_HEIGHT" ]; then
    log "ERROR: Refusing to publish bootstrap (live height=${CUR_HEIGHT:-unknown} < $MIN_HEIGHT)."
    exit 1
  fi
  log "Verified live height $CUR_HEIGHT >= $MIN_HEIGHT; stopping $SERVICE_NAME cleanly for consistent LevelDB snapshot..."
  systemctl stop "$SERVICE_NAME"
  DAEMON_STOPPED=1
  for _ in $(seq 1 120); do
    if ! pgrep -u xccx -f "[b]lockchaincoinxd" >/dev/null 2>&1; then
      break
    fi
    sleep 1
  done
  if pgrep -u xccx -f "[b]lockchaincoinxd" >/dev/null 2>&1; then
    log "ERROR: blockchaincoinxd did not exit cleanly within 120s; aborting without force-kill."
    exit 1
  fi
fi

# 2. Fast local copy of ONLY blk*.dat and txleveldb/ (excluding wallet.dat, conf, smsgDB, LOCK)
log "Copying blk*.dat and txleveldb/ to staging directory..."
shopt -s nullglob
BLK_FILES=("$DATADIR"/blk*.dat)
shopt -u nullglob
if [ "${#BLK_FILES[@]}" -eq 0 ]; then
  log "ERROR: No blk*.dat files found in $DATADIR."
  exit 1
fi
BLK1_BYTES="$(stat -c%s "$DATADIR/blk0001.dat" 2>/dev/null || echo 0)"
if [ "$BLK1_BYTES" -lt 500000000 ]; then
  log "ERROR: Refusing to publish bootstrap (blk0001.dat size ${BLK1_BYTES}B < 500MB)."
  exit 1
fi

cp -a "${BLK_FILES[@]}" "$STAGE_DIR/"
cp -a "$DATADIR/txleveldb" "$STAGE_DIR/txleveldb"
rm -f "$STAGE_DIR/txleveldb/LOCK"

# 3. Restart full Core daemon immediately so WebWaL stays online during gzip compression
if [ "$DAEMON_STOPPED" -eq 1 ]; then
  log "Restarting $SERVICE_NAME..."
  systemctl start "$SERVICE_NAME"
  DAEMON_STOPPED=0
fi

# 4. Compress staged full archival chain data with strict root-relative paths
TMP_TAR="$OUT_DIR/.${ARCHIVE_NAME}.tmp"
TMP_SHA="$OUT_DIR/.${SHA_NAME}.tmp"
log "Compressing ${#BLK_FILES[@]} block file(s) + txleveldb/ into $ARCHIVE_NAME..."
(
  cd "$STAGE_DIR"
  tar -czf "$TMP_TAR" blk*.dat txleveldb
)

# 5. Generate SHA-256 manifest in standard coreutils format
SHA_HEX="$(sha256sum "$TMP_TAR" | awk '{print $1}')"
printf '%s  %s\n' "$SHA_HEX" "$ARCHIVE_NAME" > "$TMP_SHA"
chmod 0644 "$TMP_TAR" "$TMP_SHA"

# 6. Atomic publish into live nginx /bootstrap/ directory
mv -f "$TMP_TAR" "$OUT_DIR/$ARCHIVE_NAME"
mv -f "$TMP_SHA" "$OUT_DIR/$SHA_NAME"

SIZE_HUMAN="$(du -h "$OUT_DIR/$ARCHIVE_NAME" | awk '{print $1}')"
log "Published $OUT_DIR/$ARCHIVE_NAME ($SIZE_HUMAN, sha256=${SHA_HEX:0:16}...)"
