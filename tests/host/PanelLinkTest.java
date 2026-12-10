// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for the panel link's tiles (no Android needed): a fake ikernel on
// 127.0.0.1:27042 speaks the link's protocol and checks that the client asks
// for tiles ('IDTL'), receives full frames and tile updates, sends no packet
// when the shared-memory path comes up (there is no 'IDSM': the kernel has no
// such packet), ignores the link's frames while that path is up (power still
// comes through), and takes them again after it tears — the socket staying
// open for input the whole time. Run with tests/run-panel-tests.sh; exits 0
// only when every check passes.
package dev.idroid.panel;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.EOFException;
import java.io.IOException;
import java.net.ServerSocket;
import java.net.Socket;
import java.net.SocketTimeoutException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

public final class PanelLinkTest {
    private static int checks, failures;

    private static void check(boolean ok, String what) {
        ++checks;
        if (ok) {
            System.out.println("ok - " + what);
        } else {
            ++failures;
            System.out.println("FAIL - " + what);
        }
    }

    private static final class Rec implements PanelLink.Listener {
        volatile int frames, tiles;
        volatile byte[] frame;
        volatile int frameW, frameH;
        volatile Boolean power;
        volatile int refreshHz;
        final CountDownLatch frameLatch = new CountDownLatch(1);
        final CountDownLatch tilesLatch = new CountDownLatch(1);
        final CountDownLatch connLatch = new CountDownLatch(1);

        public void onFrame(int w, int h, ByteBuffer pixels) {
            ++frames;
            frameW = w;
            frameH = h;
            byte[] b = new byte[pixels.remaining()];
            pixels.duplicate().get(b);
            frame = b;
            frameLatch.countDown();
        }

        public void onTiles(int w, int h, List<PanelLink.Tile> tiles) {
            ++this.tiles;
            tilesLatch.countDown();
        }

        public void onPower(boolean on) {
            power = on;
        }

        public void onRefreshRate(int hz) {
            refreshHz = hz;
        }

        public void onConnection(PanelLink source, boolean connected) {
            if (connected) connLatch.countDown();
        }
    }

