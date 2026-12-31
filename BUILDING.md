# Building BlockChainCoinX (`XCCX`) from Source

This guide covers building the **BlockChainCoinX Core** 64-bit binaries (`blockchaincoinxd` and `blockchaincoinx-qt`) from source on **Linux (`x86_64`)** and cross-compiling standalone **Windows (`win64`)** executables using MXE.

> **Looking for the portable single-EXE browser-UI wallet (`PhoeniX`) or macOS `PhoeniX.app`?** Switch to the [`PhoeniX` branch](https://github.com/5erendipity/BlockChainCoinX/tree/PhoeniX) and see `phoenix/README.md`.

---

## 1. Required Dependency Versions

BlockChainCoinX Core is a legacy Bitcoin/NovaCoin-derived C++ codebase that requires specific library versions:

| Dependency | Required Version | Recommended Prefix | Notes |
| :--- | :--- | :--- | :--- |
| **OpenSSL** | **`1.0.2u`** | `/usr/local/openssl-1.0.2` | **Required.** OpenSSL 1.1+ / 3.x removed direct struct access used by this codebase. Install in an isolated prefix so your OS OpenSSL is untouched. |
| **Berkeley DB** | **`4.8.30.NC`** | `/usr/local/db-4.8` | Required for portable `wallet.dat` compatibility across Linux and Windows. |
| **Boost** | **`1.65.1`** | `/usr/local/boost-1.65` | Required components: `system`, `filesystem`, `program_options`, `thread`, `chrono`. |
| **LevelDB** | Bundled (`src/leveldb/`) | *(in-tree)* | Always compile the bundled LevelDB. Never link against system `libleveldb`. |
| **MiniUPnPc** | `1.9+` / `2.x` *(optional)* | System or MXE | Enabled with `USE_UPNP=1`, disabled with `USE_UPNP=-`. |
| **Qt** | **`5.15.x`** *(GUI only)* | System or static prefix | Only required for `blockchaincoinx-qt`. Static Qt 5.15 + static ICU produces a self-contained Linux binary. |

> `src/makefile.unix` defaults directly to `/usr/local/openssl-1.0.2`, `/usr/local/boost-1.65`, and `/usr/local/db-4.8`. You can override any path on the `make` command line (`OPENSSL_INCLUDE_PATH=...`, `BOOST_LIB_PATH=...`, etc.).

---

## 2. Linux (`x86_64`) Prerequisites (Ubuntu / Debian)

Install base build tools:

```bash
sudo apt-get update
sudo apt-get install -y build-essential git pkg-config autoconf libtool \
  zlib1g-dev libminiupnpc-dev wget curl
```

### Build Isolated Dependencies (One-Time Setup)

#### A. OpenSSL 1.0.2u → `/usr/local/openssl-1.0.2`

```bash
mkdir -p ~/src-deps && cd ~/src-deps
wget https://www.openssl.org/source/old/1.0.2/openssl-1.0.2u.tar.gz
tar xzf openssl-1.0.2u.tar.gz && cd openssl-1.0.2u
./config --prefix=/usr/local/openssl-1.0.2 --openssldir=/usr/local/openssl-1.0.2 no-shared -fPIC
make -j$(nproc)
sudo make install_sw
```

#### B. Berkeley DB 4.8.30.NC → `/usr/local/db-4.8`

```bash
cd ~/src-deps
wget https://download.oracle.com/berkeley-db/db-4.8.30.NC.tar.gz
tar xzf db-4.8.30.NC.tar.gz && cd db-4.8.30.NC
# Fix GCC 8+ __atomic_compare_exchange name collision:
sed -i 's/__atomic_compare_exchange/__atomic_compare_exchange_db/g' dbinc/atomic.h
cd build_unix
../dist/configure --prefix=/usr/local/db-4.8 --enable-cxx --disable-shared --with-pic
make -j$(nproc)
sudo make install
```

#### C. Boost 1.65.1 → `/usr/local/boost-1.65`

```bash
cd ~/src-deps
wget https://archives.boost.io/release/1.65.1/source/boost_1_65_1.tar.bz2
tar xjf boost_1_65_1.tar.bz2 && cd boost_1_65_1
./bootstrap.sh --prefix=/usr/local/boost-1.65 \
  --with-libraries=system,filesystem,program_options,thread,chrono
sudo ./b2 -j$(nproc) link=static runtime-link=shared threading=multi \
  cxxflags="-fPIC" install
```

---

## 3. Build Linux 64-Bit Daemon (`blockchaincoinxd`)

Clone the repository and compile:

```bash
git clone https://github.com/5erendipity/BlockChainCoinX.git
cd BlockChainCoinX

# Ensure no cross-compile env vars are active
unset CC CXX AR RANLIB

# 1. Build bundled LevelDB cleanly
cd src/leveldb
make clean
CC=gcc CXX=g++ AR=ar RANLIB=ranlib OPT="-O2 -DNDEBUG" make libleveldb.a libmemenv.a -j$(nproc)

# 2. Build static portable daemon (use USE_UPNP=- to build without UPnP)
cd ..
mkdir -p obj/zerocoin
make -f makefile.unix clean
make -f makefile.unix STATIC=1 USE_UPNP=1 LDFLAGS="-static-libgcc -static-libstdc++" -j$(nproc)

# 3. Strip and verify shared library dependencies
strip blockchaincoinxd
ldd blockchaincoinxd
```

Expected `ldd` output should list only standard OS libraries (`libc`, `libm`, `libpthread`, `libdl`, `libz`).

> **Tip:** On low-RAM servers or VMs (2–4 GB RAM), replace `-j$(nproc)` with `-j2` to avoid out-of-memory errors during C++ compilation. Never override `xCXXFLAGS` on the `make` command line; pass extra flags with `CXXFLAGS="..."` instead.

---

## 4. Build Linux 64-Bit Desktop Qt Wallet (`blockchaincoinx-qt`)

Install Qt 5 development packages (or point `QMAKE` at your own static Qt 5.15 installation):

```bash
sudo apt-get install -y qtbase5-dev qttools5-dev qttools5-dev-tools libqrencode-dev
```

Build from the repository root:

```bash
cd ~/BlockChainCoinX
qmake blockchaincoinx-qt.pro \
  RELEASE=1 \
  USE_UPNP=1 \
  USE_QRCODE=0 \
  OPENSSL_INCLUDE_PATH=/usr/local/openssl-1.0.2/include \
  OPENSSL_LIB_PATH=/usr/local/openssl-1.0.2/lib \
  BOOST_INCLUDE_PATH=/usr/local/boost-1.65/include \
  BOOST_LIB_PATH=/usr/local/boost-1.65/lib \
  BDB_INCLUDE_PATH=/usr/local/db-4.8/include \
  BDB_LIB_PATH=/usr/local/db-4.8/lib \
  BOOST_LIB_SUFFIX= \
  BDB_LIB_SUFFIX=

make -j$(nproc)
strip blockchaincoinx-qt
```

> **Static Linux Releases:** To build a fully portable `blockchaincoinx-qt` with zero runtime ICU or Qt library dependencies, compile Qt 5.15 statically alongside static `libicu{i18n,uc,data}.a` and invoke that static prefix's `qmake`.

---

## 5. Cross-Compile Windows 64-Bit Binaries from Linux (MXE)

Production Windows 64-bit binaries (`blockchaincoinxd.exe` and `blockchaincoinx-qt.exe`) are cross-compiled on Ubuntu `x86_64` using **MXE (`x86_64-w64-mingw32.static`)** and OpenSSL `1.0.2u`.

### MXE Toolchain Prerequisites

1. Build MXE for `x86_64-w64-mingw32.static` (e.g. in `$HOME/mxe`):
   ```bash
   git clone https://github.com/mxe/mxe.git ~/mxe
   cd ~/mxe
   make MXE_TARGETS='x86_64-w64-mingw32.static' qtbase qttools boost db miniupnpc
   ```
2. Cross-compile OpenSSL `1.0.2u` for `mingw64` into `$HOME/openssl10`:
   ```bash
   export PATH="$HOME/mxe/usr/bin:$PATH"
   cd ~/src-deps/openssl-1.0.2u
   make clean
   ./Configure mingw64 no-shared no-asm \
     --cross-compile-prefix=x86_64-w64-mingw32.static- \
     --prefix="$HOME/openssl10"
   make -j$(nproc)
   make install_sw
   ```

### A. Build Windows 64-Bit Daemon (`blockchaincoinxd.exe`)

```bash
export PATH="$HOME/mxe/usr/bin:$PATH"
export MXE_PREFIX="$HOME/mxe/usr/x86_64-w64-mingw32.static"
export OPENSSL10_PREFIX="$HOME/openssl10"

cd ~/BlockChainCoinX/src/leveldb
make clean
TARGET_OS=OS_WINDOWS_CROSSCOMPILE \
  CC=x86_64-w64-mingw32.static-gcc \
  CXX=x86_64-w64-mingw32.static-g++ \
  AR=x86_64-w64-mingw32.static-ar \
  RANLIB=x86_64-w64-mingw32.static-ranlib \
  OPT="-O2 -DNDEBUG" make libleveldb.a libmemenv.a -j$(nproc)

cd ..
rm -rf obj/* && mkdir -p obj/zerocoin
make -f makefile.mingw -j$(nproc) \
  CXX=x86_64-w64-mingw32.static-g++ \
  USE_UPNP=1 \
  OPENSSL10_PREFIX="$OPENSSL10_PREFIX" \
  MXE_PREFIX="$MXE_PREFIX" \
  DEBUGFLAGS="-DMINIUPNP_STATICLIB"

x86_64-w64-mingw32.static-strip blockchaincoinxd.exe
```

> **Important `makefile.mingw` notes:**
> - Always clear `obj/*` manually with `rm -rf obj/*` on Linux (`makefile.mingw`'s `clean` target uses Windows `del /Q`).
> - Passing `DEBUGFLAGS="-DMINIUPNP_STATICLIB"` drops `-g` (preventing MinGW PE/COFF section overflow) and ensures static MiniUPnPc linkage when `USE_UPNP=1`.

### B. Build Windows 64-Bit Desktop Qt Wallet (`blockchaincoinx-qt.exe`)

Ensure `src/leveldb/libleveldb.a` and `libmemenv.a` have been built for Windows (step A above), then from the repository root:

```bash
export PATH="$HOME/mxe/usr/bin:$PATH"
export MXE_PREFIX="$HOME/mxe/usr/x86_64-w64-mingw32.static"
export OPENSSL10_PREFIX="$HOME/openssl10"

cd ~/BlockChainCoinX
rm -rf build release Makefile Makefile.Debug Makefile.Release

"$MXE_PREFIX/qt5/bin/qmake" blockchaincoinx-qt.pro \
  RELEASE=1 \
  USE_UPNP=1 \
  USE_QRCODE=0 \
  "QMAKE_CXXFLAGS+=-I$OPENSSL10_PREFIX/include -std=gnu++11 -Wno-deprecated-copy" \
  OPENSSL_INCLUDE_PATH="$OPENSSL10_PREFIX/include" \
  OPENSSL_LIB_PATH="$OPENSSL10_PREFIX/lib" \
  BOOST_INCLUDE_PATH="$MXE_PREFIX/include" \
  BOOST_LIB_PATH="$MXE_PREFIX/lib" \
  BOOST_LIB_SUFFIX=-mt-x64 \
  BOOST_THREAD_LIB_SUFFIX=-mt-x64 \
  BDB_INCLUDE_PATH="$MXE_PREFIX/include" \
  BDB_LIB_PATH="$MXE_PREFIX/lib" \
  BDB_LIB_SUFFIX= \
  MINIUPNPC_INCLUDE_PATH="$MXE_PREFIX/include" \
  MINIUPNPC_LIB_PATH="$MXE_PREFIX/lib"

# Remove 32-bit-only flag, header-only boost_system on newer MXE Boost, and link static OpenSSL 1.0.2u + crypt32
sed -i 's/-Wl,--large-address-aware//g' Makefile.Release
sed -i 's/-lboost_system[^ ]*//g' Makefile.Release
sed -i "s|-lssl -lcrypto|$OPENSSL10_PREFIX/lib/libssl.a $OPENSSL10_PREFIX/lib/libcrypto.a -lcrypt32|g" Makefile.Release

make -f Makefile.Release -j$(nproc)
x86_64-w64-mingw32.static-strip release/blockchaincoinx-qt.exe
```

Verify that the Windows binaries depend strictly on standard Windows OS DLLs:

```bash
x86_64-w64-mingw32.static-objdump -p release/blockchaincoinx-qt.exe | grep "DLL Name:"
x86_64-w64-mingw32.static-objdump -p src/blockchaincoinxd.exe | grep "DLL Name:"
```

---

## 6. Common Build & Runtime Pitfalls

- **Switching between Linux and Windows builds in one tree:** Always rebuild `src/leveldb/` (`make clean`) and wipe `src/obj/*` + `build/` before switching targets, or you will hit ELF/COFF object format errors.
- **Data Directories:**
  - Linux: `~/.blockchaincoinx/`
  - Windows: `%APPDATA%\blockchaincoinx\`
- **Network Ports:** Default mainnet P2P port is **`33090`** and JSON-RPC port is **`33100`**. Always keep RPC bound to `127.0.0.1` on public servers.
- **Graceful Shutdown Only:** Never use `kill -9` on a running daemon — use `./blockchaincoinxd stop` or `systemctl stop` so LevelDB and `wallet.dat` flush cleanly.
- **Optional Fast Sync (`bootstrap.dat`):** Place a downloaded `bootstrap.dat` (from [GitHub Releases](https://github.com/5erendipity/BlockChainCoinX/releases)) into your data directory before starting the wallet; the client imports blocks automatically and renames it to `bootstrap.dat.old` when finished.
- **LevelDB Compatibility:** Never inspect or modify `txleveldb/` with external system LevelDB tools (`plyvel` / newer `libleveldb`), as format mismatches will force a chain wipe on next startup.
