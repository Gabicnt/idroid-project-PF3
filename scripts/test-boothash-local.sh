#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds and runs the executable-boothash host test (tests/host/boothash_test.cpp
# + kernel/boothash.h + kernel/sha1.h). Runs on this machine (x86_64) with the
# host C++ compiler: no phone, no NDK, no firmware. It proves the SHA-1 against
# the FIPS 180-1 vectors and the boothash rendering (40 lowercase hex chars,
# never all zeroes, stable per executable per boot, different across boots and
# executables); it says nothing about the guest reading the value — that only
# happens at boot on the POCO F3.
#   scripts/test-boothash-local.sh
set -e
cd "$(dirname "$0")/.."
CXX="${CXX:-c++}"
mkdir -p build/host
"$CXX" -std=c++20 -O2 -Wall -Wextra -Werror -I kernel \
  tests/host/boothash_test.cpp \
  -o build/host/boothash_test
./build/host/boothash_test
