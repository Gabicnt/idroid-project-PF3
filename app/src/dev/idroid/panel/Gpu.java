// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.hardware.display.DisplayManager;
import android.util.Log;
import android.view.Display;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Enumeration;
import java.util.List;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/**
 * Hardware rendering (gpu/README.md): the GPU's host, a process of this app beside iOS's.
 * The package carries it as three native libraries, the one place an app may execute a
 * file from: libgpuhost.so (gpu-host), libreims_vgpu.so (the library it holds the device
 * of) and libreims_vgpu_compile.so (the library's shader compile helper). iOS's side, the
 * Metal bundle, is among the package's assets and goes into the root at every boot, so
 * the two ends are always of one build.
 */
final class Gpu {
    private static final String TAG = "iDroid";
    /** The host's socket, in the abstract namespace: this app's processes alone may connect. */
    private static final String SOCKET = "@dev.idroid.panel.gpu";
    /** The Metal bundle: the phone's, and the same marked as watchOS's for the watch. */
    private static final String BUNDLE = "assets/gpu/reims-graphics.bundle/";
    private static final String WATCH_BUNDLE = "assets/gpu-watch/reims-graphics.bundle/";
    /** The GPU's host, as the package carries it. */
    static final String HOST = "libgpuhost.so";
    /**
     * The host's surface RAM, in MiB (gpu/host/gpu-host.cpp's default is the same):
     * 256 MiB holds 22 full-screen 1170x2532 surfaces, the Home screen and one app's
     * layers, tiles and front/back buffers at a heavy peak, with room for the surfaces
     * a burst leaves dying; past it a surface takes a file of its own and the GPU
     * copies it. 1024 MiB let a burst pin a gigabyte before anything fell back, and
     * the LMK killed the app instead (pf3.8.8).
     */
    static final int SURFACE_RAM_MIB = 256;
    static final String[] PROGRAMS = {HOST, "libreims_vgpu_compile.so", "libidroidrelay.so"};

    private Gpu() { }

    /** The GPU's host this app process started, if it is up; watched while a boot is live. */
    private static volatile Process host;
    /** The host's start, for starting it again where it died. */
    private static volatile Context hostContext;
    private static volatile File hostHome;
    /** Whether a host that dies is started again (cleared where the boot ends it on purpose). */
    private static volatile boolean watching;
    /** The boot the watcher serves: a new start replaces it, and the old watcher stands down. */
    private static volatile int generation;

    /** How many restarts in the window mean the host keeps dying and is left stopped. */
    private static final int MAX_RESTARTS = 3;
    private static final long RESTART_WINDOW_MS = 60_000;
    /** The restarts' times, a ring of the last MAX_RESTARTS, and how many there were. */
    private static final long[] restartTimes = new long[MAX_RESTARTS];
    private static int restartCount;

    /**
     * Mesa's Turnip and what loads it (scripts/build-gpu.sh driver; gpu/README.md), where the
     * package carries them: the driver the host takes, through libidroid_vulkan.so and
     * libadrenotools (gpu-host --driver), where the device's own is below metal2vulkan's floor,
     * as Qualcomm's for the Adreno 740 is (no shaderInt64).
     */
    static final String TURNIP = "libvulkan_freedreno.so";
    private static final String SHIM = "libidroid_vulkan.so";
    /** Beside the root: the driver the last host that took a device had, "turnip" or "system". */
    private static final String DRIVER = "gpu-driver";

    /**
     * Starts the host and returns ikernel's options for a boot that draws with it; none
     * where there is no host to start (a package built without it, a file `no-gpu` beside
     * the root, a GPU the library does not take): iOS then draws on the CPU. The driver the
     * last boot's host had is tried first, then the other, where the package carries Turnip.
     * The host is watched from here on: where it dies while a boot is live, it is started
     * again (below), so a boot does not silently lose its GPU to a host that went away.
     */
    static List<String> start(Context c, File home) {
        Process p = startHost(c, home);
        if (p == null) return Collections.emptyList();
        host = p;
        hostContext = c;
        hostHome = home;
        watching = true;
        restartCount = 0;  // a new boot's restarts are its own, not the last one's
        generation++;
        watchHost(generation);
        Log.i(TAG, "the GPU's host is up");
        return options(c, home);
    }

