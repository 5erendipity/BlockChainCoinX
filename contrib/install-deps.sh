#!/usr/bin/env bash
# BlockChainCoinX (XCCX) — Verified Isolated Dependency Installer (Linux x86_64)
#
# Downloads unmodified upstream source tarballs from official upstream hosts first,
# falling back to the project's GitHub Releases `deps-mirror` tag only if an upstream
# mirror is unreachable. Every tarball is verified against its official upstream
# SHA-256 checksum before extraction or compilation.
#
# SECURITY NOTE:
#   OpenSSL 1.0.2u is End-of-Life (EOL) and is compiled ONLY into an isolated static
#   prefix (/usr/local/openssl-1.0.2) for legacy BlockChainCoinX source builds.
#   Never install it over your host OS system OpenSSL.
#
# Usage:
#   ./contrib/install-deps.sh                  # Download, verify, and build into /usr/local/*
#   ./contrib/install-deps.sh --download-only  # Download & SHA-256 verify tarballs only
#   ./contrib/install-deps.sh --jobs 2         # Limit parallel compile jobs (good for 2-4 GB RAM)

set -euo pipefail

SRC_DIR="${XCCX_DEPS_SRC:-$HOME/src-deps}"
OPENSSL_PREFIX="${OPENSSL_PREFIX:-/usr/local/openssl-1.0.2}"
BDB_PREFIX="${BDB_PREFIX:-/usr/local/db-4.8}"
BOOST_PREFIX="${BOOST_PREFIX:-/usr/local/boost-1.65}"
MIRROR_BASE="${XCCX_DEPS_MIRROR:-https://github.com/5erendipity/BlockChainCoinX/releases/download/deps-mirror}"

DOWNLOAD_ONLY=0
JOBS="$(nproc 2>/dev/null || echo 2)"

while [ $# -gt 0 ]; do
  case "$1" in
    --download-only)
      DOWNLOAD_ONLY=1
      shift
      ;;
    --jobs|-j)
      JOBS="${2:-2}"
      shift 2
      ;;
    -h|--help)
      sed -n '2,18p' "$0" | sed 's/^# \{0,1\}//'
      exit 0
      ;;
    *)
      echo "Unknown option: $1" >&2
      exit 1
      ;;
  esac
done

# Official upstream tarballs + verified upstream SHA-256 checksums
OPENSSL_FILE="openssl-1.0.2u.tar.gz"
OPENSSL_URL="https://www.openssl.org/source/old/1.0.2/${OPENSSL_FILE}"
OPENSSL_SHA256="ecd0c6ffb493dd06707d38b14bb4d8c2288bb7033735606569d8f90f89669d16"

BDB_FILE="db-4.8.30.NC.tar.gz"
BDB_URL="https://download.oracle.com/berkeley-db/${BDB_FILE}"
BDB_SHA256="12edc0df75bf9abd7f82f821795bcee50f42cb2e5f76a6a281b85732798364ef"

BOOST_FILE="boost_1_65_1.tar.bz2"
BOOST_URL="https://archives.boost.io/release/1.65.1/source/${BOOST_FILE}"
BOOST_SHA256="9807a5d16566c57fd74fb522764e0b134a8bbe6b6e8967b83afefd30dcd3be81"

verify_sha256() {
  local file="$1"
  local expected="$2"
  local actual
  actual="$(sha256sum "$file" | awk '{print $1}')"
  if [ "$actual" != "$expected" ]; then
    echo "ERROR: SHA-256 mismatch for $file!" >&2
    echo "  Expected: $expected" >&2
    echo "  Actual:   $actual" >&2
    return 1
  fi
}

fetch_and_verify() {
  local file="$1"
  local upstream_url="$2"
  local expected_sha="$3"
  local target="${SRC_DIR}/${file}"
  local mirror_url="${MIRROR_BASE}/${file}"

  mkdir -p "$SRC_DIR"
  if [ -f "$target" ]; then
    if verify_sha256 "$target" "$expected_sha" 2>/dev/null; then
      echo "[OK] Already present and verified: $target"
      return 0
    fi
    echo "[WARN] Existing $target failed SHA-256 check; re-downloading..."
    rm -f "$target"
  fi

  echo "[FETCH] Downloading $file from official upstream..."
  if ! curl -fSL --retry 3 --connect-timeout 20 -o "${target}.tmp" "$upstream_url"; then
    echo "[WARN] Official upstream failed for $file; trying fallback mirror ($mirror_url)..."
    curl -fSL --retry 3 --connect-timeout 20 -o "${target}.tmp" "$mirror_url"
  fi

  verify_sha256 "${target}.tmp" "$expected_sha"
  mv -f "${target}.tmp" "$target"
  echo "[OK] Verified SHA-256 for $file ($expected_sha)"
}

