#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds ikernel for Android arm64 into build/android.
set -e
if ! command -v ninja >/dev/null 2>&1; then
  echo "ninja não encontrado. Esta VM perde pacotes apt a cada reinício;" >&2
  echo "reinstale com um destes comandos e rode o build de novo:" >&2
  echo "  sudo dpkg -i ~/workspace/idroid-pf3/tools/ninja-build_1.11.1-2_amd64.deb" >&2
  echo "  sudo apt-get install -y ninja-build   # precisa de rede (proxy)" >&2
  echo "Ver BUILD.md §1 (Ninja) para detalhes." >&2
  exit 1
fi
cd "$(dirname "$0")/.."
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
cmake -S . -B build/android -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-33 >/dev/null
cmake --build build/android