    /**
     * Stops watching the host: a host that ends from here on is ending on purpose (the
     * boot ends it in Kernel.killAll), not dying. The host itself is ended by killAll's
     * scan, as before; this only keeps the watcher from starting it again.
     */
    static void stop() {
        watching = false;
    }

    /**
     * Watches the host of `gen`: when it dies while a boot is live, starts it again,
     * unless it keeps dying. One watcher per start; an older one stands down where a
     * new start replaced the host it watched.
     */
    private static void watchHost(int gen) {
        Thread watcher = new Thread(() -> {
            for (;;) {
                Process current = host;
                if (current == null) return;
                int exit;
                try {
                    exit = current.waitFor();
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    return;
                }
                if (gen != generation || !watching) return;
                long now = System.currentTimeMillis();
                if (restartStorm(restartTimes, restartCount, now)) {
                    Log.w(TAG, "the GPU's host keeps dying: leaving it stopped (files/gpu-host.log)");
                    watching = false;
                    return;
                }
                restartTimes[restartCount % MAX_RESTARTS] = now;
                restartCount++;
                Log.w(TAG, "the GPU's host died (exit " + exit + "): starting it again");
                if (!watching) return;
                Process again = startHost(hostContext, hostHome);
                if (again == null) {
                    watching = false;
                    return;
                }
                // A new start meanwhile replaced this boot: the restarted host is
                // redundant, and the new boot has its own. (Its bind would have
                // failed where the new host already held the socket, so this is
                // the boot that came after the watcher, not a second host.)
                if (gen != generation || !watching) {
                    again.destroy();
                    return;
                }
                host = again;
                Log.i(TAG, "the GPU's host is up again");
            }
        }, "gpu-host-watch");
        watcher.setDaemon(true);
        watcher.start();
    }

    /**
     * Whether the host's restarts are a storm: MAX_RESTARTS of them, the oldest inside
     * the window. `ring` holds the last MAX_RESTARTS restart times, `count` how many
     * there were. Pure, for the host test: the clock here is the wall clock, which the
     * JVM test can read (Kernel.waitGone's Android clock is a stub there).
     */
    static boolean restartStorm(long[] ring, int count, long now) {
        if (count < MAX_RESTARTS) return false;
        return now - ring[(count - MAX_RESTARTS) % MAX_RESTARTS] < RESTART_WINDOW_MS;
    }

    /**
     * The host's arguments from the debug file's flags: the flags as given, with
     * -v where the file gives none, and --surface-ram SURFACE_RAM_MIB unless the
     * file names its own value (the host takes the last --surface-ram, so an
     * appended default would silently win over the debug value).
     */
    static List<String> hostArgs(List<String> flags) {
        List<String> args = new ArrayList<>(flags);
        if (args.isEmpty()) args.add("-v");
        boolean hasRam = false;
        for (String f : args) if ("--surface-ram".equals(f)) { hasRam = true; break; }
        if (!hasRam) {
            args.add("--surface-ram");
            args.add(Integer.toString(SURFACE_RAM_MIB));
        }
        return args;
    }

