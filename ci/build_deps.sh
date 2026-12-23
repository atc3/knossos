#!/bin/bash
# Build the three KNOSSOS dependencies that have no suitable Qt 5 package, PythonQt, QtKeychain
# and QuaZip, and install them into one prefix. Each is pinned to the commit KNOSSOS is built
# and released with. CI caches the result; locally it is what ~/knossos-deps holds.
#
#   ci/build_deps.sh [prefix]          (default: ~/knossos-deps)
#
# macOS: needs Homebrew's qt@5, python@3.12, cmake and ninja. Configure KNOSSOS with
# -DCMAKE_PREFIX_PATH="$(brew --prefix qt@5);<prefix>"; ci/package_macos_dmg.sh calls the
# prefix KNOSSOS_DEPS.
# Elsewhere: set QT_PREFIX and PYTHON_ROOT, e.g. both /usr on Ubuntu (see .github/workflows/ci.yml).
#
# Sources and build directories go to <prefix>/src, so a rerun only rebuilds what changed.
# CMAKE_BUILD_PARALLEL_LEVEL limits the jobs (default: every core).
set -euo pipefail
PREFIX=${1:-$HOME/knossos-deps}
QT=${QT_PREFIX:-$(brew --prefix qt@5)}
PYROOT=${PYTHON_ROOT:-$(brew --prefix python@3.12)}
SRC=$PREFIX/src
mkdir -p "$SRC"

fetch() {  # <dir> <repository> <commit>
    [ -d "$SRC/$1/.git" ] || git clone --quiet "$2" "$SRC/$1"
    git -C "$SRC/$1" cat-file -e "$3^{commit}" 2>/dev/null || git -C "$SRC/$1" fetch --quiet origin
    git -C "$SRC/$1" checkout --quiet --detach "$3"
}
build() {  # <dir> <cmake options...>
    local dir=$1
    shift
    cmake -G Ninja -S "$SRC/$dir" -B "$SRC/$dir-build" -DCMAKE_BUILD_TYPE=Release \
          -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_PREFIX_PATH="$QT" "$@"
    cmake --build "$SRC/$dir-build"
    cmake --install "$SRC/$dir-build"
}

# KNOSSOS's PythonQt fork, branch `new`; static, linked into the app
fetch PythonQt https://github.com/knossos-project/PythonQt.git 0f8a48776a6f93bf187c24e3061464e59a48bcde
build PythonQt -DBUILD_SHARED_LIBS=OFF -DCMAKE_CXX_FLAGS="-Wno-deprecated-declarations -Wno-register" \
      -DPython_FIND_STRATEGY=LOCATION -DPython_ROOT_DIR="$PYROOT"

# v0.14.0
fetch qtkeychain https://github.com/frankosterfeld/qtkeychain.git e63da2868465db18eb35a312b2635c26fdc46923
build qtkeychain -DBUILD_SHARED_LIBS=ON -DBUILD_WITH_QT6=OFF -DBUILD_TRANSLATIONS=OFF -DBUILD_TEST_APPLICATION=OFF

# master a little after v1.7.2 (its CMakeLists still says 1.7.2), the commit the releases use
fetch quazip https://github.com/stachenov/quazip.git 5afc8987daeffc2a7081af27aa829e3f0924596e
build quazip -DBUILD_SHARED_LIBS=ON -DQUAZIP_QT_MAJOR_VERSION=5 -DQUAZIP_ENABLE_TESTS=OFF -DQUAZIP_BUILD_TOOLS=OFF \
      -DQUAZIP_FETCH_LIBS=OFF
