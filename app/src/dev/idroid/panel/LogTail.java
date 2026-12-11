// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.List;

/**
 * The boot's logs, as they fall: ikernel.log and gpu-host.log in the app's files
 * directory (Kernel.home), read from the start and then followed with a short poll.
 * Pure Java (no Android), so the host test can drive it against files in a temp
 * directory (LogTailTest).
 *
 * A line of the GPU's host carries a "[gpu] " prefix, so the two logs read as one
 * stream without losing which said what; ikernel's lines carry none. A file that
 * shrinks under the reader (a new boot truncates it) resets the reader to its
 * start and reports it, so a new boot's lines do not follow the last one's. The
 * ring keeps the last MAX_LINES lines: a boot that talks for hours does not grow
 * memory without bound.
 */
final class LogTail {
    /** A listener for what the tail finds: new lines, in order, and a reset. */
    interface Listener {
        void onLines(List<String> lines);
        void onReset();
    }

    static final String IKERNEL = "ikernel.log", GPU = "gpu-host.log";
    /** The dead GPU host's log (kept by Gpu.startHost) and the ikernel's death note (Kernel). */
    static final String GPU_PREV = "gpu-host.log.prev", IKERNEL_EXIT = "ikernel.exit";
    /** The previous boot's ikernel log (kept by Kernel.boot, as Gpu keeps the host's):
     * the tail of a boot the system killed, whose watcher died with the app. */
    static final String IKERNEL_PREV = "ikernel.log.prev";
    /** How many lines the ring (and the screen) keeps, and how often the files are looked at. */
    static final int MAX_LINES = 2000;
    static final long POLL_MS = 250;

    private final File home;
    private final Listener listener;
    private final Source ikernel, gpu;
    private final Ring ring = new Ring();
    private volatile boolean running;
    private Thread thread;

    LogTail(File home, Listener listener) {
        this.home = home;
        this.listener = listener;
        this.ikernel = new Source(new File(home, IKERNEL), false);
        this.gpu = new Source(new File(home, GPU), true);
    }

    /** The lines so far, oldest first, at most MAX_LINES. Any thread. */
    List<String> snapshot() {
        return ring.snapshot();
    }

    /** Starts the polling thread; a second start is a no-op. */
    synchronized void start() {
        if (thread != null) return;
        running = true;
        thread = new Thread(() -> {
            while (running) {
                pollOnce();
                try {
                    Thread.sleep(POLL_MS);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    return;
                }
            }
        }, "log-tail");
        thread.start();
    }

    /** Stops the polling thread. */
    synchronized void stop() {
        running = false;
        if (thread != null) {
            thread.interrupt();
            thread = null;
        }
    }

    /**
     * One look at both files: the lines that appeared since the last look, in file
     * order (ikernel's, then the GPU host's). A file that shrank resets the ring
     * first. Package-visible so the host test can drive it without the thread.
     */
    void pollOnce() {
        List<String> fresh = new ArrayList<>();
        boolean reset = ikernel.poll(fresh) | gpu.poll(fresh);
        if (reset) {
            ring.clear();
            listener.onReset();
        }
        for (String line : fresh) ring.add(line);
        if (!fresh.isEmpty()) listener.onLines(fresh);
    }

    /**
     * The whole of both logs, for copying: a header per file, then its content in
     * full (the GPU host's lines with their prefix). The pure form takes the files'
     * contents, so the host test can check it without files. The dead host's log
     * and the ikernel's death note join as further sections, only where they say
     * anything: a host that died leaves its last words in gpu-host.log.prev, and
     * a guest that died without a log line leaves its exit in ikernel.exit. The
     * previous boot's ikernel log joins last, only where it says anything.
     */
    static String copyText(String ikernel, String gpu) {
        return copyText(ikernel, gpu, "", "");
    }

    static String copyText(String ikernel, String gpu, String gpuPrev, String ikernelExit) {
        return copyText(ikernel, gpu, gpuPrev, ikernelExit, "");
    }

    static String copyText(String ikernel, String gpu, String gpuPrev, String ikernelExit,
            String ikernelPrev) {
        StringBuilder s = new StringBuilder();
        s.append("== ").append(IKERNEL).append(" ==\n");
        appendContent(s, ikernel, false);
        s.append("== ").append(GPU).append(" ==\n");
        appendContent(s, gpu, true);
        if (!gpuPrev.isEmpty()) {
            s.append("== ").append(GPU_PREV).append(" ==\n");
            appendContent(s, gpuPrev, true);
        }
        if (!ikernelExit.isEmpty()) {
            s.append("== ").append(IKERNEL_EXIT).append(" ==\n");
            appendContent(s, ikernelExit, false);
        }
        if (!ikernelPrev.isEmpty()) {
            s.append("== ").append(IKERNEL_PREV).append(" ==\n");
            appendContent(s, ikernelPrev, false);
        }
        return s.toString();
    }

