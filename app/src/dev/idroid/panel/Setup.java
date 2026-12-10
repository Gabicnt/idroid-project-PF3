// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.ActivityManager;
import android.content.Context;
import android.content.SharedPreferences;
import android.os.Build;
import android.os.PowerManager;
import android.os.StatFs;
import android.provider.Settings;
import android.system.Os;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;
import java.io.IOException;
import java.io.InputStreamReader;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * What the first-run guide (SetupActivity) checks, and what it remembers: whether this
 * device can run iOS at all, whether Android would stop iOS's processes, and whether the
 * guide has been gone through.
 */
final class Setup {
    private static final String PREFS = "setup";
    private static final String DONE = "done", PHANTOM_ADB = "phantom-adb", STORAGE_ACCEPTED = "storage-accepted";

    /**
     * The POCO F3 port (iDroid PF3): this build targets the Snapdragon 870 (Kryo 585,
     * ARMv8.2-A) on Linux 4.19.157, where the ISA team emulates the ARMv8.3
     * instructions the processor lacks and the Kernel team carries the 4.19
     * fallbacks. Each flag below names the team whose work the relaxed check
     * relies on; with all of them off, the checks are the upstream ones, and
     * nothing here is removed silently.
     */
    static final boolean PF3_ADAPTED = true;
    /** ISA team: jscvt/paca/pacg are emulated (rewritten + SIGILL fallback). */
    static final boolean PF3_ISA_EMULATION = true;
    /** Kernel team: pidfd via /proc, PAuth prctl skipped. */
    static final boolean PF3_KERNEL_BACKPORT = true;

    /**
     * Free storage the whole installation needs, measured where the firmware goes: the
     * download, the images it holds and the files unpacked from them, at the most at once.
     */
    static final long STORAGE_NEEDED = 50_000_000_000L;
    /**
     * The least free storage the guide lets the install start with: the whole
     * firmware download, plus the room the download keeps while writing it
     * (FirmwareDownload's fetch needs, per member, its size plus 256 MB free).
     */
    static final long STORAGE_MINIMUM = FirmwareDownload.TOTAL + (256L << 20);
    /**
     * What the install needs free at its peak: the download, still on the device,
     * plus the root being built beside it (FirmwareInstall writes it in root.new).
     */
    static final long STORAGE_INSTALL_PEAK = FirmwareDownload.TOTAL + FirmwareInstall.TOTAL;
    /** Less memory than an 8 GB device reports (part of it is the kernel's and the GPU's). */
    static final long MEMORY_RECOMMENDED = 7L << 30;
    /** The processor's features ikernel needs (README): LSE atomics, RCpc, JSCVT, PAuth. */
    private static final String[] CPU_FEATURES = {"atomics", "lrcpc", "jscvt", "paca", "pacg"};
    /** Of those, the ones the PF3 port emulates where the processor lacks them (ISA team). */
    private static final String[] CPU_FEATURES_EMULATED = {"jscvt", "paca", "pacg"};

    private Setup() { }

