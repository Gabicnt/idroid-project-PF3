// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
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
            failures += check("no bundle: count", Gpu.installBundle(apk, "assets/gpu/reims-graphics.bundle/", to), 0);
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
            failures += check("with bundle: count", Gpu.installBundle(apk, "assets/gpu/reims-graphics.bundle/", to), 2);
        }
        failures += check("with bundle: Info.plist", read(new File(to, "Info.plist")), "plist");
        failures += check("with bundle: nested driver", read(new File(to, "Metal.bundle/driver")), "driver");

        // Installing again over identical files still counts them as in place.
        try (ZipFile apk = new ZipFile(withBundle)) {
            failures += check("reinstall: count", Gpu.installBundle(apk, "assets/gpu/reims-graphics.bundle/", to), 2);
        }

        // A changed file is rewritten.
        write(new File(to, "Info.plist"), "old");
        try (ZipFile apk = new ZipFile(withBundle)) {
            failures += check("changed file: count", Gpu.installBundle(apk, "assets/gpu/reims-graphics.bundle/", to), 2);
        }
        failures += check("changed file: rewritten", read(new File(to, "Info.plist")), "plist");

        // An entry escaping the bundle directory is skipped, not installed.
        File traversal = new File(tmp, "traversal.apk");
        zip(traversal, new String[][]{{"assets/gpu/reims-graphics.bundle/../../evil.txt", "evil"}});
        File to2 = new File(tmp, "bundle2");
        try (ZipFile apk = new ZipFile(traversal)) {
            failures += check("traversal: count", Gpu.installBundle(apk, "assets/gpu/reims-graphics.bundle/", to2), 0);
        }
        failures += check("traversal: nothing escapes", new File(tmp, "evil.txt").exists(), false);

        // The restart storm: three restarts with the oldest inside 60 s is a storm;
        // fewer, or an oldest outside the window, is not. The ring wraps: after five
        // restarts the oldest of the last three is the third, not the first.
        long[] none = new long[3];
        failures += check("storm: no restarts", Gpu.restartStorm(none, 0, 100000), false);
        failures += check("storm: two restarts", Gpu.restartStorm(new long[]{0, 1000, 0}, 2, 2000), false);
        failures += check("storm: three in 59 s",
                Gpu.restartStorm(new long[]{0, 1000, 2000}, 3, 59999), true);
        failures += check("storm: three in 60 s",
                Gpu.restartStorm(new long[]{0, 1000, 2000}, 3, 60000), false);
        failures += check("storm: three in 61 s",
                Gpu.restartStorm(new long[]{0, 1000, 2000}, 3, 61000), false);
        failures += check("storm: five, oldest of last three in 59 s",
                Gpu.restartStorm(new long[]{3000, 4000, 2000}, 5, 61999), true);
        failures += check("storm: five, oldest of last three in 60 s",
                Gpu.restartStorm(new long[]{3000, 4000, 2000}, 5, 62000), false);

        // The host's arguments: no debug file means -v and the 256 MiB surface
        // RAM; a debug file keeps its flags and gains the surface RAM unless it
        // names its own value (which is kept, once).
        List<String> noFile = Gpu.hostArgs(new ArrayList<>());
        failures += check("args: empty has -v", noFile.contains("-v"), true);
        failures += check("args: empty has --surface-ram", noFile.contains("--surface-ram"), true);
        failures += check("args: empty surface RAM is 256",
                noFile.get(noFile.indexOf("--surface-ram") + 1), "256");
        List<String> traced = Gpu.hostArgs(new ArrayList<>(Arrays.asList("--trace")));
        failures += check("args: --trace kept", traced.contains("--trace"), true);
        failures += check("args: --trace gains --surface-ram", traced.contains("--surface-ram"), true);
        failures += check("args: --trace surface RAM is 256",
                traced.get(traced.indexOf("--surface-ram") + 1), "256");
        List<String> own = Gpu.hostArgs(new ArrayList<>(Arrays.asList("--surface-ram", "512")));
        failures += check("args: own value kept", own.get(own.indexOf("--surface-ram") + 1), "512");
        failures += check("args: no second --surface-ram",
                own.indexOf("--surface-ram") == own.lastIndexOf("--surface-ram"), true);

        // The fallback: a start that failed on the debug file's flags is retried
        // on the defaults; a start that failed on the defaults (no file) is not
        // retried on them again. A bad gpu-host.args must not cost the GPU.
        failures += check("fallback: file flags retry",
                Gpu.retryOnDefaults(Arrays.asList("-v", "--env", "MESA_SHADER_CACHE_SHOW_STATS=true")), true);
        failures += check("fallback: one flag retries",
                Gpu.retryOnDefaults(Arrays.asList("--trace")), true);
        failures += check("fallback: no file does not retry",
                Gpu.retryOnDefaults(new ArrayList<>()), false);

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
