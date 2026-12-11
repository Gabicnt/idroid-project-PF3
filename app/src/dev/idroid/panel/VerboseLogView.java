// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.Typeface;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.io.IOException;
import java.util.ArrayDeque;
import java.util.List;

/**
 * The boot's logs instead of the splash screen: the verbose boot log, shown over
 * the panel while iOS starts (MainActivity), where the setting is on. The logs
 * fall as they come (LogTail), newest at the bottom, the view following them
 * only while the user is already at the bottom — scrolled up, it stays put, so
 * reading is not pulled away. "Copy log" puts the whole of the logs on the
 * clipboard (LogTail.copyText: the files entire, not just what is on the
 * screen — the dead GPU host's log and the ikernel's death note join where
 * they say anything); "Share" sends them as the settings' ZIP (LogShare); "Exit" turns
 * the verbose log off and goes back to the splash screen.
 */
final class VerboseLogView extends LinearLayout {
    /** "Exit" was tapped: the setting goes off and the splash comes back (MainActivity). */
    interface Listener {
        void onExit();
    }

    private static final String PREFS = "verbose", KEY = "verbose_boot_log";
    private static final int TEXT = 0xFFD0D0D0, DIM = 0xFF8E8E93;

    /** Whether the verbose boot log is on (off by default: the splash is the default). */
    static boolean enabled(Context c) {
        return c.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getBoolean(KEY, false);
    }

    static void setEnabled(Context c, boolean on) {
        SharedPreferences p = c.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        p.edit().putBoolean(KEY, on).apply();
    }

    private final Activity activity;
    private final File home;
    private final Listener listener;
    private final ScrollView scroll;
    private final TextView log;
    private final ArrayDeque<String> shown = new ArrayDeque<>();
    private LogTail tail;
    private boolean sharing;

    VerboseLogView(Activity activity, File home, Listener listener) {
        super(activity);
        this.activity = activity;
        this.home = home;
        this.listener = listener;
        setOrientation(VERTICAL);
        setBackgroundColor(Color.BLACK);

        TextView head = new TextView(activity);
        head.setText(R.string.verbose_title);
        head.setTextSize(13);
        head.setTextColor(DIM);
        head.setPadding(dp(16), dp(16), dp(16), dp(8));
        addView(head);

        scroll = new ScrollView(activity);
        log = new TextView(activity);
        log.setTypeface(Typeface.MONOSPACE);
        log.setTextSize(12);
        log.setTextColor(TEXT);
        log.setPadding(dp(16), 0, dp(16), dp(8));
        log.setText(R.string.verbose_waiting);
        scroll.addView(log);
        addView(scroll, new LayoutParams(LayoutParams.MATCH_PARENT, 0, 1));

        LinearLayout buttons = new LinearLayout(activity);
        buttons.setOrientation(HORIZONTAL);
        buttons.setGravity(Gravity.CENTER);
        buttons.setPadding(dp(8), dp(8), dp(8), dp(16));
        buttons.addView(button(R.string.verbose_copy, this::copyLog));
        buttons.addView(button(R.string.verbose_share, this::shareLog));
        buttons.addView(button(R.string.verbose_exit, () -> listener.onExit()));
        addView(buttons);
    }

    private Button button(int label, Runnable click) {
        Button b = new Button(activity);
        b.setText(label);
        b.setOnClickListener(v -> click.run());
        LayoutParams lp = new LayoutParams(0, LayoutParams.WRAP_CONTENT, 1);
        lp.leftMargin = dp(4);
        lp.rightMargin = dp(4);
        b.setLayoutParams(lp);
        return b;
    }

    private int dp(float v) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()));
    }

    /** Starts following the logs; a second start is a no-op. */
    synchronized void start() {
        if (tail != null) return;
        tail = new LogTail(home, new LogTail.Listener() {
            @Override
            public void onLines(List<String> lines) {
                post(() -> append(lines));
            }

            @Override
            public void onReset() {
                post(VerboseLogView.this::clear);
            }
        });
        tail.start();
    }

    /** Stops following the logs. */
    synchronized void stop() {
        if (tail != null) {
            tail.stop();
            tail = null;
        }
    }

    /**
     * The new lines on the screen, the oldest falling off past the cap, and the
     * view following them down only where it already was at the bottom.
     */
    private void append(List<String> lines) {
        boolean atBottom = scroll.getScrollY() + scroll.getHeight() >= log.getHeight() - dp(8);
        for (String line : lines) {
            shown.addLast(line);
            while (shown.size() > LogTail.MAX_LINES) shown.removeFirst();
        }
        StringBuilder s = new StringBuilder();
        for (String line : shown) s.append(line).append('\n');
        log.setText(s.toString());
        if (atBottom) scroll.post(() -> scroll.fullScroll(View.FOCUS_DOWN));
    }

    /** A new boot's log starts: the last one's lines go. */
    private void clear() {
        shown.clear();
        log.setText(R.string.verbose_waiting);
    }

    /** The whole of the logs on the clipboard (the files entire, read off the UI thread). */
    private void copyLog() {
        new Thread(() -> {
            String text;
            try {
                text = LogTail.copyText(home);
            } catch (IOException e) {
                final String error = String.valueOf(e.getMessage());
                post(() -> Toast.makeText(activity, getContext().getString(R.string.verbose_copy_failed, error),
                        Toast.LENGTH_SHORT).show());
                return;
            }
            final String copied = text;
            post(() -> {
                ClipboardManager cm = (ClipboardManager) activity.getSystemService(Context.CLIPBOARD_SERVICE);
                if (cm != null) cm.setPrimaryClip(ClipData.newPlainText("iDroid boot log", copied));
                Toast.makeText(activity, R.string.verbose_copied, Toast.LENGTH_SHORT).show();
            });
        }, "verbose-copy").start();
    }

    /** The logs as the settings' ZIP (LogShare), collected off the UI thread. */
    private void shareLog() {
        if (sharing) return;
        sharing = true;
        final Context app = activity.getApplicationContext();
        new Thread(() -> {
            File zip = null;
            String error = null;
            try {
                zip = LogShare.collect(app);
            } catch (IOException | RuntimeException e) {
                error = String.valueOf(e.getMessage());
            }
            final File z = zip;
            final String err = error;
            post(() -> {
                sharing = false;
                if (activity.isFinishing() || activity.isDestroyed()) return;
                if (z != null) LogShare.share(activity, z);
                else Toast.makeText(activity, getContext().getString(R.string.verbose_copy_failed, err),
                        Toast.LENGTH_SHORT).show();
            });
        }, "verbose-share").start();
    }

    @Override
    protected void onDetachedFromWindow() {
        super.onDetachedFromWindow();
        stop();
    }
}
