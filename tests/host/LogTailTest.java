// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.List;

/**
 * Host test for LogTail (no Android, no device): the bytes-to-lines feed, the
 * ring's cap, the copy text, and the tail against real files in a temp
 * directory — lines in order, the [gpu] prefix, a file that appears later, a
 * file truncated for a new boot, and the polling thread itself.
 */
public final class LogTailTest {
    public static void main(String[] args) throws Exception {
        int failures = 0;
        failures += feedChecks();
        failures += ringChecks();
        failures += copyChecks();
        failures += fileChecks();
        failures += threadCheck();
        if (failures > 0) {
            System.out.println("LogTailTest: " + failures + " failures");
            System.exit(1);
        }
        System.out.println("LogTailTest: ok");
    }

    private static int feedChecks() {
        int failures = 0;
        LogTail.LineFeed feed = new LogTail.LineFeed();
        failures += check("one line", feed.feed(bytes("ab\ncd"), 5), list("ab"));
        failures += check("rest waits", new String(feed.rest(), StandardCharsets.UTF_8), "cd");
        failures += check("rest completes", feed.feed(bytes("e\nf\n"), 4), list("cde", "f"));
        failures += check("no rest left", feed.rest().length, 0);
        failures += check("crlf stripped", feed.feed(bytes("g\r\nh\n"), 5), list("g", "h"));
        failures += check("empty line kept", feed.feed(bytes("\n"), 1), list(""));
        // A multi-byte character cut between reads: no line until the whole of it is there.
        byte[] e = "é\n".getBytes(StandardCharsets.UTF_8);
        LogTail.LineFeed cut = new LogTail.LineFeed();
        failures += check("cut char waits", cut.feed(e, 1), list());
        failures += check("cut char completes", cut.feed(java.util.Arrays.copyOfRange(e, 1, e.length), e.length - 1), list("é"));
        feed.reset();
        failures += check("reset clears", feed.rest().length, 0);
        return failures;
    }

    private static int ringChecks() {
        int failures = 0;
        LogTail.Ring ring = new LogTail.Ring();
        for (int i = 0; i < LogTail.MAX_LINES + 5; ++i) ring.add("line " + i);
        failures += check("ring caps", ring.size(), LogTail.MAX_LINES);
        failures += check("ring drops the oldest", ring.snapshot().get(0), "line 5");
        failures += check("ring keeps the newest", ring.snapshot().get(LogTail.MAX_LINES - 1), "line " + (LogTail.MAX_LINES + 4));
        ring.clear();
        failures += check("ring clears", ring.size(), 0);
        return failures;
    }

    private static int copyChecks() {
        int failures = 0;
        String text = LogTail.copyText("a\nb\n", "g1\ng2\n");
        failures += check("ikernel header", text.startsWith("== ikernel.log ==\na\nb\n"), true);
        failures += check("gpu header and prefix", text.contains("== gpu-host.log ==\n[gpu] g1\n[gpu] g2\n"), true);
        failures += check("ikernel lines unprefixed", text.contains("[gpu] a"), false);
        failures += check("empty files", LogTail.copyText("", ""),
                "== ikernel.log ==\n== gpu-host.log ==\n");
        failures += check("no trailing newline", LogTail.copyText("a", "g"),
                "== ikernel.log ==\na\n== gpu-host.log ==\n[gpu] g\n");
        failures += check("crlf in copy", LogTail.copyText("a\r\n", ""), "== ikernel.log ==\na\n== gpu-host.log ==\n");
        // The dead host's log and the ikernel's death note join only where they
        // say anything; absent, the copy is exactly the two logs.
        failures += check("prev section", LogTail.copyText("a\n", "g\n", "p1\n", ""),
                "== ikernel.log ==\na\n== gpu-host.log ==\n[gpu] g\n== gpu-host.log.prev ==\n[gpu] p1\n");
        failures += check("exit section", LogTail.copyText("a\n", "g\n", "", "ended: exit 137\n"),
                "== ikernel.log ==\na\n== gpu-host.log ==\n[gpu] g\n== ikernel.exit ==\nended: exit 137\n");
        failures += check("prev and exit sections", LogTail.copyText("a\n", "g\n", "p1\n", "e1\n"),
                "== ikernel.log ==\na\n== gpu-host.log ==\n[gpu] g\n== gpu-host.log.prev ==\n[gpu] p1\n== ikernel.exit ==\ne1\n");
        failures += check("prev lines prefixed, exit lines not",
                LogTail.copyText("", "", "p\n", "e\n").contains("[gpu] e"), false);
        failures += check("ikernel prev section",
                LogTail.copyText("a\n", "g\n", "", "", "old boot\n"),
                "== ikernel.log ==\na\n== gpu-host.log ==\n[gpu] g\n== ikernel.log.prev ==\nold boot\n");
        failures += check("all sections",
                LogTail.copyText("a\n", "g\n", "p1\n", "e1\n", "o1\n"),
                "== ikernel.log ==\na\n== gpu-host.log ==\n[gpu] g\n== gpu-host.log.prev ==\n[gpu] p1\n== ikernel.exit ==\ne1\n== ikernel.log.prev ==\no1\n");
        return failures;
    }

