#!/bin/bash
# Windows: a static KNOSSOS from MSYS2's MINGW64 and its static Qt 6, as AppVeyor runs it
# (.appveyor.yml). Not run by this fork's CI, which builds Linux and macOS only, and untested
# since the move to Qt 6; kept so that a Windows build stays possible.
set -euxo pipefail

# don’t, because slow and unnecessary
sed -i 's/CheckSpace/#CheckSpace/' /etc/pacman.conf
# no need wasting time updating msys and 32 bits
sed -i "s?#IgnorePkg   =?IgnorePkg   = $(pacman -Slq msys mingw32 | xargs pacman -Qq 2>/dev/null | tr '\n' ' ') ?" /etc/pacman.conf

time pacman --noconfirm --needed -Syuu git ${MINGW_PACKAGE_PREFIX}-{boost,bzip2,cmake,ninja,qt6-static,snappy,toml11,toolchain,zlib}

PROJECTPATH=$(cygpath ${APPVEYOR_BUILD_FOLDER})

# QtKeychain and QuaZip, static and against the static Qt: MSYS2 has neither as such a package.
# The same script and pinned commits as on Linux and macOS, so all platforms ship the same.
DEPS=$HOME/knossos-deps
time env QT_PREFIX="$MINGW_PREFIX/qt6-static" BUILD_SHARED_LIBS=OFF "$PROJECTPATH/ci/build_deps.sh" "$DEPS"

mkdir knossos-build
cd knossos-build
DEBUG_FLAGS=-DCMAKE_CXX_FLAGS="-g -fno-omit-frame-pointer"
# BUILD_SHARED_LIBS=OFF makes CMakeLists.txt look in $MINGW_PREFIX/qt6-static and prefer static libraries
time cmake -G Ninja -DBUILD_SHARED_LIBS=OFF -DCMAKE_BUILD_TYPE=RELEASE -DCMAKE_PREFIX_PATH="$DEPS" "${DEBUG_FLAGS}" ${PROJECTPATH}

# Build
time ninja

# Deploy
cp -v knossos.exe $PROJECTPATH/win.${APPVEYOR_REPO_BRANCH2}-KNOSSOS.nightly.exe
strip -v knossos.exe
mv -v knossos.exe $PROJECTPATH/win.KNOSSOS.nightly.exe
