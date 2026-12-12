#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Host test for the shared-memory display transport (kernel/hostlink.cpp):
# a fake scanout provider, the real hostlink, and a client speaking the
# protocol from hostlink.h over the Unix socket. Runs on the build machine
# with the system compiler (x86_64, scalar path); the aarch64/NEON path is
# proven by the ikernel build (scripts/build.sh). /tmp is too small on this
# machine, so the socket lives under build/host.
set -e
cd "$(dirname "$0")/.."
mkdir -p build/host/panelshm
rm -rf build/host/panelshm/.ikernel-shm
g++ -std=gnu++20 -O2 -Wall -Wextra -Ikernel tests/host/panelshmtest.cpp \
  kernel/hostlink.cpp kernel/log.cpp kernel/path.cpp kernel/darwin.cpp tests/host/battery_stub.cpp -o build/host/panelshmtest -lpthread
TMPDIR=build/host ./build/host/panelshmtest build/host/panelshm
