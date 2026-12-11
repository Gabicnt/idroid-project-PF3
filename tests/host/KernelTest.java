// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.util.Collections;

/**
 * Host test for Kernel's young-boot check (no Android, no device): whether a /proc/PID/stat
 * line is a boot still starting up. The start time is the 22nd field, in clock ticks.
 * Also the /proc scan for ikernel processes (V21) and the wait for killed ones (V20).
 */
public final class KernelTest {
    public static void main(String[] args) throws IOException {
        int failures = 0;
        failures += check("young", Kernel.isYoung(stat(95000), 1000.0), true);
        failures += check("old", Kernel.isYoung(stat(30000), 1000.0), false);
        failures += check("exactly at the bound", Kernel.isYoung(stat(40000), 1000.0), false);
        failures += check("no closing paren", Kernel.isYoung("1234 (libikernel.so S 0 5000", 1000.0), false);
        failures += check("too few fields", Kernel.isYoung("1234 (libikernel.so) S 0", 1000.0), false);
        failures += check("not a number", Kernel.isYoung("1234 (libikernel.so) S " + zeros(18) + "x", 1000.0), false);
        failures += check("comm with parens and spaces",
                Kernel.isYoung("1234 (a)b (c) S " + zeros(18) + "95000", 1000.0), true);

        // A fake /proc: an ikernel, another program, a pid without an exe,
        // and a non-numeric entry. Only the ikernel is found, and self is skipped.
        File proc = Files.createTempDirectory("proc").toFile();
        link(new File(proc, "1234/exe"), "/x/libikernel.so");
        link(new File(proc, "1235/exe"), "/x/other.so");
        new File(proc, "1236").mkdirs();
        new File(proc, "self").mkdirs();
        java.util.List<Integer> pids = Kernel.ikernelPids(proc, 0);
        failures += check("ikernelPids finds the ikernel", pids.size() == 1 && pids.contains(Integer.valueOf(1234)), true);
        failures += check("ikernelPids skips self", Kernel.ikernelPids(proc, 1234).isEmpty(), true);
        failures += check("ikernelPids: empty proc", Kernel.ikernelPids(Files.createTempDirectory("emptyproc").toFile(), 0).isEmpty(), true);

        // waitGone: a pid that is not there is gone at once; this process is
        // not gone within the deadline; an empty list is gone at once.
        failures += check("waitGone: missing pid",
                Kernel.waitGone(Collections.singletonList(Integer.valueOf(Integer.MAX_VALUE)), 100), true);
        failures += check("waitGone: live pid",
                Kernel.waitGone(Collections.singletonList(Integer.valueOf(ownPid())), 200), false);
        failures += check("waitGone: empty", Kernel.waitGone(Collections.<Integer>emptyList(), 100), true);

        // exitMeaning: what an ikernel exit value says about its death (128 + the
        // signal where a signal killed it).
        failures += check("exitMeaning: 0", Kernel.exitMeaning(0), "exited normally");
        failures += check("exitMeaning: 1", Kernel.exitMeaning(1), "exited with code 1");
        failures += check("exitMeaning: 137 is SIGKILL",
                Kernel.exitMeaning(137).contains("SIGKILL"), true);
        failures += check("exitMeaning: 137 names the low-memory killer",
                Kernel.exitMeaning(137).contains("low-memory"), true);
        failures += check("exitMeaning: 139 is SIGSEGV",
                Kernel.exitMeaning(139).contains("SIGSEGV"), true);
        failures += check("exitMeaning: 134 is SIGABRT",
                Kernel.exitMeaning(134).contains("SIGABRT"), true);
        failures += check("exitMeaning: 143 is SIGTERM",
                Kernel.exitMeaning(143).contains("SIGTERM"), true);
        failures += check("exitMeaning: 130 is signal 2",
                Kernel.exitMeaning(130).contains("signal 2"), true);

        if (failures > 0) {
            System.out.println("KernelTest: " + failures + " failures");
            System.exit(1);
        }
        System.out.println("KernelTest: ok");
    }

    private static void link(File at, String target) throws IOException {
        at.getParentFile().mkdirs();
        Files.createSymbolicLink(at.toPath(), new File(target).toPath());
    }

    /** This JVM's pid, from the runtime name ("pid@host"). */
    private static int ownPid() {
        String name = java.lang.management.ManagementFactory.getRuntimeMXBean().getName();
        return Integer.parseInt(name.split("@")[0]);
    }

    /** A stat line whose start time (field 22) is startTicks. */
    private static String stat(long startTicks) {
        return "1234 (libikernel.so) S " + zeros(18) + startTicks;
    }

    /** "0 " n times (--release 8: no String.repeat). */
    private static String zeros(int n) {
        StringBuilder s = new StringBuilder();
        for (int i = 0; i < n; i++) s.append("0 ");
        return s.toString();
    }

    private static int check(String name, boolean got, boolean want) {
        if (got != want) {
            System.out.println("KernelTest: " + name + ": " + got + ", want " + want);
            return 1;
        }
        return 0;
    }

    private static int check(String name, String got, String want) {
        if (!got.equals(want)) {
            System.out.println("KernelTest: " + name + ": \"" + got + "\", want \"" + want + "\"");
            return 1;
        }
        return 0;
    }
}
