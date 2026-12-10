#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Host test for the MIG request hardening (kernel/mig.cpp, #19): parse()
# validates the NDR record and every descriptor against the end of the
# message, arg() never reads past the inline data, and serve() rejects a
# message shorter than its routine's minimum with MIG_BAD_ARGUMENTS before
# dispatch. Builds with the NDK for aarch64 and runs under
# qemu-aarch64-static (ipc.cpp has an aarch64 asm in the timer path, so it
# cannot build for the host x86_64).
set -e
cd "$(dirname "$0")/.."
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin | head -1)/clang++"
mkdir -p build/host
"$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
  -Ikernel tests/host/migtest.cpp kernel/ipc.cpp kernel/shm.cpp kernel/mig.cpp -o build/host/migtest
if command -v qemu-aarch64-static >/dev/null 2>&1; then
  qemu-aarch64-static build/host/migtest
else
  echo "built build/host/migtest (qemu-aarch64-static not found: not run here)"
fi
