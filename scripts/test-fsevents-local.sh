#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Host test for the /dev/fsevents deaf stub (kernel/hostlink.cpp): open
# returns a valid descriptor, the clone hands back a second descriptor
# that never delivers an event, non-fsevents fds are refused, and
# close/dup keep the registry honest. Runs on the build machine with the
# system compiler (x86_64); the aarch64 path is proven by the ikernel
# build (scripts/build.sh) and the NDK build below.
set -e
cd "$(dirname "$0")/.."
mkdir -p build/host
g++ -std=gnu++20 -O2 -Wall -Wextra -Ikernel tests/host/fseventstest.cpp \
  kernel/hostlink.cpp kernel/log.cpp kernel/path.cpp kernel/darwin.cpp tests/host/battery_stub.cpp -o build/host/fseventstest -lpthread
./build/host/fseventstest
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin | head -1)/clang++"
"$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
  -Ikernel tests/host/fseventstest.cpp \
  kernel/hostlink.cpp kernel/log.cpp kernel/path.cpp kernel/darwin.cpp tests/host/battery_stub.cpp -o build/host/fseventstest-aarch64
if command -v qemu-aarch64-static >/dev/null 2>&1; then
  qemu-aarch64-static build/host/fseventstest-aarch64
else
  echo "fseventstest-aarch64 built (qemu-aarch64-static not found: not run here)"
fi