    /**
     * Starts the host and waits until it listens, or null where there is no host
     * to start or it does not listen in time. The last host's log is kept beside it as
     * gpu-host.log.prev, so a restart does not throw away what the dead host last said.
     * A debug file's bad flags must not cost the GPU: where the host does not start
     * on them, it is tried again on the defaults, and the bad line stays visible in
     * gpu-host.log.prev. The watcher restarts through here too, so a bad file cannot
     * burn its restarts either.
     */
    private static Process startHost(Context c, File home) {
        String libs = c.getApplicationInfo().nativeLibraryDir;
        File hostFile = new File(libs, HOST);
        if (!hostFile.exists() || new File(home, "no-gpu").exists()) return null;
        File dir = new File(home, "gpu"), log = new File(home, "gpu-host.log");
        new File(dir, "tmp").mkdirs();
        new File(dir, "mesa_shader_cache").mkdirs();
        try {
            int installed = installBundle(c, Device.current(c) == Device.WATCH ? WATCH_BUNDLE : BUNDLE,
                    new File(home, "root/System/Library/Extensions/reims-graphics.bundle"));
            if (installed == 0) {
                // The package carries no Metal bundle: the loader would still
                // restore the Metal compositor, and the window server would
                // die in a loop for want of a driver. Draw on the CPU.
                Log.e(TAG, "the package has no Metal bundle (assets/gpu/reims-graphics.bundle/): drawing on the CPU");
                return null;
            }
        } catch (IOException e) {
            Log.w(TAG, "no GPU's host: drawing on the CPU", e);
            return null;
        }
        List<String> fileFlags = Kernel.lines(new File(home, "gpu-host.args"));
        Process p = tryStartHost(c, home, hostFile, fileFlags);
        if (p == null && retryOnDefaults(fileFlags)) {
            Log.w(TAG, "the GPU's host did not start on gpu-host.args: starting it on the defaults");
            p = tryStartHost(c, home, hostFile, Collections.emptyList());
        }
        if (p == null) Log.w(TAG, "the GPU's host did not start (files/gpu-host.log): drawing on the CPU");
        return p;
    }

    /**
     * Whether a start that failed on the debug file's `fileFlags` is worth one
     * retry on the defaults: yes where the file gave flags (they may be the
     * reason it failed), no where there was no file (the defaults already
     * failed, and a second try on them would only waste the wait). Pure, for
     * the host test.
     */
    static boolean retryOnDefaults(List<String> fileFlags) {
        return !fileFlags.isEmpty();
    }

    /** One start attempt on `flags`: the process where it listens, null otherwise. */
    private static Process tryStartHost(Context c, File home, File hostFile, List<String> flags) {
        String libs = c.getApplicationInfo().nativeLibraryDir;
        File dir = new File(home, "gpu"), log = new File(home, "gpu-host.log");
        new File(dir, "tmp").mkdirs();
        try {
            File prev = new File(home, "gpu-host.log.prev");
            if (!log.renameTo(prev)) log.delete();
            for (boolean turnip : drivers(c, home)) {
                // The frames go to this app's window through the relay the package carries for a
                // host of another user (the development boot's): for this one it only connects.
                // For debugging, a file gpu-host.args beside the root, one argument a line: the
                // host's options in place of -v (--trace: a line for each command buffer), after
                // the driver's, so that they can change them. hostArgs() adds -v where the file
                // gives none, and --surface-ram unless the file names its own value (the host
                // takes the last --surface-ram, so an appended default never wins over the file).
                List<String> cmd = new ArrayList<>();
                cmd.add(hostFile.getPath());
                cmd.addAll(driver(c, turnip));
                cmd.addAll(hostArgs(flags));
                Collections.addAll(cmd, "--display", libs + "/libidroidrelay.so", SOCKET);
                long from = log.length();
                Process p = launch(cmd, dir, log);
                // It listens once it has its device: a moment where there is one.
                if (listens(p, log, from, SOCKET)) {
                    Log.i(TAG, "the GPU's host is up (" + (turnip ? "Turnip" : "the device's driver") + ")");
                    remember(c, home, turnip);
                    return p;
                }
                boolean ended = end(p);
                Log.w(TAG, "the GPU's host did not start with " + (turnip ? "Turnip" : "the device's driver"));
                // One that has not ended may still hold the socket: no other is tried.
                if (!ended) break;
            }
            Log.w(TAG, "the GPU's host did not start (files/gpu-host.log)");
        } catch (IOException | InterruptedException e) {
            Log.w(TAG, "no GPU's host", e);
        }
        return null;
    }

