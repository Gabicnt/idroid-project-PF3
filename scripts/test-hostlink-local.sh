#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Host test for the panel link's tile opt-in (kernel/hostlink.cpp): the app
# asks for tiles ('IDTL') as the first packet of every connection, and the
# server must take it and keep the connection. Runs on the build machine with
# the system compiler (x86_64); /tmp is too small on this machine, so the
# socket lives under build/host.
set -e
cd "$(dirname "$0")/.."
mkdir -p build/host/hostlink
rm -rf build/host/hostlink/.ikernel-shm
g++ -std=gnu++20 -O2 -Wall -Wextra -Ikernel tests/host/hostlinktest.cpp \
  kernel/hostlink.cpp kernel/log.cpp kernel/path.cpp kernel/darwin.cpp tests/host/battery_stub.cpp -o build/host/hostlinktest -lpthread
TMPDIR=build/host ./build/host/hostlinktest build/host/hostlink
