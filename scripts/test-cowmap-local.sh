#!/bin/bash
# Host test for kernel/cow_map.h (brecha #8, passo 3): sorted CoW map with
# binary search. Runs on the build machine with the system compiler and also
# builds the header for aarch64 with the NDK (proves the target compiles).
# Usage: ./scripts/test-cowmap-local.sh
set -e
cd "$(dirname "$0")/.."
export TMPDIR="${TMPDIR:-$HOME/workspace/.tmp}"
mkdir -p "$TMPDIR"
CXX="${CXX:-g++}"
"$CXX" -std=c++17 -O2 -Wall -Wextra -o "$TMPDIR/cowmaptest" tests/host/cowmaptest.cpp
"$TMPDIR/cowmaptest"
NDK="${ANDROID_NDK_HOME:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
[ -d "$NDK" ] || NDK="$HOME/dev/env/android-ndk"
if [ -x "$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang++" ]; then
  "$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang++" \
    -std=c++17 -O2 -Wall -Wextra -c tests/host/cowmaptest.cpp -o "$TMPDIR/cowmaptest-aarch64.o"
  echo "cowmaptest: aarch64 build ok"
else
  echo "cowmaptest: NDK not found, aarch64 build skipped"
fi