    enum Probe { YES, NO_HOST, REFUSED }

    /**
     * Can this device's GPU draw for iOS? The host is started as a boot starts it (without
     * the display, on a socket of its own) and asked nothing: it listens once the library
     * has taken the device. With the device's driver, then with Turnip where the package
     * carries it. A few seconds; not on the main thread.
     */
    static Probe probe(Context c) {
        File host = new File(c.getApplicationInfo().nativeLibraryDir, HOST);
        if (!host.exists()) return Probe.NO_HOST;
        File home = Kernel.home(c);
        File dir = new File(home, "gpu"), log = new File(home, "gpu-probe.log");
        new File(dir, "tmp").mkdirs();
        new File(dir, "mesa_shader_cache").mkdirs();
        log.delete();
        try {
            for (boolean turnip : drivers(c, null)) {
                List<String> cmd = new ArrayList<>();
                cmd.add(host.getPath());
                cmd.addAll(driver(c, turnip));
                Collections.addAll(cmd, "-v", SOCKET + "-probe");
                long from = log.length();
                Process p = launch(cmd, dir, log);
                boolean up = listens(p, log, from, SOCKET + "-probe");
                boolean ended = end(p);
                if (up) {
                    remember(c, home, turnip);
                    return Probe.YES;
                }
                if (!ended) break;
            }
            Log.w(TAG, "the GPU's host did not start (files/gpu-probe.log)");
        } catch (IOException | InterruptedException e) {
            Log.w(TAG, "the GPU's host did not start", e);
        }
        return Probe.REFUSED;
    }

    /**
     * The drivers to try, in order: false for the device's own, true for Turnip. Turnip only
     * where the package carries it; first where the last host that took a device had it, with
     * this package and this system (`home`'s record, stamped: an update of either can change
     * which driver takes the device, the device's own first again then; none given: the device's
     * own first).
     */
    private static List<Boolean> drivers(Context c, File home) {
        File libs = new File(c.getApplicationInfo().nativeLibraryDir);
        boolean carried = new File(libs, TURNIP).exists() && new File(libs, SHIM).exists();
        boolean last = carried && home != null
                && Kernel.lines(new File(home, DRIVER)).equals(java.util.Arrays.asList("turnip", stamp(c)));
        List<Boolean> order = new ArrayList<>();
        order.add(last);
        if (carried) order.add(!last);
        return order;
    }

    /**
     * The host's options for a driver: none for the device's own; for Turnip, --driver, and
     * Turnip's buffers uncompressed (TU_DEBUG=noubwc). What Turnip writes UBWC-compressed the
     * system's driver reads right only where both set TP_UBWC_FLAG_HINT alike, which the app
     * cannot read: where they differ (Mesa leaves it off for the Adreno 740, the system drivers of
     * recent firmware set it) SurfaceFlinger shows diamond-shaped black dots, worst while it
     * composites another app's window over this one on the GPU. Uncompressed, nothing depends on
     * the hint. gpu-host.args, after these, can turn compression back on where the firmware's
     * hint is known (docs/gpu/adreno-740-turnip.md).
     */
    private static List<String> driver(Context c, boolean turnip) {
        List<String> o = new ArrayList<>();
        if (!turnip) return o;
        Collections.addAll(o, "--env", "TU_DEBUG=noubwc", "--driver", c.getApplicationInfo().nativeLibraryDir);
        return o;
    }

    /** Records the driver that took the device, with this package's and this system's stamp. */
    private static void remember(Context c, File home, boolean turnip) {
        if (home == null) return;
        String record = (turnip ? "turnip" : "system") + "\n" + stamp(c) + "\n";
        try (OutputStream out = new FileOutputStream(new File(home, DRIVER))) {
            out.write(record.getBytes(java.nio.charset.StandardCharsets.UTF_8));
        } catch (IOException e) {
            Log.w(TAG, "cannot record the GPU's driver", e);
        }
    }

