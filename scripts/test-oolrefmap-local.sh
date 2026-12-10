#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Host test for the Mach OOL-by-reference receive path (kernel/vm.cpp
# share_at, #9): the mremap duplicate-shm-area mechanism. Standalone (no
# kernel sources). Runs on the build machine with the system compiler
# (x86_64); the aarch64 build below proves the test compiles for the target.
set -e
cd "$(dirname "$0")/.."
mkdir -p build/host
g++ -std=gnu++20 -O2 -Wall -Wextra tests/host/oolrefmaptest.cpp -o build/host/oolrefmaptest
./build/host/oolrefmaptest
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin | head -1)/clang++"
"$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
  tests/host/oolrefmaptest.cpp -o build/host/oolrefmaptest-aarch64
echo "oolrefmaptest-aarch64 built (compiles for the target; not run here: no qemu-aarch64-static)"