echo "=== BlockChainCoinX Isolated Dependency Setup ==="
echo "Source cache:    $SRC_DIR"
echo "Compile jobs:    $JOBS"
echo "OpenSSL prefix:  $OPENSSL_PREFIX (EOL 1.0.2u — isolated static build only)"
echo "BDB prefix:      $BDB_PREFIX"
echo "Boost prefix:    $BOOST_PREFIX"
echo ""

fetch_and_verify "$OPENSSL_FILE" "$OPENSSL_URL" "$OPENSSL_SHA256"
fetch_and_verify "$BDB_FILE"     "$BDB_URL"     "$BDB_SHA256"
fetch_and_verify "$BOOST_FILE"   "$BOOST_URL"   "$BOOST_SHA256"

if [ "$DOWNLOAD_ONLY" -eq 1 ]; then
  cat <<EOF > "${SRC_DIR}/DEPS_SHA256SUMS.txt"
${OPENSSL_SHA256}  ${OPENSSL_FILE}
${BDB_SHA256}  ${BDB_FILE}
${BOOST_SHA256}  ${BOOST_FILE}
EOF
  echo ""
  echo "All 3 unmodified upstream tarballs verified in: $SRC_DIR"
  cat "${SRC_DIR}/DEPS_SHA256SUMS.txt"
  exit 0
fi

SUDO=""
if [ "$(id -u)" -ne 0 ]; then
  SUDO="sudo"
fi

# 1. OpenSSL 1.0.2u (static, isolated prefix)
if [ -f "${OPENSSL_PREFIX}/lib/libssl.a" ] && [ -f "${OPENSSL_PREFIX}/lib/libcrypto.a" ]; then
  echo "[SKIP] OpenSSL 1.0.2u already installed in $OPENSSL_PREFIX"
else
  echo "[BUILD] OpenSSL 1.0.2u -> $OPENSSL_PREFIX"
  rm -rf "${SRC_DIR}/openssl-1.0.2u"
  tar -xzf "${SRC_DIR}/${OPENSSL_FILE}" -C "$SRC_DIR"
  (
    cd "${SRC_DIR}/openssl-1.0.2u"
    ./config --prefix="$OPENSSL_PREFIX" --openssldir="$OPENSSL_PREFIX" no-shared -fPIC
    make -j"$JOBS"
    $SUDO make install_sw
  )
fi

# 2. Berkeley DB 4.8.30.NC (static, GCC 8+ atomic.h collision fix)
if [ -f "${BDB_PREFIX}/lib/libdb_cxx.a" ]; then
  echo "[SKIP] Berkeley DB 4.8.30.NC already installed in $BDB_PREFIX"
else
  echo "[BUILD] Berkeley DB 4.8.30.NC -> $BDB_PREFIX"
  rm -rf "${SRC_DIR}/db-4.8.30.NC"
  tar -xzf "${SRC_DIR}/${BDB_FILE}" -C "$SRC_DIR"
  (
    cd "${SRC_DIR}/db-4.8.30.NC"
    sed -i 's/__atomic_compare_exchange/__atomic_compare_exchange_db/g' dbinc/atomic.h
    cd build_unix
    ../dist/configure --prefix="$BDB_PREFIX" --enable-cxx --disable-shared --with-pic
    make -j"$JOBS"
    $SUDO make install
  )
fi

# 3. Boost 1.65.1 (static, required components only)
if [ -f "${BOOST_PREFIX}/lib/libboost_filesystem.a" ] && [ -f "${BOOST_PREFIX}/lib/libboost_thread.a" ]; then
  echo "[SKIP] Boost 1.65.1 already installed in $BOOST_PREFIX"
else
  echo "[BUILD] Boost 1.65.1 -> $BOOST_PREFIX"
  rm -rf "${SRC_DIR}/boost_1_65_1"
  tar -xjf "${SRC_DIR}/${BOOST_FILE}" -C "$SRC_DIR"
  (
    cd "${SRC_DIR}/boost_1_65_1"
    ./bootstrap.sh --prefix="$BOOST_PREFIX" \
      --with-libraries=system,filesystem,program_options,thread,chrono
    $SUDO ./b2 -j"$JOBS" link=static runtime-link=shared threading=multi \
      cxxflags="-fPIC" install
  )
fi

echo ""
echo "=== All isolated dependencies installed cleanly ==="
echo "  OpenSSL: $OPENSSL_PREFIX"
echo "  BDB:     $BDB_PREFIX"
echo "  Boost:   $BOOST_PREFIX"
echo "Next: see BUILDING.md Section 3 to build blockchaincoinxd."