    /** This package's install (its last update) and this system's build, the drivers' both. */
    private static String stamp(Context c) {
        long installed = 0;
        try {
            installed = c.getPackageManager().getPackageInfo(c.getPackageName(), 0).lastUpdateTime;
        } catch (android.content.pm.PackageManager.NameNotFoundException e) {
            Log.w(TAG, "no package info", e);
        }
        return installed + " " + android.os.Build.FINGERPRINT;
    }

    /**
     * Ends a host that did not take the device, and waits for it, so that its socket is free for
     * the next: SIGTERM first, which ends a host that has not started at once (gpu-host.cpp,
     * exit_on_sigterm), then SIGKILL after 3 s, waited for 3 s more. False where it has not ended
     * then (inside a call to the GPU's driver, which a SIGKILL waits for): its socket may still be
     * taken, and the caller tries no other host, so that iOS boots on the CPU without waiting.
     */
    private static boolean end(Process p) throws InterruptedException {
        p.destroy();
        if (p.waitFor(3, java.util.concurrent.TimeUnit.SECONDS)) return true;
        p.destroyForcibly();
        return p.waitFor(3, java.util.concurrent.TimeUnit.SECONDS);
    }

    /** The host started in `dir`, its output added to `log`, its caches (compiled pipelines) under HOME. */
    private static Process launch(List<String> cmd, File dir, File log) throws IOException {
        ProcessBuilder b = new ProcessBuilder(cmd)
                .directory(dir)
                .redirectErrorStream(true)
                .redirectOutput(ProcessBuilder.Redirect.appendTo(log));
        b.environment().put("HOME", dir.getPath());
        b.environment().put("TMPDIR", new File(dir, "tmp").getPath());
        // The Turnip driver's own shader cache: Mesa writes its compiled
        // shaders here, so the next boot reuses them instead of compiling
        // cold. Left to Mesa's default the cache never appears on the
        // device (no mesa_shader_cache under files/gpu/.cache) and every
        // boot recompiles every shader from scratch. The probe's host and
        // the real host share this one persistent cache.
        b.environment().put("MESA_SHADER_CACHE_DIR",
                new File(dir, "mesa_shader_cache").getPath());
        return b.start();
    }

    /**
     * Whether the host listens on `socket` within 15 s, once it has its device, and is still
     * running then. A host that ends, even after saying it listens, or a driver the library
     * refuses (which it says, and then ends), is no. `from`: the log's length before the host
     * started, so that only its own output counts, however fast it comes.
     */
    private static boolean listens(Process p, File log, long from, String socket)
            throws InterruptedException {
        String ready = "gpu-host: listening on " + socket + "\n";
        for (int i = 0; i < 150; i++) {
            // Its line first, then whether it runs: a host that ends after the line is no.
            boolean said = says(log, from, ready);
            if (!p.isAlive()) return false;
            if (said) return true;
            Thread.sleep(100);
        }
        return false;
    }

    /**
     * The Turnip driver (Mesa) bundled with the app, if any: a libvulkan_*.so
     * among the package's native libraries (scripts/build-apk.sh puts the
     * driver there; team GPU builds it). Null where no driver is bundled.
     */
    static File turnipDriver(Context c) {
        File libs = new File(c.getApplicationInfo().nativeLibraryDir);
        File[] all = libs.listFiles();
        if (all == null) return null;
        for (File f : all) {
            String n = f.getName();
            if (n.startsWith("libvulkan_") && n.endsWith(".so")) return f;
        }
        return null;
    }

    static boolean turnipBundled(Context c) {
        return turnipDriver(c) != null;
    }

