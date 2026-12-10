#!/bin/bash
# Host test for kernel/guestio.h (#17, part 5): file I/O through the kernel
# staging buffer. Runs with the system g++ (host binary) and cross-compiles
# for aarch64 with the NDK (the ikernel target), mirroring
# scripts/test-guestmem-local.sh. The run is under `timeout`: the pipe
# check exercises the poll guard in guest_read, and a regression there
# would block instead of failing.
set -euo pipefail
cd "$(dirname "$0")/.."
T=build/host-test
mkdir -p "$T"
g++ -std=c++17 -O1 -I kernel tests/host/guestio_test.cpp -o "$T/guestiotest"
timeout 30 "$T/guestiotest"
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/clang++"
if [ -x "$CXX" ]; then
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    -I kernel tests/host/guestio_test.cpp -o "$T/guestiotest-arm64"
  echo "guestiotest: cross-compile OK"
else
  echo "guestiotest: NDK clang++ not found, cross-compile skipped"
fi
