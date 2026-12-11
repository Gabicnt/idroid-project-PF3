#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds and runs the patch-on-first-trap host test (tests/host/isa_patch_test.cpp
# + kernel/isa_patch.cpp). Runs on this machine (x86_64) with the host C++
# compiler: no phone, no NDK, no firmware. The patcher uses logf() (V39-V42
# added a "patch table full" log line), so kernel/log.cpp links too; the
# patch table and arenas use real mmap/mprotect on a fake RWX mapping;
# nothing is executed — execution is covered by
# tests/host/isa_jit_test.cpp under qemu cortex-a76).
#   scripts/test-isa-patch.sh
set -e
cd "$(dirname "$0")/.."
CXX="${CXX:-c++}"
mkdir -p build/host
"$CXX" -std=c++20 -O2 -Wall -Wextra -Werror -I kernel \
  tests/host/isa_patch_test.cpp kernel/isa_patch.cpp kernel/log.cpp \
  -o build/host/isa_patch_test
./build/host/isa_patch_test
