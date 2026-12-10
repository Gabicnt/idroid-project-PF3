#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Host tests for the panel's tiles and shared memory (no Android, no device):
# compiles the panel link's classes against android.jar and runs the two tests.
# Exits 0 only when every check in both tests passes.
set -e
cd "$(dirname "$0")/.."
SDK="${ANDROID_HOME:-$HOME/dev/env/android-sdk}"
JAR="$SDK/platforms/android-36/android.jar"
O=build/panel-tests
rm -rf "$O" && mkdir -p "$O/classes"
javac --release 8 -Xlint:-options -cp "$JAR" -d "$O/classes" \
  app/src/dev/idroid/panel/PanelLink.java \
  app/src/dev/idroid/panel/DisplayLink.java \
  app/src/dev/idroid/panel/PanelShm.java \
  app/src/dev/idroid/panel/PanelView.java \
  app/src/dev/idroid/panel/Kernel.java \
  app/src/dev/idroid/panel/Gpu.java \
  app/src/dev/idroid/panel/BootAnimation.java \
  app/src/dev/idroid/panel/HomeReady.java \
  app/src/dev/idroid/panel/GuestFiles.java \
  tests/host/PanelLinkTest.java tests/host/PanelShmTest.java
# The JVM's IPv6 dual-stack loopback is broken in this sandbox (a client
# "connects" over IPv4-mapped IPv6 and the server never accepts); force IPv4,
# the same family the panel link uses on the device (127.0.0.1).
java -Djava.net.preferIPv4Stack=true -cp "$O/classes" dev.idroid.panel.PanelLinkTest
java -Djava.net.preferIPv4Stack=true -cp "$O/classes" dev.idroid.panel.PanelShmTest