    private static int magic(byte[] b) {
        return ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN).getInt();
    }

    private static void header(DataOutputStream out, int magic, int a, int b) throws IOException {
        ByteBuffer h = ByteBuffer.allocate(16).order(ByteOrder.LITTLE_ENDIAN);
        h.putInt(magic).putInt(a).putInt(b).putInt(0);
        out.write(h.array());
    }

    private static void frame(DataOutputStream out, int w, int h, byte[] pixels) throws IOException {
        header(out, 0x42464449, w, h);  // 'IDFB'
        out.write(pixels);
        out.flush();
    }

    private static void tiles(DataOutputStream out, int w, int h, int[][] rects, byte[][] pixels)
            throws IOException {
        header(out, 0x54464449, w, h);  // 'IDFT'
        ByteBuffer c = ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN).putInt(rects.length);
        out.write(c.array());
        for (int i = 0; i < rects.length; ++i) {
            ByteBuffer r = ByteBuffer.allocate(16).order(ByteOrder.LITTLE_ENDIAN);
            r.putInt(rects[i][0]).putInt(rects[i][1]).putInt(rects[i][2]).putInt(rects[i][3]);
            out.write(r.array());
            out.write(pixels[i]);
        }
        out.flush();
    }

    private static void power(DataOutputStream out, int on, int hz) throws IOException {
        header(out, 0x57504449, on, hz);  // 'IDPW'
        out.flush();
    }

    public static void main(String[] args) throws Exception {
        ServerSocket server = new ServerSocket(PanelLink.PORT);
        server.setSoTimeout(10000);
        Rec rec = new Rec();
        PanelLink link = new PanelLink(rec);
        link.start();
        try {
            Socket s = server.accept();
            s.setSoTimeout(10000);
            DataInputStream in = new DataInputStream(s.getInputStream());
            DataOutputStream out = new DataOutputStream(s.getOutputStream());

            byte[] optin = new byte[20];
            in.readFully(optin);
            check(magic(optin) == 0x4C544449, "client asks for tiles ('IDTL') on connect");
            check(rec.connLatch.await(5, TimeUnit.SECONDS), "client reports connected");

            byte[] pixels = new byte[16];
            for (int i = 0; i < pixels.length; ++i) pixels[i] = (byte) i;
            frame(out, 2, 2, pixels);
            check(rec.frameLatch.await(5, TimeUnit.SECONDS), "client delivers a full frame");
            check(rec.frameW == 2 && rec.frameH == 2, "frame is 2x2");
            boolean same = rec.frame != null && rec.frame.length == 16;
            for (int i = 0; same && i < 16; ++i) same = rec.frame[i] == (byte) i;
            check(same, "frame pixels are the server's bytes");

            byte[] tile = {(byte) 0xAA, (byte) 0xBB, (byte) 0xCC, (byte) 0xDD};
            tiles(out, 2, 2, new int[][]{{0, 0, 1, 1}}, new byte[][]{tile});
            check(rec.tilesLatch.await(5, TimeUnit.SECONDS), "client delivers a tile update");
            check(rec.tiles == 1, "tile update counted once");

            // The shared-memory path comes up: the client sends nothing on
            // this link (there is no 'IDSM'), and the link's frames are
            // ignored from here on — power still comes through.
            link.noteSharedMemory();
            s.setSoTimeout(400);
            boolean silent = false;
            try {
                in.read();
            } catch (SocketTimeoutException e) {
                silent = true;
            }
            check(silent, "client sends nothing on the link when shared memory comes up");
            s.setSoTimeout(10000);
            byte[] pixels2 = new byte[16];
            for (int i = 0; i < pixels2.length; ++i) pixels2[i] = (byte) (0x40 + i);
            frame(out, 2, 2, pixels2);
            Thread.sleep(400);
            check(rec.frames == 1, "a full frame is ignored while shared memory is up");
            power(out, 0, 60);
            Thread.sleep(400);
            check(rec.power != null && !rec.power, "power still comes through while shared memory is up");
            check(rec.refreshHz == 60, "the refresh rate still comes through");

            // The shared-memory path tears: the link's frames carry the
            // picture again, and the socket never closed.
            link.dropSharedMemory();
            frame(out, 2, 2, pixels2);
            long deadline = System.currentTimeMillis() + 5000;
            while (rec.frames < 2 && System.currentTimeMillis() < deadline) Thread.sleep(50);
            check(rec.frames == 2, "a full frame is delivered again after the drop");
            boolean same2 = rec.frame != null && rec.frame.length == 16;
            for (int i = 0; same2 && i < 16; ++i) same2 = rec.frame[i] == (byte) (0x40 + i);
            check(same2, "the frame after the drop is the server's bytes");
            tiles(out, 2, 2, new int[][]{{0, 0, 1, 1}}, new byte[][]{tile});
            deadline = System.currentTimeMillis() + 5000;
            while (rec.tiles < 2 && System.currentTimeMillis() < deadline) Thread.sleep(50);
            check(rec.tiles == 2, "a tile update is delivered again after the drop");

            s.close();  // the server goes away: the client reconnects, asking for tiles again
            Socket s2 = server.accept();
            s2.setSoTimeout(10000);
            DataInputStream in2 = new DataInputStream(s2.getInputStream());
            byte[] optin2 = new byte[20];
            in2.readFully(optin2);
            check(magic(optin2) == 0x4C544449, "client asks for tiles again after the reconnect");
            s2.close();
        } finally {
            link.stop();
            server.close();
        }
        System.out.println(checks + " checks, " + failures + " failures");
        System.exit(failures == 0 ? 0 : 1);
    }

    private PanelLinkTest() {
        throw new AssertionError();
    }
}
