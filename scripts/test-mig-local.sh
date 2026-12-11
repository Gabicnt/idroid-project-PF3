#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Host test for the MIG request hardening (kernel/mig.cpp, #19): parse()
# validates the NDR record and every descriptor against the end of the
# message, arg() never reads past the inline data, and serve() rejects a
# message shorter than its routine's minimum with MIG_BAD_ARGUMENTS before
# dispatch. Builds with the NDK for aarch64 and runs under
# qemu-aarch64-static (ipc.cpp has an aarch64 asm in the timer path, so it
# cannot build for the host x86_64). Since the V3/V8/V9/V10 fixes it also
# links the real kernel/iokit.cpp (plus path.cpp/darwin.cpp for the
# registry file and the Unix-socket path translation) against a synthetic
# registry, so the IOKit serve() path is exercised for real instead of
# through a stub.
set -e
cd "$(dirname "$0")/.."
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin 2>/dev/null | head -1)/clang++"
mkdir -p build/host
if [ -x "$CXX" ]; then
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    -Ikernel tests/host/migtest.cpp kernel/ipc.cpp kernel/shm.cpp kernel/mig.cpp \
    kernel/iokit.cpp kernel/path.cpp kernel/darwin.cpp -o build/host/migtest
elif [ -x build/host/migtest ]; then
  # The CI's arm64 runner has no NDK (it has none for arm64 Linux): the
  # build job compiles migtest and carries it in the android-arm64
  # artifact, and this runner just runs it (test.yml).
  echo "test-mig-local.sh: no NDK ($NDK); using build/host/migtest from the build job"
else
  echo "test-mig-local.sh: no NDK ($NDK) and no build/host/migtest" >&2; exit 1
fi
if command -v qemu-aarch64-static >/dev/null 2>&1; then
  qemu-aarch64-static build/host/migtest
else
  echo "built build/host/migtest (qemu-aarch64-static not found: not run here)"
fi
