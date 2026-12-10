#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Host test for kernel/fsync_coalesce.h (#14): the per-file group commit and
# the fsync_fd helper. Runs the test on the build machine with the system
# compiler (x86_64) — fdatasync/fsync behave the same here as on the device
# kernel for the cases covered; the aarch64 build proves the code compiles
# for the target.
set -e
cd "$(dirname "$0")/.."
mkdir -p build/host
g++ -std=gnu++20 -O2 -Wall -Wextra -pthread tests/host/fsync_coalesce_test.cpp \
  -o build/host/fsync_coalesce_test
./build/host/fsync_coalesce_test
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin | head -1)/clang++"
"$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
  -pthread tests/host/fsync_coalesce_test.cpp -o build/host/fsync_coalesce_test-aarch64
echo "fsync_coalesce_test-aarch64 built (compiles for the target; not run here: no qemu-aarch64-static)"
