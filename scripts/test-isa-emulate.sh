#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds and runs the ISA SIGILL-emulator host test
# (tests/host/isa_emulate_test.cpp + kernel/isa_emulate.cpp).
# Runs on this machine (x86_64) with the host C++ compiler: no phone, no NDK,
# no firmware. The emulator is dependency-free, so it compiles on the host.
#   scripts/test-isa-emulate.sh
set -e
cd "$(dirname "$0")/.."
CXX="${CXX:-c++}"
mkdir -p build/host
"$CXX" -std=c++20 -O2 -Wall -Wextra -Werror -I kernel \
  tests/host/isa_emulate_test.cpp kernel/isa_emulate.cpp \
  -o build/host/isa_emulate_test
./build/host/isa_emulate_test
