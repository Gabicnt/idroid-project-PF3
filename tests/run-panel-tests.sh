#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Host tests for the panel's tiles and shared memory (no Android, no device):
# compiles the panel link's classes against android.jar and runs the tests.
# Exits 0 only when every check in every test passes.
# Not here: FirmwareRecache/DownloadService and the activities (they need the
# generated R and the rest of the app); they are covered by compiling the whole
# app (scripts/build-apk.sh's javac step, with aapt2's R). FirmwareDownload and
# Setup come in because the tested classes now need them (GuestFiles reads the
# firmware directory, the download checks free storage): only the strings Setup
# formats, covered by the test-only R in tests/host/R.java.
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
  app/src/dev/idroid/panel/RootSwap.java \
  app/src/dev/idroid/panel/Gpu.java \
  app/src/dev/idroid/panel/BootAnimation.java \
  app/src/dev/idroid/panel/HomeReady.java \
  app/src/dev/idroid/panel/GuestFiles.java \
  app/src/dev/idroid/panel/CacheFormat.java \
  app/src/dev/idroid/panel/LogTail.java \
  app/src/dev/idroid/panel/Device.java \
  app/src/dev/idroid/panel/BatteryLink.java \
  app/src/dev/idroid/panel/CameraLink.java \
  app/src/dev/idroid/panel/FirmwareDownload.java \
  app/src/dev/idroid/panel/FirmwareInstall.java \
  app/src/dev/idroid/panel/Setup.java \
  tests/host/R.java \
  tests/host/PanelLinkTest.java tests/host/PanelShmTest.java tests/host/KernelTest.java \
  tests/host/PanelViewTest.java tests/host/RootSwapTest.java tests/host/GpuTest.java \
  tests/host/LogTailTest.java tests/host/ShortcutTest.java
# The JVM's IPv6 dual-stack loopback is broken in this sandbox (a client
# "connects" over IPv4-mapped IPv6 and the server never accepts); force IPv4,
# the same family the panel link uses on the device (127.0.0.1). android.jar is
# on the run's classpath so the classes under test load (their Android calls are
# stubs that throw, and the tests never call them).
java -Djava.net.preferIPv4Stack=true -cp "$O/classes:$JAR" dev.idroid.panel.PanelLinkTest
java -Djava.net.preferIPv4Stack=true -cp "$O/classes:$JAR" dev.idroid.panel.PanelShmTest
java -Djava.net.preferIPv4Stack=true -cp "$O/classes:$JAR" dev.idroid.panel.KernelTest
java -Djava.net.preferIPv4Stack=true -cp "$O/classes:$JAR" dev.idroid.panel.PanelViewTest
java -Djava.net.preferIPv4Stack=true -cp "$O/classes:$JAR" dev.idroid.panel.RootSwapTest
java -Djava.net.preferIPv4Stack=true -cp "$O/classes:$JAR" dev.idroid.panel.GpuTest
java -Djava.net.preferIPv4Stack=true -cp "$O/classes:$JAR" dev.idroid.panel.LogTailTest
java -Djava.net.preferIPv4Stack=true -cp "$O/classes:$JAR" dev.idroid.panel.ShortcutTest
