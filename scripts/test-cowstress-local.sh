#!/bin/bash
# Concurrent CoW fault stress test (brecha #8): the on_write_fault /
# prepare_write protocol with real SIGSEGVs, real mprotect, 8 threads faulting
# on the same pages. Runs on the build machine with the system compiler and
# also builds for aarch64 with the NDK (proves the target compiles; it does not
# run under qemu here).
# Usage: ./scripts/test-cowstress-local.sh
set -e
cd "$(dirname "$0")/.."
export TMPDIR="${TMPDIR:-$HOME/workspace/.tmp}"
mkdir -p "$TMPDIR"
CXX="${CXX:-g++}"
"$CXX" -std=c++17 -O2 -Wall -Wextra -pthread -o "$TMPDIR/cowstresstest" tests/host/cowstresstest.cpp
for i in 1 2 3; do
  echo "--- run $i ---"
  "$TMPDIR/cowstresstest"
done
NDK="${ANDROID_NDK_HOME:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
[ -d "$NDK" ] || NDK="$HOME/dev/env/android-ndk"
if [ -x "$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang++" ]; then
  "$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang++" \
    -std=c++17 -O2 -Wall -Wextra -pthread -c tests/host/cowstresstest.cpp -o "$TMPDIR/cowstresstest-aarch64.o"
  echo "cowstresstest: aarch64 build ok"
else
  echo "cowstresstest: NDK not found, aarch64 build skipped"
fi
