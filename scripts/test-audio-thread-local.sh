#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Host test for the audio link thread (kernel/hostlink.cpp, audio_open):
# the speaker thread must survive on a small stack and deliver the format
# + samples to a client. Regression test for the audiomxd boot loop (the
# 1 MiB ring buffer used to live on audio_main's stack and overflow the
# ~992 KiB default pthread stack on bionic). Runs on the build machine
# with the system compiler (x86_64); the aarch64 path is proven by the
# ikernel build (scripts/build.sh) and the NDK build below.
set -e
cd "$(dirname "$0")/.."
mkdir -p build/host
g++ -std=gnu++20 -O2 -Wall -Wextra -Ikernel tests/host/audiothreadtest.cpp \
  kernel/hostlink.cpp kernel/log.cpp kernel/path.cpp kernel/darwin.cpp tests/host/battery_stub.cpp -o build/host/audiothreadtest -lpthread
./build/host/audiothreadtest
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin | head -1)/clang++"
"$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
  -Ikernel tests/host/audiothreadtest.cpp \
  kernel/hostlink.cpp kernel/log.cpp kernel/path.cpp kernel/darwin.cpp tests/host/battery_stub.cpp -o build/host/audiothreadtest-aarch64
if command -v qemu-aarch64-static >/dev/null 2>&1; then
  qemu-aarch64-static build/host/audiothreadtest-aarch64
else
  echo "audiothreadtest-aarch64 built (qemu-aarch64-static not found: not run here)"
fi
