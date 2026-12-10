#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the batchtest (gpu/host/batchtest.cpp) with the host g++ and runs it
# here — same command as the header comment of batchtest.cpp. It proves the
# socket batching (kBatch, #3) answers whole, in order, each call with its
# own result, and that a broken batch closes only its connection, never the
# host; it says nothing about the device — the bench on the POCO F3 is what
# measures the batching's speed.
set -e
cd "$(dirname "$0")/.."
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
mkdir -p build/host
g++ -std=c++17 -O2 -g -Wall -Wextra -Wno-unused-parameter \
  -I work/src/reims-vgpu/crates/reims-vgpu-c/include \
  -I work/src/reims-vgpu/crates/reims-vgpu-graphics/include \
  -I work/src/reims-vgpu/guest/kext/src -I kernel -I gpu/host \
  -idirafter "$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include" \
  gpu/host/batchtest.cpp -o build/host/batchtest -lpthread -ldl
./build/host/batchtest
