// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.graphics.drawable.Icon;
import android.net.ConnectivityManager;
import android.net.wifi.WifiManager;
import android.os.Handler;
import android.net.Uri;
import android.os.IBinder;
import android.os.Looper;
import android.os.PowerManager;

import java.io.File;

/**
 * The firmware's download (FirmwareDownload) and then its install (FirmwareInstall), in the
 * foreground with a notification, so that they go on while the user is elsewhere and the
 * screen is off: they take a while.
 */
public final class DownloadService extends Service {
    static final String START = "dev.idroid.panel.download.START", PAUSE = "dev.idroid.panel.download.PAUSE",
            RECACHE = "dev.idroid.panel.download.RECACHE";
    private static final String CHANNEL = "download";
    private static final int NOTIFICATION = 1;

    private static FirmwareDownload running;  // main thread; also while the install runs
    private static volatile FirmwareInstall installing;
    private static volatile FirmwareRecache recaching;
    private static volatile boolean localRun;
    private static volatile boolean cancelled;
    // (V22) a RECACHE intent that arrived while the service was busy: the
    // worker runs it after the current work, instead of dropping it.
    private static volatile boolean recachePending;
    static boolean recachePending() { return recachePending; }
    static boolean localRunning() { return localRun; }
    static void startLocal(Context c, Uri uri) {
        c.startForegroundService(new Intent(c, DownloadService.class).setAction(START).setData(uri).addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION));
    }
    private final Handler main = new Handler(Looper.getMainLooper());
    private PowerManager.WakeLock wake;
    private WifiManager.WifiLock wifi;

    static void start(Context c) {
        c.startForegroundService(new Intent(c, DownloadService.class).setAction(START));
    }

    /** The installed cache prepared again (FirmwareRecache), before the next boot. */
    static void startRecache(Context c) {
        c.startForegroundService(new Intent(c, DownloadService.class).setAction(RECACHE));
    }

    static void pause(Context c) {
        c.startService(new Intent(c, DownloadService.class).setAction(PAUSE));
    }

    static boolean running() {
        return running != null;
    }

    static boolean installing() {
        return installing != null;
    }

    static boolean recaching() {
        return recaching != null;
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        String action = intent == null ? null : intent.getAction();
        if (PAUSE.equals(action)) {
            recachePending = false;  // (V22) a pause cancels queued work too
            if (localRun) { cancelled = true; if (installing != null) installing.stop(); return START_NOT_STICKY; }
            if (installing != null) return START_NOT_STICKY;  // it would start over: it goes on
            if (recaching != null) { recaching.stop(); return START_NOT_STICKY; }
            if (running != null) running.stop();
            else stopSelf();
            return START_NOT_STICKY;
        }
        startForeground(NOTIFICATION, notification());
        if (running != null) {
            // (V22) a RECACHE intent that arrives while a download or
            // install runs is queued, not dropped: the worker runs it
            // after the current work, instead of the boot waiting 30 s
            // for a pickup that never comes.
            if (RECACHE.equals(action)) recachePending = true;
            return START_NOT_STICKY;
        }
        final FirmwareDownload d = new FirmwareDownload(this);
        running = d;
        final Uri local = intent == null ? null : intent.getData();
        final boolean recache = RECACHE.equals(action);
        localRun = local != null;
        cancelled = false;
        wake = getSystemService(PowerManager.class).newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "iDroid:download");
        wake.acquire();
        wifi = getSystemService(WifiManager.class).createWifiLock(WifiManager.WIFI_MODE_FULL_HIGH_PERF, "iDroid:download");
        if (local == null) wifi.acquire();
        new Thread(() -> {
            try {
                if (recache) {
                    runRecache();
                } else if (local != null) {
                    installing = new FirmwareInstall(this, local);
                    if (!cancelled && !Kernel.hasFirmware(this)) installing.run();
                } else {
                    if (!FirmwareDownload.downloaded(this)) d.run();
                    else FirmwareDownload.status.phase = FirmwareDownload.Phase.DONE;
                    if (FirmwareDownload.status.phase == FirmwareDownload.Phase.DONE && !Kernel.hasFirmware(this)) {
                        installing = new FirmwareInstall(this);
                        installing.run();
                    }
                }
                // (V22) a RECACHE that arrived while this work ran: run
                // it now, before the service stops. A loop, not a single
                // check — another RECACHE may arrive while this one runs.
                while (recachePending) {
                    recachePending = false;
                    runRecache();
                }
            } finally {
                main.post(() -> {
                    running = null;
                    installing = null;
                    recaching = null;
                    localRun = false;
                    if (wake.isHeld()) wake.release();
                    if (wifi.isHeld()) wifi.release();
                    stopForeground(STOP_FOREGROUND_REMOVE);
                    stopSelf();
                });
            }
        }, "firmware download").start();
        main.postDelayed(update, 1000);
        return START_NOT_STICKY;
    }

    /**
     * The installed cache prepared again, before the next boot (MainActivity waits for
     * it). Only the cryptex member is fetched where it is missing — the install deletes
     * the images after its use, so the firmware directory holds only the device tree —
     * never the system image, and only on an unmetered connection: a 2.4 GB download on
     * mobile data is not started on the user's behalf. A cryptex fetched only for this
     * is deleted afterwards, as the install deletes the images after its use.
     */
    private void runRecache() {
        FirmwareRecache.status.phase = FirmwareRecache.Phase.RUNNING;
        FirmwareRecache.status.step = -1;
        FirmwareRecache.status.done = 0;
        FirmwareRecache.status.rate = 0;
        FirmwareRecache.status.error = null;
        if (Kernel.running()) {
            failRecache(getString(R.string.reprepare_running));
            return;
        }
        if (Kernel.liveIkernel()) {
            // A boot whose panel stopped answering is still a live iOS:
            // swapping the cache under it would skew dyld between processes.
            failRecache(getString(R.string.reprepare_running));
            return;
        }
        if (!CacheFormat.needsRecache(this)) {
            FirmwareRecache.status.phase = FirmwareRecache.Phase.DONE;
            return;
        }
        // (V17) the re-prepare rewrites the cache in place: it needs about
        // twice the cache's size free (the new files beside the old ones).
        // Check before starting, so a full disk fails here with a clear
        // message instead of half way through the rewrite.
        long need = dirSize(new File(Kernel.home(this), CacheFormat.CACHE_REL)) * 2;
        long free = Setup.freeStorage(this);
        if (free < need) {
            failRecache(getString(R.string.reprepare_no_space, Setup.bytes(need), Setup.bytes(free)));
            return;
        }
        boolean hadCryptex = FirmwareDownload.hasCryptex(this);
        if (!hadCryptex) {
            if (noNetwork()) {
                failRecache(getString(R.string.reprepare_no_network));
                return;
            }
            if (metered()) {
                failRecache(getString(R.string.reprepare_metered));
                return;
            }
            new FirmwareDownload(this).runOnly(FirmwareDownload.CRYPTEX);
            if (FirmwareDownload.status.phase != FirmwareDownload.Phase.DONE) {
                failRecache(FirmwareDownload.status.phase == FirmwareDownload.Phase.PAUSED
                        ? getString(R.string.reprepare_paused)
                        : getString(R.string.reprepare_download_failed,
                                FirmwareDownload.status.error != null ? FirmwareDownload.status.error : "?"));
                return;
            }
        }
        recaching = new FirmwareRecache(this);
        boolean ok = recaching.run();
        if (ok && !hadCryptex) FirmwareDownload.file(this, FirmwareDownload.CRYPTEX).delete();
        if (!ok && FirmwareRecache.status.phase == FirmwareRecache.Phase.IDLE)
            failRecache(getString(R.string.reprepare_paused));  // stopped: run() leaves IDLE
    }

    private void failRecache(String error) {
        FirmwareRecache.status.error = error;
        FirmwareRecache.status.phase = FirmwareRecache.Phase.FAILED;
    }

    /** The bytes a directory tree holds (its files, not the directory entries). (V17) */
    private static long dirSize(File dir) {
        long size = 0;
        File[] children = dir.listFiles();
        if (children == null) return 0;
        for (File child : children) {
            if (child.isDirectory()) size += dirSize(child);
            else size += child.length();
        }
        return size;
    }

    private boolean noNetwork() {
        ConnectivityManager cm = getSystemService(ConnectivityManager.class);
        return cm == null || cm.getActiveNetwork() == null;
    }

    private boolean metered() {
        ConnectivityManager cm = getSystemService(ConnectivityManager.class);
        return cm != null && cm.isActiveNetworkMetered();
    }

    private final Runnable update = new Runnable() {
        @Override
        public void run() {
            if (running == null) return;
            getSystemService(NotificationManager.class).notify(NOTIFICATION, notification());
            main.postDelayed(this, 1000);
        }
    };

    private Notification notification() {
        NotificationManager nm = getSystemService(NotificationManager.class);
        nm.createNotificationChannel(new NotificationChannel(CHANNEL, getString(R.string.notification_channel),
                NotificationManager.IMPORTANCE_LOW));
        FirmwareDownload.Status s = FirmwareDownload.status;
        boolean install = installing != null;
        boolean recache = recaching != null;
        String text;
        int permille;
        if (recache) {
            FirmwareRecache.Status r = FirmwareRecache.status;
            if (s.phase == FirmwareDownload.Phase.DOWNLOADING || s.phase == FirmwareDownload.Phase.CONNECTING
                    || s.phase == FirmwareDownload.Phase.VERIFYING || s.phase == FirmwareDownload.Phase.WAITING) {
                // The cryptex, the cache's source, on its way (only where it was missing).
                permille = (int) (s.done * 1000 / FirmwareDownload.CRYPTEX_SIZE);
                text = getString(R.string.reprepare_download) + " · "
                        + getString(R.string.firmware_progress, Setup.bytes(s.done), Setup.bytes(FirmwareDownload.CRYPTEX_SIZE));
                if (s.phase == FirmwareDownload.Phase.DOWNLOADING && s.speed > 0)
                    text += " · " + getString(R.string.firmware_speed, Setup.bytes((long) s.speed),
                            Setup.duration(this, (long) ((FirmwareDownload.CRYPTEX_SIZE - s.done) / s.speed)));
            } else {
                permille = (int) (r.done * 1000 / FirmwareRecache.total());
                text = SetupActivity.recacheStep(this) + " · " + permille / 10 + " %";
                if (r.rate > 0)
                    text += " · " + getString(R.string.time_left, Setup.duration(this, (long) ((FirmwareRecache.total() - r.done) / r.rate)));
            }
        } else if (install) {
            FirmwareInstall.Status i = FirmwareInstall.status;
            permille = (int) (i.done * 1000 / FirmwareInstall.total());
            text = SetupActivity.installStep(this) + " · " + permille / 10 + " %";
            if (i.rate > 0)
                text += " · " + getString(R.string.time_left, Setup.duration(this, (long) ((FirmwareInstall.total() - i.done) / i.rate)));
        } else {
            permille = (int) (s.done * 1000 / FirmwareDownload.total(this));
            text = getString(R.string.firmware_progress, Setup.bytes(s.done), Setup.bytes(FirmwareDownload.total(this)));
            if (s.phase == FirmwareDownload.Phase.DOWNLOADING && s.speed > 0)
                text += " · " + getString(R.string.firmware_speed, Setup.bytes((long) s.speed),
                        Setup.duration(this, (long) ((FirmwareDownload.total(this) - s.done) / s.speed)));
        }
        PendingIntent open = PendingIntent.getActivity(this, 0, new Intent(this, SetupActivity.class)
                        .addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP | Intent.FLAG_ACTIVITY_SINGLE_TOP),
                PendingIntent.FLAG_IMMUTABLE);
        PendingIntent pause = PendingIntent.getService(this, 1,
                new Intent(this, DownloadService.class).setAction(PAUSE), PendingIntent.FLAG_IMMUTABLE);
        Notification.Builder b = new Notification.Builder(this, CHANNEL)
                .setSmallIcon(R.drawable.ic_launcher_monochrome)
                .setContentTitle(Device.current(this).words(getString(recache ? R.string.notification_title_reprepare
                        : install ? R.string.notification_title_install : R.string.notification_title)))
                .setContentText(text)
                .setProgress(1000, permille, false)
                .setOngoing(true)
                .setOnlyAlertOnce(true)
                .setContentIntent(open);
        if (!install || localRun || recache)
            b.addAction(new Notification.Action.Builder(
                    Icon.createWithResource(this, R.drawable.ic_launcher_monochrome),
                    getString(R.string.firmware_pause), pause).build());
        return b.build();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
