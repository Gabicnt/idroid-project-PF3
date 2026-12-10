#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Host test for the Darwin->Linux flag translations in kernel/darwin.cpp:
# msync flags (#15) and the O_SYNC mapping (#16). Runs the test on the build
# machine with the system compiler (x86_64); the aarch64 build proves the
# code compiles for the target.
set -e
cd "$(dirname "$0")/.."
mkdir -p build/host
g++ -std=gnu++20 -O2 -Wall -Wextra tests/host/flags_test.cpp \
  kernel/darwin.cpp kernel/path.cpp kernel/log.cpp -o build/host/flags_test
./build/host/flags_test
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin | head -1)/clang++"
"$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
  tests/host/flags_test.cpp kernel/darwin.cpp kernel/path.cpp kernel/log.cpp \
  -o build/host/flags_test-aarch64
echo "flags_test-aarch64 built (compiles for the target; not run here: no qemu-aarch64-static)"
