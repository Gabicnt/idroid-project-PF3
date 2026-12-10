#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the ringtest (gpu/host/ringtest.cpp) with the host g++ and runs it
# here — same command as the header comment of ringtest.cpp. It proves the
# control completion ring's broken records reset the ring instead of aborting
# the host, and a burst of them kills only the GPU session (#20); it says
# nothing about the device — that only happens on the POCO F3.
set -e
cd "$(dirname "$0")/.."
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
mkdir -p build/host
g++ -std=c++17 -O2 -g -Wall -Wextra -Wno-unused-parameter \
  -I work/src/reims-vgpu/crates/reims-vgpu-c/include \
  -I work/src/reims-vgpu/crates/reims-vgpu-graphics/include \
  -I work/src/reims-vgpu/guest/kext/src -I kernel -I gpu/host \
  -idirafter "$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include" \
  gpu/host/ringtest.cpp -o build/host/ringtest -lpthread -ldl
./build/host/ringtest
