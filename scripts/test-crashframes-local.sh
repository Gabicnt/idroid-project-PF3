#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds and runs the silent-crash host test (tests/host/crashframes_test.cpp
# + kernel/signals.cpp, kernel/isa_compat.cpp, kernel/isa_emulate.cpp,
# kernel/log.cpp). Cross-compiles for aarch64 with the NDK and runs under
# qemu-aarch64-static -cpu cortex-a53 — a core without LRCPC, like the
# Kryo 585, so the LDAPR path is taken; no phone or firmware needed.
#   scripts/test-crashframes-local.sh
set -euo pipefail
cd "$(dirname "$0")/.."
T=build/host-test
mkdir -p "$T"
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/clang++"
"$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
  -I kernel tests/host/crashframes_test.cpp kernel/signals.cpp kernel/isa_compat.cpp \
  kernel/isa_emulate.cpp kernel/log.cpp kernel/entry.S -o "$T/crashframestest"
if command -v qemu-aarch64-static >/dev/null 2>&1; then
  qemu-aarch64-static -cpu cortex-a53 "$T/crashframestest"
else
  echo "built $T/crashframestest (qemu-aarch64-static not found: not run here)"
fi
# qemu does not implement process_vm_readv, so the readv-dependent cases
# SKIP there; they run on the device, where the kernel implements it:
#   adb push build/host-test/crashframestest /data/local/tmp/crashframestest
#   adb shell /data/local/tmp/crashframestest
