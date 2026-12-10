#!/bin/bash
# Host test for kernel/guestmem.h (#17): guarded copyin/copyout/copyinstr.
# Runs with the system g++ (host binary) and cross-compiles for aarch64 with
# the NDK (the ikernel target), mirroring scripts/test-fsync-local.sh.
set -euo pipefail
cd "$(dirname "$0")/.."
T=build/host-test
mkdir -p "$T"
g++ -std=c++17 -O1 -I kernel tests/host/guestmem_test.cpp -o "$T/guestmemtest"
"$T/guestmemtest"
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/clang++"
if [ -x "$CXX" ]; then
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    -I kernel tests/host/guestmem_test.cpp -o "$T/guestmemtest-arm64"
  echo "guestmemtest: cross-compile OK"
else
  echo "guestmemtest: NDK clang++ not found, cross-compile skipped"
fi
