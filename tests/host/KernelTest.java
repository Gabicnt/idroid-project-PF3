// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/**
 * Host test for Kernel's young-boot check (no Android, no device): whether a /proc/PID/stat
 * line is a boot still starting up. The start time is the 22nd field, in clock ticks.
 */
public final class KernelTest {
    public static void main(String[] args) {
        int failures = 0;
        failures += check("young", Kernel.isYoung(stat(95000), 1000.0), true);
        failures += check("old", Kernel.isYoung(stat(30000), 1000.0), false);
        failures += check("exactly at the bound", Kernel.isYoung(stat(40000), 1000.0), false);
        failures += check("no closing paren", Kernel.isYoung("1234 (libikernel.so S 0 5000", 1000.0), false);
        failures += check("too few fields", Kernel.isYoung("1234 (libikernel.so) S 0", 1000.0), false);
        failures += check("not a number", Kernel.isYoung("1234 (libikernel.so) S " + zeros(18) + "x", 1000.0), false);
        failures += check("comm with parens and spaces",
                Kernel.isYoung("1234 (a)b (c) S " + zeros(18) + "95000", 1000.0), true);
        if (failures > 0) {
            System.out.println("KernelTest: " + failures + " failures");
            System.exit(1);
        }
        System.out.println("KernelTest: ok");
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
}
