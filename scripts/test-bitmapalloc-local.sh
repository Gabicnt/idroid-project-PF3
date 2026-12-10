#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Host test for kernel/bitmap_alloc.h (lock-free VM bitmap allocation).
# Runs the test on the build machine with the system compiler (x86_64);
# the aarch64/NEON path is proven by the NDK build below, not by execution
# (there is no qemu-aarch64-static here). Same pattern as test-tile-local.sh.
set -e
cd "$(dirname "$0")/.."
mkdir -p build/host
g++ -std=gnu++20 -O2 -Wall -Wextra tests/host/bitmapalloctest.cpp -o build/host/bitmapalloctest -lpthread
./build/host/bitmapalloctest
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin | head -1)/clang++"
"$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
  tests/host/bitmapalloctest.cpp -o build/host/bitmapalloctest-aarch64
echo "bitmapalloctest-aarch64 built (compiles for the target; not run here: no qemu-aarch64-static)"
