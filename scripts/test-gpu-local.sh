#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the gputest (tests/host/gputest.cpp) with the host g++ and runs it here —
# same command as the header comment of gputest.cpp. It proves take_connection
# re-opens the GPU client where the host answered an attach with an error (a
# restarted host that forgot the client), that a failed exchange keeps the
# client, and that a refused re-open leaves no client behind; it says nothing
# about the device — a host that dies on the POCO F3 is only seen there.
set -e
cd "$(dirname "$0")/.."
mkdir -p build/host
g++ -std=gnu++20 -O2 -g -Wall -Wextra -Ikernel tests/host/gputest.cpp \
  kernel/log.cpp kernel/shm.cpp -o build/host/gputest -lpthread
./build/host/gputest
