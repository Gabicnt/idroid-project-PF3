#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Host test for kernel/audio_ring.h (ring buffer for the audio link, #11).
# Runs on the build machine with the system compiler (x86_64); the aarch64
# path is proven by the ikernel build (scripts/build.sh) and the NDK build
# below.
set -e
cd "$(dirname "$0")/.."
mkdir -p build/host
g++ -std=gnu++20 -O2 -Wall -Wextra tests/host/audioringtest.cpp -o build/host/audioringtest
./build/host/audioringtest
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin | head -1)/clang++"
"$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
  tests/host/audioringtest.cpp -o build/host/audioringtest-aarch64
echo "audioringtest-aarch64 built (compiles for the target; not run here: no qemu-aarch64-static)"
