#!/bin/bash
# Build the two KNOSSOS dependencies that have no suitable Qt 6 package, QtKeychain and QuaZip,
# and install them into one prefix. Each is pinned to the commit KNOSSOS is built and released
# with. CI caches the result; locally it is what ~/knossos-deps holds.
#
#   ci/build_deps.sh [prefix]          (default: ~/knossos-deps)
#
# macOS: needs Homebrew's qtbase, cmake and ninja. Configure KNOSSOS with
# -DCMAKE_PREFIX_PATH="$(brew --prefix qtbase);<prefix>"; ci/package_macos_dmg.sh calls the
# prefix KNOSSOS_DEPS.
# Elsewhere: set QT_PREFIX, e.g. /usr on Ubuntu (see .github/workflows/ci.yml).
# Windows (MSYS2): ci/build_windows.sh runs this with BUILD_SHARED_LIBS=OFF against the static Qt.
#
# PythonQt is not built: KNOSSOS's PythonQt fork is Qt 5 only, so a Qt 6 KNOSSOS is built
# with KNOSSOS_PYTHON=OFF until there is a Qt 6 PythonQt to build it against.
#
# Sources and build directories go to <prefix>/src, so a rerun only rebuilds what changed.
# CMAKE_BUILD_PARALLEL_LEVEL limits the jobs (default: every core).
set -euo pipefail
PREFIX=${1:-$HOME/knossos-deps}
QT=${QT_PREFIX:-$(brew --prefix qtbase)}
SHARED=${BUILD_SHARED_LIBS:-ON}  # OFF for a static KNOSSOS
SRC=$PREFIX/src
mkdir -p "$SRC"

fetch() {  # <dir> <repository> <commit>
    [ -d "$SRC/$1/.git" ] || git clone --quiet "$2" "$SRC/$1"
    git -C "$SRC/$1" cat-file -e "$3^{commit}" 2>/dev/null || git -C "$SRC/$1" fetch --quiet origin
    git -C "$SRC/$1" checkout --quiet --force --detach "$3"  # --force: drops the patch below, reapplied after
}
build() {  # <dir> <cmake options...>
    local dir=$1
    shift
    cmake -G Ninja -S "$SRC/$dir" -B "$SRC/$dir-build" -DCMAKE_BUILD_TYPE=Release \
          -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_PREFIX_PATH="$QT" "$@"
    cmake --build "$SRC/$dir-build"
    cmake --install "$SRC/$dir-build"
}

# v0.14.0
fetch qtkeychain https://github.com/frankosterfeld/qtkeychain.git e63da2868465db18eb35a312b2635c26fdc46923
build qtkeychain -DBUILD_SHARED_LIBS="$SHARED" -DBUILD_WITH_QT6=ON -DBUILD_TRANSLATIONS=OFF -DBUILD_TEST_APPLICATION=OFF

# master a little after v1.7.2 (its CMakeLists still says 1.7.2), the commit the releases use.
# Without QTextCodec, so it needs no Qt5Compat: KNOSSOS sets UTF-8 for names in a zip itself
# (main.cpp). QuaZip's package config asks for Core5Compat regardless, even when built without
# it, so that line is cut down to Core before configuring.
fetch quazip https://github.com/stachenov/quazip.git 5afc8987daeffc2a7081af27aa829e3f0924596e
sed -i.orig 's/find_dependency(Qt6 REQUIRED COMPONENTS Core Core5Compat)/find_dependency(Qt6 REQUIRED COMPONENTS Core)/' \
    "$SRC/quazip/quazip/QuaZipConfig.cmake.in"
grep -q "find_dependency(Qt6 REQUIRED COMPONENTS Core)" "$SRC/quazip/quazip/QuaZipConfig.cmake.in"
build quazip -DBUILD_SHARED_LIBS="$SHARED" -DQUAZIP_QT_MAJOR_VERSION=6 -DQUAZIP_ENABLE_QTEXTCODEC=OFF \
      -DQUAZIP_ENABLE_TESTS=OFF -DQUAZIP_BUILD_TOOLS=OFF -DQUAZIP_FETCH_LIBS=OFF
