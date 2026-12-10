#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Host test for the IOSurface stride hardening (kernel/iosurface.cpp
# layout(), #21) and the panel span check (kernel/hostlink.h span_fits()).
# Builds with the NDK for aarch64 and runs under qemu-aarch64-static
# (iosurface.cpp pulls in trap.h, which is aarch64-only, so it cannot build
# for the host x86_64).
set -e
cd "$(dirname "$0")/.."
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin | head -1)/clang++"
mkdir -p build/host
"$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
  -Ikernel tests/host/surfacetest.cpp kernel/iosurface.cpp -o build/host/surfacetest
if command -v qemu-aarch64-static >/dev/null 2>&1; then
  qemu-aarch64-static build/host/surfacetest
else
  echo "built build/host/surfacetest (qemu-aarch64-static not found: not run here)"
fi
