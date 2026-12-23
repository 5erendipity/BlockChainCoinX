#!/usr/bin/env bash
set -euo pipefail

REPO_DIR="$HOME/BlockChainCoinX"
RELEASE_DIR="$HOME/releases"
MXE_PREFIX="$HOME/mxe/usr/x86_64-w64-mingw32.static"
OPENSSL10_WIN="$HOME/openssl10"
[ -d "$HOME/openssl10-win64" ] && OPENSSL10_WIN="$HOME/openssl10-win64"

mkdir -p "$RELEASE_DIR"

echo "=== [1/5] Patching src/smessage.cpp for first-launch SMSG startup address ==="
python3 - << 'PYEOF'
import os

path = os.path.expanduser("~/BlockChainCoinX/src/smessage.cpp")
with open(path, "r") as f:
    src = f.read()

marker = "pwalletMain->vchDefaultKey.IsValid()"
if marker in src:
    print("smessage.cpp already patched, skipping.")
else:
    old_func = '''int SecureMsgAddWalletAddresses()
{
    if (fDebugSmsg)
        printf("SecureMsgAddWalletAddresses()\\n");
    
    uint32_t nAdded = 0;
    BOOST_FOREACH(const PAIRTYPE(CTxDestination, std::string)& entry, pwalletMain->mapAddressBook)'''

    new_func = '''int SecureMsgAddWalletAddresses()
{
    if (fDebugSmsg)
        printf("SecureMsgAddWalletAddresses()\\n");
    
    uint32_t nAdded = 0;

    if (pwalletMain && pwalletMain->vchDefaultKey.IsValid())
    {
        CBitcoinAddress defAddress(pwalletMain->vchDefaultKey.GetID());
        if (defAddress.IsValid())
        {
            std::string address = defAddress.ToString();
            bool fExists = false;
            for (std::vector<SecMsgAddress>::iterator it = smsgAddresses.begin(); it != smsgAddresses.end(); ++it)
            {
                if (address == it->sAddress)
                {
                    fExists = true;
                    break;
                }
            }
            if (!fExists)
            {
                smsgAddresses.push_back(SecMsgAddress(address, true, true));
                nAdded++;
            }
        }
    }

    BOOST_FOREACH(const PAIRTYPE(CTxDestination, std::string)& entry, pwalletMain->mapAddressBook)'''

    assert old_func in src, "Could not find SecureMsgAddWalletAddresses header"
    src = src.replace(old_func, new_func, 1)

    old_end = '''    if (fDebugSmsg)
        printf("Added %u addresses to whitelist.\\n", nAdded);
    
    return 0;
};'''

    new_end = '''    if (nAdded > 0)
        SecureMsgWriteIni();

    if (fDebugSmsg)
        printf("Added %u addresses to whitelist.\\n", nAdded);
    
    return 0;
};'''

    assert old_end in src, "Could not find SecureMsgAddWalletAddresses footer"
    src = src.replace(old_end, new_end, 1)

    old_changed = '''            case CT_NEW:
                smsgAddresses.push_back(SecMsgAddress(sAddress, smsgOptions.fNewAddressRecv, smsgOptions.fNewAddressAnon));
                break;'''

    new_changed = '''            case CT_NEW:
                smsgAddresses.push_back(SecMsgAddress(sAddress, smsgOptions.fNewAddressRecv, smsgOptions.fNewAddressAnon));
                SecureMsgWriteIni();
                break;'''

    assert old_changed in src, "Could not find CT_NEW case in SecureMsgWalletKeyChanged"
    src = src.replace(old_changed, new_changed, 1)

    with open(path, "w") as f:
        f.write(src)
    print("Successfully patched smessage.cpp!")
PYEOF

echo "=== [2/5] Building LevelDB + Static Linux Daemon (blockchaincoinxd) ==="
unset CC CXX AR RANLIB
cd "$REPO_DIR/src/leveldb"
make clean || true
CC=gcc CXX=g++ AR=ar RANLIB=ranlib OPT="-O2 -DNDEBUG" make libleveldb.a libmemenv.a -j"$(nproc)"

cd "$REPO_DIR/src"
mkdir -p obj/zerocoin
make -f makefile.unix clean || true
make -f makefile.unix STATIC=1 USE_UPNP=1 LDFLAGS="-static-libgcc -static-libstdc++" -j"$(nproc)"
strip blockchaincoinxd
cp -f blockchaincoinxd "$RELEASE_DIR/blockchaincoinxd"

echo "=== [3/5] Building Static Linux Qt GUI (blockchaincoinx-qt) ==="
mkdir -p "$REPO_DIR/build-linux-qt-static"
cd "$REPO_DIR/build-linux-qt-static"
"$HOME/qt5-linux-static/bin/qmake" -o Makefile "$REPO_DIR/blockchaincoinx-qt.pro" \
    USE_UPNP=- USE_QRCODE=0 USE_DBUS=0 \
    OPENSSL_INCLUDE_PATH=/usr/include OPENSSL_LIB_PATH=/usr/lib/x86_64-linux-gnu \
    BOOST_INCLUDE_PATH=/usr/include BOOST_LIB_PATH=/usr/lib/x86_64-linux-gnu \
    BOOST_LIB_SUFFIX= BOOST_THREAD_LIB_SUFFIX= \
    BDB_INCLUDE_PATH=/usr/include BDB_LIB_PATH=/usr/lib/x86_64-linux-gnu BDB_LIB_SUFFIX= \
    QMAKE_LRELEASE="$HOME/qt5-linux-static/bin/lrelease"
