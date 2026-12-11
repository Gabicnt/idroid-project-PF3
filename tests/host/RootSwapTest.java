// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;

/**
 * Host test for RootSwap (no Android, no device): the install's two-rename
 * swap of the prepared root into place, and the recovery of a swap stopped
 * between the renames. A failed swap must always leave a root to boot.
 */
public final class RootSwapTest {
    public static void main(String[] args) throws IOException {
        int failures = 0;
        File home = Files.createTempDirectory("rootswap").toFile();
        File root = new File(home, "root"), staging = new File(home, "root.new"), old = new File(home, "root.old");

        // Fresh install: no live root, the staging becomes the root.
        write(new File(staging, "sbin/launchd"), "new");
        failures += check("fresh swap throws", swap(root, staging), false);
        failures += check("fresh swap: root has the new file", read(new File(root, "sbin/launchd")), "new");
        failures += check("fresh swap: staging gone", staging.exists(), false);
        failures += check("fresh swap: no .old left", old.exists(), false);

        // Install over a live root: the new root in, the old one removed.
        write(new File(staging, "sbin/launchd"), "newer");
        failures += check("swap over live root throws", swap(root, staging), false);
        failures += check("swap over live root: root has the new file", read(new File(root, "sbin/launchd")), "newer");
        failures += check("swap over live root: no .old left", old.exists(), false);

        // A swap whose staging is missing: the old root stays where it was.
        write(new File(root, "sbin/launchd"), "live");
        File missing = new File(home, "root.gone");
        failures += check("missing staging throws", swap(root, missing), true);
        failures += check("missing staging: root intact", read(new File(root, "sbin/launchd")), "live");
        failures += check("missing staging: no .old left", old.exists(), false);

        // A stale .old from a swap that ran to its end is removed by the next swap.
        write(new File(old, "sbin/launchd"), "stale");
        write(new File(staging, "sbin/launchd"), "next");
        failures += check("stale .old swap throws", swap(root, staging), false);
        failures += check("stale .old swap: root has the new file", read(new File(root, "sbin/launchd")), "next");
        failures += check("stale .old swap: .old gone", old.exists(), false);

        // Recovery: a run stopped between the renames left the root aside.
        RootSwap.deleteTree(root);
        write(new File(old, "sbin/launchd"), "aside");
        RootSwap.recover(root);
        failures += check("recover: root back", read(new File(root, "sbin/launchd")), "aside");
        failures += check("recover: .old gone", old.exists(), false);

        // Recovery is a no-op where the root is in place, or where neither is there.
        write(new File(old, "sbin/launchd"), "stale");
        RootSwap.recover(root);
        failures += check("recover with root in place: root intact", read(new File(root, "sbin/launchd")), "aside");
        failures += check("recover with root in place: .old untouched", old.exists(), true);
        RootSwap.deleteTree(root);
        RootSwap.deleteTree(old);
        RootSwap.recover(root);
        failures += check("recover with neither: no root appears", root.exists(), false);

        RootSwap.deleteTree(home);
        if (failures > 0) {
            System.out.println("RootSwapTest: " + failures + " failures");
            System.exit(1);
        }
        System.out.println("RootSwapTest: ok");
    }

    /** True where the swap threw (the swap must throw in that case). */
    private static boolean swap(File root, File staging) {
        try {
            RootSwap.swap(root, staging);
            return false;
        } catch (IOException e) {
            return true;
        }
    }

    private static void write(File f, String content) throws IOException {
        f.getParentFile().mkdirs();
        Files.write(f.toPath(), content.getBytes(StandardCharsets.UTF_8));
    }

    private static String read(File f) throws IOException {
        if (!f.exists()) return null;
        return new String(Files.readAllBytes(f.toPath()), StandardCharsets.UTF_8);
    }

    private static int check(String name, boolean got, boolean want) {
        if (got != want) {
            System.out.println("RootSwapTest: " + name + ": " + got + ", want " + want);
            return 1;
        }
        return 0;
    }

    private static int check(String name, String got, String want) {
        if (got == null ? want != null : !got.equals(want)) {
            System.out.println("RootSwapTest: " + name + ": " + got + ", want " + want);
            return 1;
        }
        return 0;
    }
}