    /** The whole of the logs in a files directory, for copying. */
    static String copyText(File home) throws IOException {
        return copyText(read(new File(home, IKERNEL)), read(new File(home, GPU)),
                read(new File(home, GPU_PREV)), read(new File(home, IKERNEL_EXIT)),
                read(new File(home, IKERNEL_PREV)));
    }

    private static String read(File f) throws IOException {
        if (!f.isFile()) return "";
        return new String(java.nio.file.Files.readAllBytes(f.toPath()), StandardCharsets.UTF_8);
    }

    /** A file's lines into a builder, each on its own line, the GPU host's prefixed. */
    private static void appendContent(StringBuilder s, String content, boolean gpu) {
        int start = 0;
        while (start < content.length()) {
            int nl = content.indexOf('\n', start);
            if (nl < 0) nl = content.length();
            String line = content.substring(start, nl);
            if (line.endsWith("\r")) line = line.substring(0, line.length() - 1);
            if (gpu) s.append("[gpu] ");
            s.append(line).append('\n');
            start = nl + 1;
        }
    }

    /** One file being followed: where the reader got to, and the line it is still in. */
    private static final class Source {
        private final File file;
        private final boolean gpu;
        private RandomAccessFile in;
        private long offset;
        private final LineFeed feed = new LineFeed();

        Source(File file, boolean gpu) {
            this.file = file;
            this.gpu = gpu;
        }

        /**
         * The lines that appeared since the last look, appended to `out` with the
         * file's prefix. True where the file shrank (rewritten for a new boot):
         * the reader goes back to its start, and the caller clears what it showed.
         */
        boolean poll(List<String> out) {
            try {
                if (in == null) {
                    if (!file.isFile()) return false;
                    in = new RandomAccessFile(file, "r");
                    offset = 0;
                } else if (!file.exists() || file.length() != in.length()) {
                    // Gone, or another file under the same name: let go of the old one.
                    close();
                    return poll(out);
                }
                long len = in.length();
                boolean reset = false;
                if (len < offset) {  // truncated under the reader: a new boot
                    offset = 0;
                    feed.reset();
                    in.seek(0);
                    reset = true;
                }
                if (len > offset) {
                    byte[] buf = new byte[(int) Math.min(len - offset, 1 << 20)];
                    int n = in.read(buf);
                    if (n > 0) {
                        offset += n;
                        for (String line : feed.feed(buf, n))
                            out.add(gpu ? "[gpu] " + line : line);
                    }
                }
                return reset;
            } catch (IOException e) {
                close();  // unreadable for now: tried again on the next look
                return false;
            }
        }

        private void close() {
            if (in != null) {
                try { in.close(); } catch (IOException ignored) { }
                in = null;
            }
            offset = 0;
            feed.reset();
        }
    }

    /**
     * A stream of bytes into complete lines: bytes after the last newline wait for
     * the rest of their line. Split on the byte, not the character, so a multi-byte
     * character cut between reads is decoded whole once its line is complete.
     * Pure, so the host test can check it.
     */
    static final class LineFeed {
        private byte[] rest = new byte[0];

        /** The complete lines in `chunk`, decoded as UTF-8, without the newline. */
        List<String> feed(byte[] chunk, int len) {
            List<String> lines = new ArrayList<>();
            int start = 0;
            for (int i = 0; i < len; ++i) {
                if (chunk[i] != '\n') continue;
                byte[] line = new byte[rest.length + (i - start)];
                System.arraycopy(rest, 0, line, 0, rest.length);
                System.arraycopy(chunk, start, line, rest.length, i - start);
                rest = new byte[0];
                start = i + 1;
                String s = new String(line, StandardCharsets.UTF_8);
                if (s.endsWith("\r")) s = s.substring(0, s.length() - 1);
                lines.add(s);
            }
            if (start < len) {
                byte[] kept = new byte[rest.length + (len - start)];
                System.arraycopy(rest, 0, kept, 0, rest.length);
                System.arraycopy(chunk, start, kept, rest.length, len - start);
                rest = kept;
            }
            return lines;
        }

        /** The bytes of the line still coming, if any. */
        byte[] rest() {
            return rest.clone();
        }

        void reset() {
            rest = new byte[0];
        }
    }

    /** The last lines, at most MAX_LINES: older ones fall off. Pure. */
    static final class Ring {
        private final ArrayDeque<String> lines = new ArrayDeque<>();

        synchronized void add(String line) {
            lines.addLast(line);
            while (lines.size() > MAX_LINES) lines.removeFirst();
        }

        synchronized void clear() {
            lines.clear();
        }

        synchronized List<String> snapshot() {
            return new ArrayList<>(lines);
        }

        synchronized int size() {
            return lines.size();
        }
    }
}