make -j"$(nproc)"
strip blockchaincoinx-qt
cp -f blockchaincoinx-qt "$RELEASE_DIR/blockchaincoinx-qt"

echo "=== [4/5] Building LevelDB + Static Windows Daemon (blockchaincoinxd.exe) ==="
export PATH="$HOME/mxe/usr/bin:$PATH"
cd "$REPO_DIR/src/leveldb"
make clean || true
TARGET_OS=NATIVE_WINDOWS \
CC=x86_64-w64-mingw32.static-gcc \
CXX=x86_64-w64-mingw32.static-g++ \
AR=x86_64-w64-mingw32.static-ar \
RANLIB=x86_64-w64-mingw32.static-ranlib \
OPT="-O2 -DNDEBUG" make libleveldb.a libmemenv.a -j"$(nproc)"

cd "$REPO_DIR/src"
rm -rf obj/*
mkdir -p obj/zerocoin
make -f makefile.mingw \
    CC=x86_64-w64-mingw32.static-gcc \
    CXX=x86_64-w64-mingw32.static-g++ \
    AR=x86_64-w64-mingw32.static-ar \
    RANLIB=x86_64-w64-mingw32.static-ranlib \
    WINDRES=x86_64-w64-mingw32.static-windres \
    MXE_PREFIX="$MXE_PREFIX" \
    OPENSSL10_PREFIX="$OPENSSL10_WIN" \
    DEBUGFLAGS="-DMINIUPNP_STATICLIB" USE_UPNP=1 -j"$(nproc)"
x86_64-w64-mingw32.static-strip blockchaincoinxd.exe
cp -f blockchaincoinxd.exe "$RELEASE_DIR/blockchaincoinxd.exe"

echo "=== [5/5] Building Static Windows Qt GUI (blockchaincoinx-qt.exe) ==="
cd "$REPO_DIR"
"$MXE_PREFIX/qt5/bin/qmake" -o Makefile "$REPO_DIR/blockchaincoinx-qt.pro" \
    BOOST_INCLUDE_PATH="$MXE_PREFIX/include" \
    BOOST_LIB_PATH="$MXE_PREFIX/lib" \
    BOOST_LIB_SUFFIX=-mt-x64 \
    BOOST_THREAD_LIB_SUFFIX=-mt-x64 \
    BDB_INCLUDE_PATH="$MXE_PREFIX/include" \
    BDB_LIB_PATH="$MXE_PREFIX/lib" \
    BDB_LIB_SUFFIX= \
    OPENSSL_INCLUDE_PATH="$OPENSSL10_WIN/include" \
    OPENSSL_LIB_PATH="$OPENSSL10_WIN/lib" \
    MINIUPNPC_INCLUDE_PATH="$MXE_PREFIX/include" \
    MINIUPNPC_LIB_PATH="$MXE_PREFIX/lib" \
    QRENCODE_INCLUDE_PATH="$MXE_PREFIX/include" \
    QRENCODE_LIB_PATH="$MXE_PREFIX/lib" \
    QMAKE_LRELEASE="$MXE_PREFIX/qt5/bin/lrelease" \
    "QMAKE_CXXFLAGS+=-I$OPENSSL10_WIN/include -std=gnu++11 -fpermissive" \
    "QMAKE_CFLAGS+=-I$OPENSSL10_WIN/include" \
    MINGW_THREAD_BUGFIX=0 USE_QRCODE=0 USE_UPNP=1
sed -i 's/-Wl,--large-address-aware//g; s/--large-address-aware//g; s/-lboost_system[^ ]*//g; s/-lboost_\([a-z_]*\)-mt\([^-]\|$\)/-lboost_\1-mt-x64\2/g' "$REPO_DIR/Makefile.Release"
sed -i "s|^LIBS          = |LIBS          = -L$OPENSSL10_WIN/lib |g" "$REPO_DIR/Makefile.Release"
sed -i "s|-lssl -lcrypto|$OPENSSL10_WIN/lib/libssl.a $OPENSSL10_WIN/lib/libcrypto.a -lcrypt32|g" "$REPO_DIR/Makefile.Release"
make -f Makefile.Release -j"$(nproc)"
x86_64-w64-mingw32.static-strip "$REPO_DIR/release/blockchaincoinx-qt.exe"
cp -f "$REPO_DIR/release/blockchaincoinx-qt.exe" "$RELEASE_DIR/blockchaincoinx-qt.exe"

echo "=== ALL 4 EXECUTABLES BUILT & COPIED TO $RELEASE_DIR ==="
ls -lh "$RELEASE_DIR"
