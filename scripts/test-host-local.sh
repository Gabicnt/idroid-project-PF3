#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the host-side test (tests/host/locktest.cpp) with the NDK and runs it
# here, under qemu-aarch64-static, instead of on the device. scripts/test-host.sh
# does the same build (same compiler, flags and sources) and pushes the binary to
# the phone with adb; this one runs the same binary under user-mode emulation on
# the build machine's kernel. That proves the test logic and the shm::Lock
# algorithm on Linux; it says nothing about the Xiaomi 4.19 kernel — the device
# run is still the validation that counts.
set -e
cd "$(dirname "$0")/.."
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin | head -1)/clang++"
mkdir -p build/host
"$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
  tests/host/locktest.cpp kernel/shm.cpp -o build/host/locktest
if command -v qemu-aarch64-static >/dev/null 2>&1; then
  qemu-aarch64-static build/host/locktest
else
  echo "built build/host/locktest (qemu-aarch64-static not found: not run here)"
fi
