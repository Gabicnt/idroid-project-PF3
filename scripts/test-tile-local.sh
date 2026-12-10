#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Host test for kernel/tile.h (tile damage for the software display path).
# Runs the test on the build machine with the system compiler (x86_64, scalar
# path) — there is no qemu-aarch64-static here, so the aarch64/NEON path is
# proven by the NDK build below, not by execution. Same build as the ikernel
# itself (scripts/build.sh) proves the NEON code compiles for the target.
set -e
cd "$(dirname "$0")/.."
mkdir -p build/host
g++ -std=gnu++20 -O2 -Wall -Wextra tests/host/tiletest.cpp -o build/host/tiletest
./build/host/tiletest
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin | head -1)/clang++"
"$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
  tests/host/tiletest.cpp -o build/host/tiletest-aarch64
echo "tiletest-aarch64 built (NEON path compiles; not run here: no qemu-aarch64-static)"
