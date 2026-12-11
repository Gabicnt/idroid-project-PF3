#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds and runs the codeKeep host test (tests/host/codekeep_test.cpp +
# kernel/codekeep.h). Runs on this machine (x86_64) with the host C++
# compiler: no phone, no NDK, no firmware. codekeep.h is dependency-free
# (header-inline), so it compiles on the host against a synthetic dyld cache
# built in a buffer.
#   scripts/test-codekeep.sh
set -e
cd "$(dirname "$0")/.."
CXX="${CXX:-c++}"
mkdir -p build/host
"$CXX" -std=c++20 -O2 -Wall -Wextra -Werror -I kernel \
  tests/host/codekeep_test.cpp \
  -o build/host/codekeep_test
./build/host/codekeep_test
