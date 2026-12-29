#!/bin/bash
# macOS on AppVeyor (.appveyor.yml): Intel, Homebrew in /usr/local. Not run by this fork's CI and
# untested since the move to Qt 6; this fork's releases are made with ci/package_macos_dmg.sh,
# which this follows.
set -euxo pipefail

QT=$(brew --prefix qtbase)
DEPS=$HOME/knossos-deps
time "${APPVEYOR_BUILD_FOLDER}/ci/build_deps.sh" "$DEPS"

cd ${APPVEYOR_BUILD_FOLDER} && cd ..
# Build KNOSSOS
mkdir knossos-build && cd knossos-build
time cmake -G Ninja ../knossos -DCMAKE_PREFIX_PATH="$QT;$DEPS" -DKNOSSOS_CODESIGN_IDENTITY=
time ninja

# OS X housekeeping: Qt, then everything else it needs, recursively (OpenSSL for Qt's TLS plugin)
mv knossos.app KNOSSOS.app
time "$QT/bin/macdeployqt" KNOSSOS.app -libpath="$DEPS/lib"
BUNDLE_LIBPATH="$DEPS/lib:$(brew --prefix)/lib" python3 "${APPVEYOR_BUILD_FOLDER}/ci/macos_bundle_deps.py" KNOSSOS.app

# Deployment
time zip -rq ${APPVEYOR_BUILD_FOLDER}/macos.KNOSSOS.nightly.app.zip KNOSSOS.app
cp -v ${APPVEYOR_BUILD_FOLDER}/macos.KNOSSOS.nightly.app.zip ${APPVEYOR_BUILD_FOLDER}/macos.${APPVEYOR_REPO_BRANCH2}-KNOSSOS.nightly.app.zip
