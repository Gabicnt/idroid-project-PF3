#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Host test for the Mach IPC copyin hardening (kernel/ipc.cpp, #18): every
# descriptor is bounds-checked against the end of the message, OOL addresses
# and sizes are validated against the guest range with caps, and arena
# exhaustion fails the send with MACH_SEND_NO_BUFFER. Builds with the NDK
# for aarch64 and runs under qemu-aarch64-static (ipc.cpp has an aarch64 asm
# in the timer path, so it cannot build for the host x86_64).
set -e
cd "$(dirname "$0")/.."
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin | head -1)/clang++"
mkdir -p build/host
"$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
  -Ikernel tests/host/ipcmsgtest.cpp kernel/ipc.cpp kernel/shm.cpp kernel/mig.cpp -o build/host/ipcmsgtest
if command -v qemu-aarch64-static >/dev/null 2>&1; then
  qemu-aarch64-static build/host/ipcmsgtest
else
  echo "built build/host/ipcmsgtest (qemu-aarch64-static not found: not run here)"
fi
