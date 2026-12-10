#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the SIGSYS trap-counter host test (tests/host/trapcounttest.cpp)
# with the NDK and runs it here, under qemu-aarch64-static, instead of on
# the device — same pattern as scripts/test-sysctl-local.sh. It proves the
# per-number counting, the via_signal/fast split and the summary output;
# it says nothing about the real trap rate — that only comes from the boot
# log on the POCO F3.
set -e
cd "$(dirname "$0")/.."
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin | head -1)/clang++"
mkdir -p build/host
"$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
  tests/host/trapcounttest.cpp kernel/trap.cpp kernel/log.cpp -o build/host/trapcounttest
if command -v qemu-aarch64-static >/dev/null 2>&1; then
  qemu-aarch64-static build/host/trapcounttest
else
  echo "built build/host/trapcounttest (qemu-aarch64-static not found: not run here)"
fi
