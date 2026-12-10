// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for the panel link's tiles (no Android needed): a fake ikernel on
// 127.0.0.1:27042 speaks the link's protocol and checks that the client asks
// for tiles ('IDTL'), receives full frames and tile updates, announces the
// shared-memory path ('IDSM'), and falls back to tiles after it tears.
// Run with tests/run-panel-tests.sh; exits 0 only when every check passes.
package dev.idroid.panel;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.EOFException;
import java.io.IOException;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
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
        volatile byte[] frame;
        volatile int frameW, frameH;
        volatile List<PanelLink.Tile> tiles;
        volatile int tilesW, tilesH;
        final CountDownLatch frameLatch = new CountDownLatch(1);
        final CountDownLatch tilesLatch = new CountDownLatch(1);
        final CountDownLatch connLatch = new CountDownLatch(1);

        public void onFrame(int w, int h, ByteBuffer pixels) {
            frameW = w;
            frameH = h;
            byte[] b = new byte[pixels.remaining()];
            pixels.duplicate().get(b);
            frame = b;
            frameLatch.countDown();
        }

        public void onTiles(int w, int h, List<PanelLink.Tile> tiles) {
            tilesW = w;
            tilesH = h;
            this.tiles = tiles;
            tilesLatch.countDown();
        }

        public void onPower(boolean on) {
        }

        public void onRefreshRate(int hz) {
        }

        public void onConnection(boolean connected) {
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
            check(rec.tilesW == 2 && rec.tilesH == 2, "tile update is for a 2x2 frame");
            check(rec.tiles != null && rec.tiles.size() == 1, "tile update has one tile");
            if (rec.tiles != null && rec.tiles.size() == 1) {
                PanelLink.Tile t = rec.tiles.get(0);
                check(t.x == 0 && t.y == 0 && t.w == 1 && t.h == 1, "tile rectangle is 0,0 1x1");
                byte[] got = new byte[4];
                t.pixels.duplicate().get(got);
                boolean bytes = true;
                for (int i = 0; i < 4; ++i) bytes &= got[i] == tile[i];
                check(bytes, "tile pixels are the server's bytes");
            }

            link.noteSharedMemory();
            byte[] shared = new byte[20];
            in.readFully(shared);
            check(magic(shared) == 0x4D534449, "client announces the shared-memory path ('IDSM')");

            link.dropSharedMemory();
            int r = in.read();
            check(r == -1, "server sees the socket close after the drop");
            s.close();

            Socket s2 = server.accept();  // the client reconnects, asking for tiles again
            s2.setSoTimeout(10000);
            DataInputStream in2 = new DataInputStream(s2.getInputStream());
            byte[] optin2 = new byte[20];
            in2.readFully(optin2);
            check(magic(optin2) == 0x4C544449, "client asks for tiles again after the drop");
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
