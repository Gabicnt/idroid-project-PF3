// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/**
 * Test-only stand-in for the R the APK build generates from app/res (aapt2):
 * the panel tests' compile needs only the strings Setup formats, and never
 * calls them (the host Context is a stub that throws). The real R comes from
 * scripts/build-apk.sh; this file is never in the APK.
 */
public final class R {
    public static final class string {
        public static final int seconds = 0x7f010001;
        public static final int minutes = 0x7f010002;
        public static final int hours_minutes = 0x7f010003;
    }
}
