// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;

import java.io.File;
import java.io.IOException;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.file.Files;

/**
 * iOS on this device: ikernel (the native library libikernel.so of this package, an
 * executable) running the firmware in the app's data directory, launchd first. Its
 * processes are children of the app's process and share its identity and sandbox. So is
 * the GPU's host (Gpu), started before them where the device has a GPU for it.
 */
final class Kernel {
    private static final String TAG = "iDroid";
    private static final long PANEL_GONE_MS = 5000;  // for a killed system's panel link to close
    private static Process process;  // the first ikernel process (launchd), if this app process started it

    enum State { NO_FIRMWARE, RUNNING, FAILED }

    private Kernel() { }

    /** The directory of the device the app is now (Device): files/ for the phone. */
    static File home(Context c) {
        return Device.current(c).home(c);
    }

    /** Is the firmware's root file system in place (scripts/demo.sh puts it there)? */
    static boolean hasFirmware(Context c) {
        return new File(home(c), "root/sbin/launchd").exists();
    }

    /** Is iOS running, from this app process's boot or an earlier one's? */
    static boolean running() {
        return (process != null && process.isAlive()) || panelAnswers();
    }

    /** Boots iOS unless it is running already (from this or an earlier app process). */
    static synchronized State boot(Context c) {
        File home = home(c);
        RootSwap.recover(new File(home, "root")); // a stopped install's swap, put back
        if (!hasFirmware(c)) return State.NO_FIRMWARE;
        if (process != null && process.isAlive()) return State.RUNNING;
        if (panelAnswers()) return State.RUNNING;
        if (liveYoungIkernel()) return State.RUNNING;  // a boot this app did not start, still starting up
        killAll();  // what is left of a boot that no longer serves the panel
        HomeReady.forget(c);  // the new system says again when its Home Screen is up
        new File(home, "ikernel.exit").delete();  // the last boot's death, if any: this boot's watcher writes its own
        // The last boot's log is kept beside it as ikernel.log.prev, as Gpu.startHost
        // does for gpu-host.log: ProcessBuilder truncates ikernel.log on start, so
        // without this a boot the system killed (low-memory killer, app killed whole)
        // leaves no tail behind — its watcher died with the app, and ikernel.exit
        // was never written. The .prev file survives the app's death: it lives in
        // the app's files directory, and the next boot only renames it, never reads it.
        File prev = new File(home, "ikernel.log.prev");
        File log = new File(home, "ikernel.log");
        if (!log.renameTo(prev)) log.delete();
        String ikernel = c.getApplicationInfo().nativeLibraryDir + "/libikernel.so";
        java.util.List<String> cmd = new java.util.ArrayList<>();
        cmd.add(ikernel);
        cmd.add("--root");
        cmd.add(new File(home, "root").getPath());
        cmd.add("--battery-socket");
        cmd.add(BatteryLink.socketPath(c).getPath());
        GuestFiles.install(c, new File(home, "root"));  // the speaker's driver, the app installer, an 8-bit framebuffer
        // Hardware rendering, where the GPU's host starts.
        boolean phone = Device.current(c) == Device.PHONE;
        java.util.List<String> gpu = Gpu.start(c, home);
        cmd.addAll(gpu);
        if (phone && gpu.isEmpty()) {
            // Drawn on the CPU, going Home from an app can abort backboardd ("found !=
            // slist->end ()", push_surface, ogl-context.cpp, under
            // CA::OGL::AsynchronousNode::retain_surface), and SpringBoard starts again. It
            // depends on timing: a Pixel 6 whose shared cache traps on few PAC instructions
            // aborts every time, the same phone kept busy does not. Without Core Animation's
            // asynchronous layers the path is not taken. Like the GPU's options this is a
            // --guest-env: one of ikernel's 16, not given to the programs --only leaves out,
            // and replaced by a later one of the same name in ikernel.args.
            cmd.add("--guest-env");
            cmd.add("CA_DISABLE_ASYNCHRONOUS=1");
        }
        cmd.addAll(lines(new File(home, "ikernel.args")));
        java.util.List<String> program = lines(new File(home, "ikernel.run"));
        if (program.isEmpty()) cmd.add("/sbin/launchd"); else cmd.addAll(program);
        try {
            process = new ProcessBuilder(cmd)
                    .directory(home)
                    .redirectErrorStream(true)
                    .redirectOutput(new File(home, "ikernel.log"))
                    .start();
            watchProcess(process, home);  // its death, when it comes, leaves a reason
            Log.i(TAG, "booted: " + ikernel);
            return State.RUNNING;
        } catch (IOException e) {
            Log.e(TAG, "cannot start ikernel", e);
            return State.FAILED;
        }
    }

