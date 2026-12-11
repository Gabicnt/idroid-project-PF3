// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;
import java.util.zip.ZipOutputStream;

/**
 * Host test for Gpu.installBundle (no Android, no device): how many bundle
 * files an opened package installs, and that a package without the bundle
 * installs nothing — the case that used to boot the window server onto the
 * Metal path with no driver behind it.
 */
public final class GpuTest {
    public static void main(String[] args) throws IOException {
        int failures = 0;
        File tmp = Files.createTempDirectory("gputest").toFile();

        // A package without the bundle installs nothing and says so (zero).
        File noBundle = new File(tmp, "nobundle.apk");
        zip(noBundle, new String[][]{{"assets/other.txt", "other"}});
        File to = new File(tmp, "reims-graphics.bundle");
        try (ZipFile apk = new ZipFile(noBundle)) {
            failures += check("no bundle: count", Gpu.installBundle(apk, to), 0);
        }
        failures += check("no bundle: nothing installed", to.exists(), false);

        // A package with the bundle installs its files, nested ones included.
        File withBundle = new File(tmp, "withbundle.apk");
        zip(withBundle, new String[][]{
                {"assets/gpu/reims-graphics.bundle/Info.plist", "plist"},
                {"assets/gpu/reims-graphics.bundle/Metal.bundle/driver", "driver"},
                {"assets/gpu/reims-graphics.bundle/", ""},
        });
        try (ZipFile apk = new ZipFile(withBundle)) {
            failures += check("with bundle: count", Gpu.installBundle(apk, to), 2);
        }
        failures += check("with bundle: Info.plist", read(new File(to, "Info.plist")), "plist");
        failures += check("with bundle: nested driver", read(new File(to, "Metal.bundle/driver")), "driver");

        // Installing again over identical files still counts them as in place.
        try (ZipFile apk = new ZipFile(withBundle)) {
            failures += check("reinstall: count", Gpu.installBundle(apk, to), 2);
        }

        // A changed file is rewritten.
        write(new File(to, "Info.plist"), "old");
        try (ZipFile apk = new ZipFile(withBundle)) {
            failures += check("changed file: count", Gpu.installBundle(apk, to), 2);
        }
        failures += check("changed file: rewritten", read(new File(to, "Info.plist")), "plist");

        // An entry escaping the bundle directory is skipped, not installed.
        File traversal = new File(tmp, "traversal.apk");
        zip(traversal, new String[][]{{"assets/gpu/reims-graphics.bundle/../../evil.txt", "evil"}});
        File to2 = new File(tmp, "bundle2");
        try (ZipFile apk = new ZipFile(traversal)) {
            failures += check("traversal: count", Gpu.installBundle(apk, to2), 0);
        }
        failures += check("traversal: nothing escapes", new File(tmp, "evil.txt").exists(), false);

        if (failures > 0) {
            System.out.println("GpuTest: " + failures + " failures");
            System.exit(1);
        }
        System.out.println("GpuTest: ok");
    }

    private static void zip(File out, String[][] entries) throws IOException {
        try (ZipOutputStream z = new ZipOutputStream(new FileOutputStream(out))) {
            for (String[] e : entries) {
                z.putNextEntry(new ZipEntry(e[0]));
                z.write(e[1].getBytes(StandardCharsets.UTF_8));
                z.closeEntry();
            }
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

    private static int check(String name, int got, int want) {
        if (got != want) {
            System.out.println("GpuTest: " + name + ": " + got + ", want " + want);
            return 1;
        }
        return 0;
    }

    private static int check(String name, boolean got, boolean want) {
        if (got != want) {
            System.out.println("GpuTest: " + name + ": " + got + ", want " + want);
            return 1;
        }
        return 0;
    }

    private static int check(String name, String got, String want) {
        if (got == null ? want != null : !got.equals(want)) {
            System.out.println("GpuTest: " + name + ": " + got + ", want " + want);
            return 1;
        }
        return 0;
    }
}
