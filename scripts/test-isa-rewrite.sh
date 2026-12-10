#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds and runs the ISA rewrite host test (tests/host/isa_rewrite_test.cpp).
# Runs on this machine (x86_64) with the host C++ compiler: no phone, no NDK,
# no firmware. The test feeds known ARM64 encodings (PAC/AUT/XPAC, PACGA,
# BRAA/BLRAA/RETAA, LDRAA/LDRAB, FJCVTZS) into the rewriter and checks the
# output word against the expected one.
#   scripts/test-isa-rewrite.sh
set -e
cd "$(dirname "$0")/.."
CXX="${CXX:-c++}"
mkdir -p build/host
"$CXX" -std=c++20 -O2 -Wall -Wextra -Werror -I tests/host \
  tests/host/isa_rewrite_test.cpp -o build/host/isa_rewrite_test
./build/host/isa_rewrite_test