    private static SharedPreferences prefs(Context c) {
        return c.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    /**
     * Should the app open the guide instead of booting? Not where a computer set the device
     * up (scripts/demo.sh, which leaves `setup-by-script` beside the root): it did what the
     * guide does, and the scripts that open the app expect iOS.
     */
    static boolean needed(Context c) {
        if (!Kernel.hasFirmware(c)) return true;
        if (new File(Kernel.home(c), "setup-by-script").exists()) return false;
        return !prefs(c).getBoolean(DONE, false) || phantom(c) == Phantom.ON;
    }

    static void markDone(Context c) {
        prefs(c).edit().putBoolean(DONE, true).apply();
    }

    /**
     * The first boot of a Data volume builds the LaunchServices database and Home Screen
     * layout. SpringBoard writes IconState.plist once it reaches the Home Screen.
     */
    static boolean firstBoot(Context c) {
        return !new File(Kernel.home(c), "root/private/var/mobile/Library/SpringBoard/IconState.plist").exists();
    }

    // ---- the device ----

    /** Whether this is a 64-bit ARM processor (the only one iOS runs on). */
    private static boolean isArm64() {
        for (String abi : Build.SUPPORTED_64_BIT_ABIS) if (abi.equals("arm64-v8a")) return true;
        return false;
    }

    /** The processor's reported features, or null where /proc/cpuinfo cannot be read. */
    private static List<String> cpuFeatures() {
        List<String> have = new ArrayList<>();
        try (BufferedReader r = new BufferedReader(new FileReader("/proc/cpuinfo"))) {
            for (String line; (line = r.readLine()) != null; ) {
                if (!line.startsWith("Features")) continue;
                for (String f : line.substring(line.indexOf(':') + 1).trim().split("\\s+")) have.add(f);
                break;
            }
        } catch (IOException e) {
            return null;  // not to be told: do not stand in the way
        }
        return have;
    }

    private static boolean isEmulated(String feature) {
        for (String f : CPU_FEATURES_EMULATED) if (f.equals(feature)) return true;
        return false;
    }

    /** The missing hard features among `have`; "" where not arm64, null where unreadable. */
    static String missingCpuFeatures(boolean arm64, List<String> have) {
        if (!arm64) return "";
        if (have == null) return null;  // not to be told: do not stand in the way
        StringBuilder missing = new StringBuilder();
        for (String f : CPU_FEATURES) {
            if (have.contains(f)) continue;
            // The PF3 port emulates these (ISA team): their absence is not a block.
            if (PF3_ADAPTED && PF3_ISA_EMULATION && isEmulated(f)) continue;
            missing.append(missing.length() > 0 ? ", " : "").append(f);
        }
        return missing.length() > 0 ? missing.toString() : null;
    }

    /** null where every feature is there; else the missing ones, or "" for a processor not 64-bit ARM. */
    static String missingCpuFeatures() {
        return missingCpuFeatures(isArm64(), cpuFeatures());
    }

    /**
     * The emulated features this processor lacks, for the guide to say so: null where
     * none are missing, where the port's emulation is off, or where they cannot be read.
     */
    static String emulatedCpuFeatures(boolean arm64, List<String> have) {
        if (!PF3_ADAPTED || !PF3_ISA_EMULATION || !arm64 || have == null) return null;
        StringBuilder missing = new StringBuilder();
        for (String f : CPU_FEATURES_EMULATED)
            if (!have.contains(f)) missing.append(missing.length() > 0 ? ", " : "").append(f);
        return missing.length() > 0 ? missing.toString() : null;
    }

    static String emulatedCpuFeatures() {
        return emulatedCpuFeatures(isArm64(), cpuFeatures());
    }

    static String kernelRelease() {
        return Os.uname().release;
    }

    /** {major, minor} of a release string, or null where it does not parse. */
    private static int[] kernelVersion(String release) {
        String[] v = release.split("[.-]");
        try {
            return new int[] {Integer.parseInt(v[0]), Integer.parseInt(v[1])};
        } catch (RuntimeException e) {
            return null;
        }
    }

    /** Linux 5.13 or later; 4.19 or later where the PF3 backport is active. */
    static boolean kernelOk(String release) {
        int[] v = kernelVersion(release);
        if (v == null) return true;
        // The 5.13 floor is the panel's decision, not the ikernel's need (audit §3):
        // the backport (Kernel team) carries 4.19 with fallbacks.
        if (PF3_ADAPTED && PF3_KERNEL_BACKPORT) return v[0] > 4 || (v[0] == 4 && v[1] >= 19);
        return v[0] > 5 || (v[0] == 5 && v[1] >= 13);
    }

    static boolean kernelOk() {
        return kernelOk(kernelRelease());
    }

    /** True where the kernel passes only because of the PF3 4.19 backport. */
    static boolean kernelReliesOnBackport() {
        if (!PF3_ADAPTED || !PF3_KERNEL_BACKPORT || !kernelOk()) return false;
        int[] v = kernelVersion(kernelRelease());
        return v != null && (v[0] < 5 || (v[0] == 5 && v[1] < 13));
    }

    static long totalMemory(Context c) {
        ActivityManager.MemoryInfo m = new ActivityManager.MemoryInfo();
        c.getSystemService(ActivityManager.class).getMemoryInfo(m);
        return m.totalMem;
    }

    static long freeStorage(Context c) {
        return new StatFs(Kernel.home(c).getPath()).getAvailableBytes();
    }

    /** For testing the guide on a device without the room: a file `setup-ignore-space` beside the root. */
    static boolean ignoresSpace(Context c) {
        return new File(Kernel.home(c), "setup-ignore-space").exists();
    }

    /**
     * The least free storage the guide lets the install start with, as configured:
     * a file `setup-storage-minimum` beside the root, with a number of bytes, sets
     * it (a missing or invalid file leaves STORAGE_MINIMUM).
     */
    static long storageFloor(Context c) {
        try (BufferedReader r = new BufferedReader(new FileReader(new File(Kernel.home(c), "setup-storage-minimum")))) {
            String line = r.readLine();
            if (line != null) {
                long v = Long.parseLong(line.trim());
                if (v > 0) return v;
            }
        } catch (IOException | RuntimeException e) {
            // missing or invalid: the default floor stands
        }
        return STORAGE_MINIMUM;
    }

    /** Whether the user accepted going on with less than STORAGE_NEEDED free. */
    static boolean storageAccepted(Context c) {
        return prefs(c).getBoolean(STORAGE_ACCEPTED, false);
    }

    static void acceptLowStorage(Context c) {
        prefs(c).edit().putBoolean(STORAGE_ACCEPTED, true).apply();
    }

    /** Whether the install may start: firmware in place, room, the ignore file, or an accepted low room. */
    static boolean storageOk(long free, long floor, boolean hasFirmware, boolean ignoreSpace, boolean accepted) {
        if (hasFirmware || ignoreSpace) return true;
        if (free >= STORAGE_NEEDED) return true;
        return PF3_ADAPTED && accepted && free >= floor;
    }

    static boolean storageOk(Context c) {
        return storageOk(freeStorage(c), storageFloor(c), Kernel.hasFirmware(c), ignoresSpace(c), storageAccepted(c));
    }

    // ---- what would stop iOS ----

    enum Phantom {
        /** Android before 12: no limit. */
        NONE,
        /** The limit's monitor is off (Developer options, or `settings put`). */
        OFF,
        /** The user lifted the limit with ADB (device_config, which an app cannot read). */
        ADB,
        ON
    }

    /**
     * Android 12 on stops an app's child processes beyond 32 ("phantom processes"), while its
     * feature flag settings_enable_monitor_phantom_procs is on. The flag is read as Android's
     * FeatureFlagUtils reads it: the global setting, else the property Developer options'
     * switch ("Disable child process restrictions", Android 14) writes, else on. The limit
     * itself (device_config activity_manager max_phantom_processes, what scripts/demo.sh
     * raises) cannot be read by an app: the user tells.
     */
    static Phantom phantom(Context c) {
        if (Build.VERSION.SDK_INT < 31) return Phantom.NONE;
        final String flag = "settings_enable_monitor_phantom_procs";
        String v = null;
        try {
            v = Settings.Global.getString(c.getContentResolver(), flag);
        } catch (RuntimeException e) {
            // not readable by this app
        }
        if (v == null || v.isEmpty()) v = property("persist.sys.fflag.override." + flag);
        if ("false".equalsIgnoreCase(v)) return Phantom.OFF;
        return prefs(c).getBoolean(PHANTOM_ADB, false) ? Phantom.ADB : Phantom.ON;
    }

    static void phantomLiftedWithAdb(Context c) {
        prefs(c).edit().putBoolean(PHANTOM_ADB, true).apply();
    }

    /** What the user runs on a computer to lift the limit (scripts/demo.sh does the same). */
    static final String PHANTOM_ADB_COMMANDS =
            "adb shell device_config set_sync_disabled_for_tests persistent\n"
            + "adb shell device_config put activity_manager max_phantom_processes 2147483647\n"
            + "adb shell settings put global settings_enable_monitor_phantom_procs false";

    /** Developer options are on (the switch to lift the limit is among them). */
    static boolean developerOptions(Context c) {
        return Settings.Global.getInt(c.getContentResolver(), Settings.Global.DEVELOPMENT_SETTINGS_ENABLED, 0) != 0;
    }

    static boolean batteryUnrestricted(Context c) {
        return c.getSystemService(PowerManager.class).isIgnoringBatteryOptimizations(c.getPackageName());
    }

    private static String property(String name) {
        try {
            Process p = new ProcessBuilder("/system/bin/getprop", name).redirectErrorStream(true).start();
            try (BufferedReader r = new BufferedReader(new InputStreamReader(p.getInputStream()))) {
                String line = r.readLine();
                return line == null ? null : line.trim();
            } finally {
                p.destroy();
            }
        } catch (IOException e) {
            return null;
        }
    }

    // ---- words ----

    /** In decimal units, as Android's own storage settings count. */
    static String bytes(long n) {
        if (n >= 1_000_000_000L) return String.format(Locale.ROOT, "%.1f GB", n / 1e9);
        if (n >= 1_000_000L) return String.format(Locale.ROOT, "%.0f MB", n / 1e6);
        return String.format(Locale.ROOT, "%.0f KB", n / 1e3);
    }

    static String duration(Context c, long seconds) {
        if (seconds < 60) return c.getString(R.string.seconds);
        long minutes = (seconds + 59) / 60;
        if (minutes < 60) return c.getString(R.string.minutes, (int) minutes);
        return c.getString(R.string.hours_minutes, (int) (minutes / 60), (int) (minutes % 60));
    }
}