    private static int fileChecks() throws Exception {
        int failures = 0;
        File home = Files.createTempDirectory("logtail").toFile();
        File ikernel = new File(home, "ikernel.log");
        write(ikernel, "boot 1\nboot 2\n");
        Probe probe = new Probe();
        LogTail tail = new LogTail(home, probe);
        tail.pollOnce();
        failures += check("lines in order", probe.lines, list("boot 1", "boot 2"));
        failures += check("no reset at first", probe.resets, 0);
        writeAppend(ikernel, "boot 3\npartial");
        tail.pollOnce();
        failures += check("only the new line", probe.lines, list("boot 1", "boot 2", "boot 3"));
        writeAppend(ikernel, " line\n");
        tail.pollOnce();
        failures += check("partial line completes", probe.lines, list("boot 1", "boot 2", "boot 3", "partial line"));
        // The GPU host's log appears later: its lines carry the prefix.
        File gpu = new File(home, "gpu-host.log");
        write(gpu, "host up\n");
        tail.pollOnce();
        failures += check("gpu prefix", probe.lines, list("boot 1", "boot 2", "boot 3", "partial line", "[gpu] host up"));
        // A new boot truncates ikernel's log: the tail resets and reads from the start.
        // The reset clears the whole screen: the GPU host's old lines are the old boot's too.
        write(ikernel, "new boot\n");
        tail.pollOnce();
        failures += check("truncation resets", probe.resets, 1);
        failures += check("new boot's lines", probe.lines, list("new boot"));
        failures += check("ring after reset", tail.snapshot(), list("new boot"));
        return failures;
    }

    private static int threadCheck() throws Exception {
        File home = Files.createTempDirectory("logtail-thread").toFile();
        File ikernel = new File(home, "ikernel.log");
        write(ikernel, "first\n");
        Probe probe = new Probe();
        LogTail tail = new LogTail(home, probe);
        tail.start();
        try {
            writeAppend(ikernel, "second\n");
            long deadline = System.currentTimeMillis() + 5000;
            while (!probe.lines.contains("second") && System.currentTimeMillis() < deadline)
                Thread.sleep(50);
            int failures = check("thread delivers", probe.lines.contains("second"), true);
            return failures;
        } finally {
            tail.stop();
        }
    }

    /** The listener's record: every line delivered, and how many resets. */
    private static final class Probe implements LogTail.Listener {
        final List<String> lines = new ArrayList<>();
        int resets;

        @Override
        public void onLines(List<String> fresh) {
            lines.addAll(fresh);
        }

        @Override
        public void onReset() {
            lines.clear();
            resets++;
        }
    }

    private static void write(File f, String s) throws IOException {
        try (FileOutputStream out = new FileOutputStream(f, false)) {
            out.write(s.getBytes(StandardCharsets.UTF_8));
        }
    }

    private static void writeAppend(File f, String s) throws IOException {
        try (FileOutputStream out = new FileOutputStream(f, true)) {
            out.write(s.getBytes(StandardCharsets.UTF_8));
        }
    }

    private static byte[] bytes(String s) {
        return s.getBytes(StandardCharsets.UTF_8);
    }

    private static List<String> list(String... items) {
        List<String> l = new ArrayList<>();
        for (String item : items) l.add(item);
        return l;
    }

    private static int check(String name, Object got, Object want) {
        if (!got.equals(want)) {
            System.out.println("FAIL " + name + ": got " + got + ", want " + want);
            return 1;
        }
        return 0;
    }

    private static int check(String name, boolean got, boolean want) {
        if (got != want) {
            System.out.println("FAIL " + name + ": got " + got + ", want " + want);
            return 1;
        }
        return 0;
    }
}
