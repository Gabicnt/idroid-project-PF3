// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.util.Log;

import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.InputStreamReader;

/**
 * The installed root's shared cache prepared again, in place, from the cryptex image:
 * libfwprep.so (tools/fwprep, recache.go) takes the pristine cache out of the cryptex,
 * prepares it, and swaps only the cache directory into the root. The System volume, the
 * registry, the Data volume and the disk image are never touched — a full install would
 * remove the root and with it the user's data. Run by DownloadService before the boot,
 * when the cache's format is stale (CacheFormat); a run that stops part way leaves the
 * root as it was, and the next run tries again.
 */
final class FirmwareRecache {
    private static final String TAG = "iDroid";

    /**
     * The steps fwprep reports, with their weight in the whole (bytes it writes, or the
     * like): the cache unpacked from the cryptex, and the cache prepared. The cache's
     * weight is FirmwareInstall's for it.
     */
    private static final String[] STEPS = {"extract", "cache"};
    private static final long[] WEIGHTS = {1_500_000_000L, 1_500_000_000L};
    static final long TOTAL;
    static long total() { return TOTAL; }
    static {
        long t = 0;
        for (long w : WEIGHTS) t += w;
        TOTAL = t;
    }

    enum Phase { IDLE, RUNNING, DONE, FAILED }

    static final class Status {
        volatile Phase phase = Phase.IDLE;
        volatile int step = -1;     // index in STEPS
        volatile long done;         // in TOTAL's units
        volatile double rate;       // units a second, smoothed
        volatile String error;
    }

    static final Status status = new Status();

    private final Context context;
    private volatile Process process;
    private volatile boolean stopped;

    FirmwareRecache(Context c) {
        context = c.getApplicationContext();
    }

    /** The step under way, as its name in fwprep's terms, or null. */
    static String stepName() {
        int s = status.step;
        return s >= 0 && s < STEPS.length ? STEPS[s] : null;
    }

    void stop() {
        stopped = true;
        Process p = process;
        if (p != null) p.destroyForcibly();
    }

    /** Runs the re-prepare to its end; returns whether the cache is the new format's. */
    boolean run() {
        status.phase = Phase.RUNNING;
        status.step = -1;
        status.done = 0;
        status.rate = 0;
        status.error = null;
        File home = Kernel.home(context);
        String libs = context.getApplicationInfo().nativeLibraryDir;
        String lastError = null;
        try {
            ProcessBuilder b = new ProcessBuilder(libs + "/libfwprep.so", "recache",
                    "-firmware", FirmwareDownload.dir(context).getPath(),
                    "-root", new File(home, "root").getPath())
                    .directory(home)
                    .redirectError(new File(home, "fwprep.log"));
            process = b.start();
            if (stopped) process.destroyForcibly();
            long base = 0, sampleAt = System.nanoTime(), sampleDone = 0;
            boolean finished = false;
            try (BufferedReader r = new BufferedReader(new InputStreamReader(process.getInputStream()))) {
                for (String line; (line = r.readLine()) != null; ) {
                    String[] w = line.split(" ", 3);
                    if (w[0].equals("step") && w.length > 1) {
                        if (status.step >= 0) base += WEIGHTS[status.step];
                        status.step = indexOf(w[1]);
                        if (w[1].equals("done")) finished = true;
                        status.done = base;
                    } else if (w[0].equals("progress") && w.length > 2 && status.step >= 0) {
                        long a = Long.parseLong(w[1]), t = Long.parseLong(w[2].split(" ")[0]);
                        long weight = WEIGHTS[status.step];
                        // The extract reports bytes written; the cache "n of t" files.
                        long part = status.step == 0 ? Math.min(a, weight) : (t > 0 ? (long) (weight * ((double) a / t)) : 0);
                        status.done = base + part;
                    } else if (w[0].equals("error")) {
                        lastError = line.substring(6);
                    }
                    long now = System.nanoTime();
                    if (now - sampleAt >= 2_000_000_000L) {
                        double rate = (status.done - sampleDone) * 1e9 / (now - sampleAt);
                        status.rate = status.rate == 0 ? rate : 0.7 * status.rate + 0.3 * rate;
                        sampleAt = now;
                        sampleDone = status.done;
                    }
                }
            }
            int exit = process.waitFor();
            if (stopped) {
                status.phase = Phase.IDLE;
                return false;
            }
            if (exit != 0 || !finished) throw new IOException(lastError != null ? lastError : "fwprep exited with " + exit);
            status.done = total();
            status.phase = Phase.DONE;
            Log.i(TAG, "shared cache prepared again");
            return true;
        } catch (IOException | InterruptedException | RuntimeException e) {
            Log.e(TAG, "shared cache re-prepare failed (files/fwprep.log)", e);
            status.error = e.getMessage();
            status.phase = stopped ? Phase.IDLE : Phase.FAILED;
            return false;
        } finally {
            Process p = process;
            if (p != null && p.isAlive()) {
                p.destroyForcibly();
                try { p.waitFor(); } catch (InterruptedException e) { Thread.currentThread().interrupt(); }
            }
            process = null;
        }
    }

    private static int indexOf(String step) {
        for (int i = 0; i < STEPS.length; i++) if (STEPS[i].equals(step)) return i;
        return -1;
    }
}