    /**
     * Watches the ikernel this boot started: when it ends while still this boot's, says
     * why (logcat and files/ikernel.exit), so a guest that dies without a log line — killed
     * by the system's low-memory killer, a segfault — still leaves a reason. A process
     * replaced by a new boot, or ended on purpose by shutdown(), is not reported: by then
     * `process` is another process, or null. The exit value is the JDK's: a process killed
     * by a signal reports 128 + the signal.
     */
    private static void watchProcess(Process p, File home) {
        Thread watcher = new Thread(() -> {
            int exit;
            try {
                exit = p.waitFor();
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                return;
            }
            if (process != p) return;  // replaced, or ended on purpose
            String report = "ikernel ended: exit " + exit + " (" + exitMeaning(exit) + ")";
            Log.w(TAG, report);
            try {
                java.nio.file.Files.write(new File(home, "ikernel.exit").toPath(),
                        (report + "\n").getBytes(java.nio.charset.StandardCharsets.UTF_8));
            } catch (IOException e) {
                Log.w(TAG, "cannot write ikernel.exit", e);
            }
        }, "ikernel-watch");
        watcher.setDaemon(true);
        watcher.start();
    }

    /** What an ikernel exit value means, in plain words. Pure, for the host test. */
    static String exitMeaning(int exit) {
        if (exit == 0) return "exited normally";
        if (exit >= 128) {
            switch (exit - 128) {
                case 9: return "killed by signal 9 (SIGKILL) — most likely the system's low-memory killer";
                case 11: return "killed by signal 11 (SIGSEGV, a segfault)";
                case 6: return "killed by signal 6 (SIGABRT, an abort)";
                case 15: return "killed by signal 15 (SIGTERM, ended on purpose)";
                default: return "killed by signal " + (exit - 128);
            }
        }
        return "exited with code " + exit;
    }

