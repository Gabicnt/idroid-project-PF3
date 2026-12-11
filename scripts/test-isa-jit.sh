#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the JIT execution test (tests/host/isa_jit_test.cpp +
# kernel/isa_emulate.cpp + kernel/isa_patch.cpp) for aarch64 and runs it
# under qemu-aarch64-static with -cpu cortex-a76 — the stand-in for the
# Kryo 585 (no PAuth, no JSCVT), so every PAC/fjcvtzs faults with SIGILL
# and the handler must emulate it, then patch the site.
#   scripts/test-isa-jit.sh
set -e
cd "$(dirname "$0")/.."
# The NDK is the project's toolchain (scripts/build.sh); its clang++ builds a
# static bionic binary qemu-user runs, the same way spikes/p0probe.c is built.
# Override with AARCH64_CXX for any other aarch64 C++ compiler.
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="${AARCH64_CXX:-$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android33-clang++}"
QEMU="${QEMU:-qemu-aarch64-static}"
mkdir -p build/host
"$CXX" -std=c++20 -O2 -static -Wall -Wextra -Werror -I kernel \
  tests/host/isa_jit_test.cpp kernel/isa_emulate.cpp kernel/isa_patch.cpp kernel/log.cpp \
  -o build/host/isa_jit_test
"$QEMU" -cpu cortex-a76 ./build/host/isa_jit_test
