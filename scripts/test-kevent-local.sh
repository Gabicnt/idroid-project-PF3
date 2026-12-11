#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds and runs the V10 kevent host test (tests/host/kevent_test.cpp
# + kernel/kevent.cpp). Cross-compiles for aarch64 with the NDK and runs under
# qemu-aarch64-static; no phone or firmware needed.
#   scripts/test-kevent-local.sh
set -euo pipefail
cd "$(dirname "$0")/.."
T=build/host-test
mkdir -p "$T"
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/clang++"
"$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
  -I kernel tests/host/kevent_test.cpp kernel/kevent.cpp -o "$T/keventtest"
if command -v qemu-aarch64-static >/dev/null 2>&1; then
  # -cpu cortex-a53 — a core without MOPS, like the Kryo 585 and like
  # test-crashframes-local.sh. The default qemu CPU has MOPS, and Bionic's
  # memcpy then picks __memmove_aarch64_mops; a fault inside a MOPS copy
  # under qemu 8.2.2 is raised as a host "QEMU internal SIGSEGV" that is
  # never delivered to the guest's handler, so the guarded copy cannot
  # catch it and the test dies instead of returning EFAULT.
  qemu-aarch64-static -cpu cortex-a53 "$T/keventtest"
else
  echo "built $T/keventtest (qemu-aarch64-static not found: not run here)"
fi
# To run on the device (no qemu needed there):
#   adb push build/host-test/keventtest /data/local/tmp/keventtest
#   adb shell /data/local/tmp/keventtest