    /**
     * For debugging, two files beside the root, absent normally, one argument per line:
     * ikernel.args, options for ikernel (tracing and the like), and ikernel.run, a guest
     * program and its arguments to run instead of launchd (a test, in the app's sandbox).
     * (A third, gpu-host.args, is the GPU's host's: Gpu.)
     */
    static java.util.List<String> lines(File f) {
        java.util.List<String> args = new java.util.ArrayList<>();
        if (!f.exists()) return args;
        try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader(f))) {
            for (String line; (line = r.readLine()) != null; )
                if (!line.trim().isEmpty()) args.add(line.trim());
        } catch (IOException e) {
            Log.w(TAG, "cannot read " + f, e);
        }
        return args;
    }

    /**
     * Makes the app another device: the one that runs is powered off and the choice is kept,
     * both under boot's lock, so a boot asked for meanwhile (an activity that came back while
     * the switch ran) waits and then starts the new device, never the old one again, and
     * never takes the old one's last moments for the new one running.
     */
    static synchronized void switchTo(Context c, Device d) {
        killAll();
        process = null;
        // The processes are ending, not ended: until the old system's panel link is gone a
        // boot would take it for a running system of the new device and start nothing.
        long deadline = android.os.SystemClock.uptimeMillis() + PANEL_GONE_MS;
        while (panelAnswers() && android.os.SystemClock.uptimeMillis() < deadline)
            android.os.SystemClock.sleep(50);
        Device.select(c, d);
    }

    /** Powers the phone off: ends every guest process. */
    static synchronized void shutdown() {
        killAll();
        process = null;
    }

    private static boolean panelAnswers() {
        try (Socket s = new Socket()) {
            s.connect(new InetSocketAddress("127.0.0.1", PanelLink.PORT), 300);
            return true;
        } catch (IOException e) {
            return false;
        }
    }

    /**
     * How young a boot still counts as starting up, for adopting it (below): a healthy
     * boot answers the panel well within this (the first boot takes minutes to the Home
     * Screen), and a boot older than this whose panel still does not answer is wedged.
     */
    private static final long BOOT_ADOPT_MS = 10 * 60 * 1000;

    /**
     * A boot still starting up, left by an app process that is gone: a live ikernel
     * process younger than BOOT_ADOPT_MS. The panel does not answer until the guest's
     * display stack is up, so without this a fresh app process in that window would
     * killAll() a healthy boot — the app's process dying does not kill its children.
     * A dead boot leaves no ikernel process (ikernel ends with launchd), so this does
     * not mistake a boot that died for one in progress; and a boot older than the
     * bound, whose panel still does not answer, is killed and rebooted as before.
     */
    private static boolean liveYoungIkernel() {
        double uptime = uptime();
        if (uptime < 0) return false;
        for (int pid : ikernelPids(new File("/proc"), android.os.Process.myPid()))
            if (isYoung(pid, uptime)) return true;
        return false;
    }

    /**
     * Any ikernel process at all, of any age: liveYoungIkernel only sees a boot
     * still starting up, but a wedged boot whose panel stopped answering is
     * still a live iOS, and the recache must not swap the cache directory
     * under it (DownloadService).
     */
    static boolean liveIkernel() {
        return !ikernelPids(new File("/proc"), android.os.Process.myPid()).isEmpty();
    }

    /** The ikernel processes under `proc`, whatever their age (not this process). */
    static java.util.List<Integer> ikernelPids(File proc, int self) {
        java.util.List<Integer> pids = new java.util.ArrayList<>();
        File[] entries = proc.listFiles();
        if (entries == null) return pids;
        for (File e : entries) {
            int pid;
            try {
                pid = Integer.parseInt(e.getName());
            } catch (NumberFormatException x) {
                continue;
            }
            if (pid == self) continue;
            try {
                String exe = Files.readSymbolicLink(new File(e, "exe").toPath()).toString();
                if (exe.endsWith("/libikernel.so")) pids.add(pid);
            } catch (IOException | RuntimeException x) {
                // not ours, or gone
            }
        }
        return pids;
    }

    /** The seconds since the device booted, or -1 where /proc/uptime cannot be read. */
    private static double uptime() {
        try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader("/proc/uptime"))) {
            String line = r.readLine();
            if (line == null) return -1;
            return Double.parseDouble(line.split(" ")[0]);
        } catch (IOException | RuntimeException e) {
            return -1;
        }
    }

    private static boolean isYoung(int pid, double uptime) {
        try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader("/proc/" + pid + "/stat"))) {
            String line = r.readLine();
            return line != null && isYoung(line, uptime);
        } catch (IOException e) {
            return false;
        }
    }

    /**
     * Is this process younger than BOOT_ADOPT_MS? Its start time is /proc/PID/stat's 22nd
     * field, in clock ticks since the boot (USER_HZ is 100 on Android's arm64 kernels).
     * Pure, for the host test: the stat line and the uptime in seconds. The comm field
     * (in parentheses, and it may hold spaces and parentheses itself) is skipped by
     * taking the last closing paren.
     */
    static boolean isYoung(String stat, double uptimeSecs) {
        int close = stat.lastIndexOf(')');
        if (close < 0) return false;
        String[] f = stat.substring(close + 1).trim().split("\\s+");
        // f[0] is field 3 (state); the start time is field 22.
        if (f.length < 20) return false;
        try {
            double started = Long.parseLong(f[19]) / 100.0;
            return (uptimeSecs - started) * 1000 < BOOT_ADOPT_MS;
        } catch (RuntimeException e) {
            return false;
        }
    }

    /**
     * Every guest process is an ikernel process of this app (others are not visible in
     * /proc); the GPU's host and its helpers go with them.
     */
    /**
     * Ends what a boot left: iOS's processes at once, then the GPU's host with SIGTERM, which it
     * takes as a quiesce, writing its pipeline cache, so the next boot does not compile again what
     * this one did (seconds of stalls on a driver whose creates are slow). A host that has not
     * ended in HOST_EXIT_MS is killed. Not on the main thread: boot's callers run it on their own.
     */
    private static void killAll() {
        Gpu.stop();  // the watcher stands down before the host is ended on purpose
        File[] entries = new File("/proc").listFiles();
        if (entries == null) return;
        int self = android.os.Process.myPid();
        java.util.List<Integer> hosts = new java.util.ArrayList<>();
        java.util.List<Integer> killed = new java.util.ArrayList<>();
        for (File e : entries) {
            int pid;
            try {
                pid = Integer.parseInt(e.getName());
            } catch (NumberFormatException x) {
                continue;
            }
            if (pid == self) continue;
            try {
                String exe = Os.readlink("/proc/" + pid + "/exe");
                if (exe.endsWith("/libikernel.so")) {
                    android.os.Process.killProcess(pid);
                    killed.add(pid);
                } else if (exe.endsWith("/" + Gpu.HOST)) {
                    hosts.add(pid);
                } else {
                    for (String program : Gpu.PROGRAMS)
                        if (exe.endsWith("/" + program)) android.os.Process.killProcess(pid);
                }
            } catch (ErrnoException x) {
                // not ours, or gone
            }
        }
        for (int pid : hosts) {
            try {
                Os.kill(pid, android.system.OsConstants.SIGTERM);
            } catch (ErrnoException x) {
                // gone
            }
        }
        long deadline = android.os.SystemClock.uptimeMillis() + HOST_EXIT_MS;
        for (int pid : hosts) {
            while (new File("/proc/" + pid).exists() && android.os.SystemClock.uptimeMillis() < deadline) {
                try {
                    Thread.sleep(50);
                } catch (InterruptedException x) {
                    Thread.currentThread().interrupt();
                    break;
                }
            }
            if (new File("/proc/" + pid).exists()) android.os.Process.killProcess(pid);
        }
        // The killed ikernels must be gone before the next boot starts, or
        // the new one binds the panel port while the old one still holds it
        // and comes up with no panel at all.
        waitGone(killed, IKERNEL_EXIT_MS);
    }

    /**
     * How long a killed ikernel may take to leave /proc (killAll): SIGKILL
     * ends it at once, so this is only the time the kernel needs to reap
     * it. Best effort: a stuck pid only costs the wait, the boot goes on.
     */
    private static final long IKERNEL_EXIT_MS = 3000;

    /**
     * Waits (to deadlineMs) for every pid to leave /proc; true when all are
     * gone. Current time, not uptime: the host test runs this on the JVM,
     * where the Android clock is a stub that throws.
     */
    static boolean waitGone(java.util.List<Integer> pids, long deadlineMs) {
        long deadline = System.currentTimeMillis() + deadlineMs;
        for (int pid : pids) {
            while (new File("/proc/" + pid).exists() && System.currentTimeMillis() < deadline) {
                try {
                    Thread.sleep(50);
                } catch (InterruptedException x) {
                    Thread.currentThread().interrupt();
                    return false;
                }
            }
            if (new File("/proc/" + pid).exists()) return false;
        }
        return true;
    }

    /**
     * How long the GPU's host may take to write its caches and end (killAll): past its own quiesce
     * deadline (2.5 s, gpu-host.cpp's exit_on_sigterm), so that a quiesce that takes its whole
     * time still reaches the last write.
     */
    private static final long HOST_EXIT_MS = 3000;
}