    /** What scripts/boot-gpu.sh gives ikernel, and why, is said there. */
    private static List<String> options(Context c, File home) {
        List<String> o = new ArrayList<>();
        Collections.addAll(o, "--gpu", SOCKET);
        File cameraProvider = new File(home, "root/System/Library/MediaCapture/ISP.mediacapture");
        if (!cameraProvider.isFile())
            Collections.addAll(o, "--gpu-not", "cameracaptured");
        Collections.addAll(o, "--guest-env", "CA_DISABLE_PRECOMPILED_PIPELINES=1",
                "--guest-env", "CA_DISABLE_COMPRESSED_CG_IMAGES=1",
                "--guest-env", "RB_DISABLE_GPU=1",
                "--guest-env", "CA_DISABLE_COMPUTE_BLUR=1",
                "--guest-env", "CA_DISABLE_BACKDROP_COMPUTE=1");
        // iOS draws as often as this screen refreshes at its fastest, up to
        // 60 Hz: the Metal-to-Vulkan path cannot sustain more (a 120 Hz phone
        // makes iOS target 120 frames a second, each with 8 ms to draw, so
        // frames queue, presents time out and fall back to the CPU scan, and
        // the picture freezes — the stutter the user sees). A steady 60 is
        // better than a stuttering 120 target.
        float fastest = 0;
        Display d = c.getSystemService(DisplayManager.class).getDisplay(Display.DEFAULT_DISPLAY);
        if (d != null) for (Display.Mode m : d.getSupportedModes()) fastest = Math.max(fastest, m.getRefreshRate());
        if (Math.round(fastest) > 60) Collections.addAll(o, "--refresh", "60");
        return o;
    }

    /** The bundle's files out of the package into `to`, where they differ. */
    private static int installBundle(Context c, String from, File to) throws IOException {
        try (ZipFile apk = new ZipFile(c.getApplicationInfo().sourceDir)) {
            return installBundle(apk, from, to);
        }
    }

    /**
     * The bundle's files out of an opened package into `to`, where they differ;
     * returns how many are in place. Zero means the package carries no bundle
     * at all — the caller must not start the GPU's host on that.
     */
    static int installBundle(ZipFile apk, String from, File to) throws IOException {
        int installed = 0;
        for (Enumeration<? extends ZipEntry> all = apk.entries(); all.hasMoreElements(); ) {
            ZipEntry e = all.nextElement();
            if (e.isDirectory() || !e.getName().startsWith(from)) continue;
            File f = new File(to, e.getName().substring(from.length()));
            if (!f.getCanonicalPath().startsWith(to.getCanonicalPath() + File.separator)) continue;
            f.getParentFile().mkdirs();
            try (InputStream in = apk.getInputStream(e)) {
                byte[] bytes = readAll(in);
                if (f.exists() && f.length() == bytes.length && java.util.Arrays.equals(bytes, readAll(f))) {
                    installed++;
                    continue;
                }
                // A new file, not the old one written over: a process that has it mapped keeps its own.
                File fresh = new File(f.getPath() + ".new");
                try (OutputStream out = new FileOutputStream(fresh)) {
                    out.write(bytes);
                }
                if (!fresh.renameTo(f)) throw new IOException("cannot put " + f + " in place");
                installed++;
            }
        }
        return installed;
    }

    private static byte[] readAll(InputStream in) throws IOException {
        java.io.ByteArrayOutputStream all = new java.io.ByteArrayOutputStream();
        byte[] buf = new byte[65536];
        for (int n; (n = in.read(buf)) > 0; ) all.write(buf, 0, n);
        return all.toByteArray();
    }

    private static byte[] readAll(File f) throws IOException {
        try (InputStream in = new java.io.FileInputStream(f)) {
            return readAll(in);
        }
    }

    /** Whether `log`, from byte `from` on (its first 64 KiB of that), says `what`. */
    private static boolean says(File log, long from, String what) {
        try (RandomAccessFile r = new RandomAccessFile(log, "r")) {
            r.seek(Math.min(from, r.length()));
            byte[] b = new byte[(int) Math.min(r.length() - r.getFilePointer(), 65536)];
            r.readFully(b);
            return new String(b, java.nio.charset.StandardCharsets.ISO_8859_1).contains(what);
        } catch (IOException e) {
            return false;
        }
    }
}
