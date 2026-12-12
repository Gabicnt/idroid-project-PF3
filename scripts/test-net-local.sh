#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Host test for AF_UNIX sockets (kernel/bsd_net.cpp, V5): net_call answers
# socket/bind/connect/sendto/recvfrom/getsockname/getpeername/listen/accept
# for domain 1 with the guest path translated to a host socket under the
# boot's shared directory. Since the pf3.8 launchd-abort fix it also links
# the real kernel/bsd_fs.cpp, so the test runs the launchd scenario end to
# end: bind, then chmod(path, 0666) and unlink(path) through fs_call — both
# must act on the host socket file, not fail with ENOENT in the guest fs.
# Builds with the NDK for aarch64 and runs under
# qemu-aarch64-static (bsd_net.cpp needs the aarch64 guest address space
# from guest_setup.h, same as migtest).
set -e
cd "$(dirname "$0")/.."
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin 2>/dev/null | head -1)/clang++"
mkdir -p build/host
if [ -x "$CXX" ]; then
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    -Ikernel tests/host/nettest.cpp kernel/bsd_net.cpp kernel/bsd_fs.cpp kernel/path.cpp \
    kernel/darwin.cpp kernel/bsd_sysctl.cpp -o build/host/nettest
elif [ -x build/host/nettest ]; then
  # The CI's arm64 runner has no NDK (it has none for arm64 Linux): the
  # build job compiles nettest and carries it in the android-arm64
  # artifact, and this runner just runs it (test.yml).
  echo "test-net-local.sh: no NDK ($NDK); using build/host/nettest from the build job"
else
  echo "test-net-local.sh: no NDK ($NDK) and no build/host/nettest" >&2; exit 1
fi
if command -v qemu-aarch64-static >/dev/null 2>&1; then
  qemu-aarch64-static build/host/nettest
else
  echo "built build/host/nettest (qemu-aarch64-static not found: not run here)"
fi
