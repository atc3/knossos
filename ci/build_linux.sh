#!/bin/bash
set -euxo pipefail

time pacman -Sy archlinux-keyring --noconfirm
time pacman -Syu --noconfirm
sed -i 's/Required/Never/' /etc/pacman.conf
# Arch packages both QtKeychain and QuaZip for Qt 6; no PythonQt, as a Qt 6 KNOSSOS is built without Python.
# qt6-imageformats reads JPEG 2000 cubes; linuxdeploy's Qt plugin bundles it into the AppImage.
time pacman --noconfirm --needed -S qt6-base qt6-imageformats qtkeychain-qt6 quazip-qt6

cd ~
git config --global --add safe.directory /root/knossos

# run cmake and ninja
mkdir knossos-build
cd knossos-build
time cmake -G Ninja -DCMAKE_BUILD_TYPE=RELEASE ../knossos
time ninja

# create AppImage
time ../knossos/installer/create_appimage.sh

# Deploy
cp -v *.AppImage ../knossos/linux.KNOSSOS.nightly.AppImage
cp -v *.AppImage ../knossos/linux.${APPVEYOR_REPO_BRANCH2}-KNOSSOS.nightly.AppImage
