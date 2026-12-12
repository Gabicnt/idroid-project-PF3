#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the sysctl host test (tests/host/sysctltest.cpp) with the NDK and runs
# it here, under qemu-aarch64-static, instead of on the device — same pattern
# as scripts/test-host-local.sh. It proves the FEAT_* table and the caps blob
# agree through the real sysctl/sysctlbyname entry points; it says nothing
# about the guest reading them — that only happens at boot on the POCO F3.
set -e
cd "$(dirname "$0")/.."
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin | head -1)/clang++"
mkdir -p build/host
"$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
  tests/host/sysctltest.cpp kernel/bsd_sysctl.cpp kernel/log.cpp kernel/memobj.cpp \
  kernel/identity.cpp kernel/path.cpp kernel/shm.cpp kernel/vm.cpp kernel/darwin.cpp -o build/host/sysctltest
if command -v qemu-aarch64-static >/dev/null 2>&1; then
  qemu-aarch64-static build/host/sysctltest
else
  echo "built build/host/sysctltest (qemu-aarch64-static not found: not run here)"
fi
