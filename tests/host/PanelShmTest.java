// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for the shared-memory reader's pure-Java half (no Android, no
// JNI): a fake memfd with the kernel's two slots, filled the way the kernel
// fills them, and checks that readFrame returns the tiles, refuses a lapped
// generation or a bad mapping, and hands the caller a copy of the pixels, not
// a view of the memfd. Run with tests/run-panel-tests.sh; exits 0 only when
// every check passes.
package dev.idroid.panel;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.List;

public final class PanelShmTest {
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

    /** One slot's bytes; the memfd holds two. The frame is 32x16 (2048 bytes). */
    private static final int SLOT = 4096, W = 32, H = 16;
    private static final int TILE0 = 16 * 16 * 4, TILE1 = 16 * 16 * 4;

    /** A fake memfd: slot 0 and slot 1, each with a generation and pixels. */
    private static ByteBuffer fakeMemfd(long gen0, long gen1) {
        ByteBuffer mem = ByteBuffer.allocate(SLOT * 2).order(ByteOrder.LITTLE_ENDIAN);
        mem.putLong(0, gen0);
        for (int i = 0; i < W * H * 4; ++i) mem.put(8 + i, (byte) (i & 0xFF));
        mem.putLong(SLOT, gen1);
        for (int i = 0; i < W * H * 4; ++i) mem.put(SLOT + 8 + i, (byte) (0x80 + (i & 0x7F)));
        return mem;
    }

    /** A 28-byte 'IDFM' notification, little-endian. */
    private static byte[] notification(int w, int h, int seq, long gen, int ntiles) {
        ByteBuffer b = ByteBuffer.allocate(28).order(ByteOrder.LITTLE_ENDIAN);
        b.putInt(0x4D464449).putInt(w).putInt(h).putInt(seq);
        b.putInt((int) gen).putInt((int) (gen >>> 32)).putInt(ntiles);
        return b.array();
    }

    /** A 20-byte tile record (x, y, w, h, offset in the slot). */
    private static int[] rect(int x, int y, int w, int h, int off) {
        return new int[]{x, y, w, h, off};
    }

    private static byte[] bytesOf(PanelLink.Tile t) {
        byte[] b = new byte[t.pixels.remaining()];
        t.pixels.duplicate().get(b);
        return b;
    }

    public static void main(String[] args) {
        // The notification parses, generation combined from its two halves.
        PanelShm.Notification n = PanelShm.parseNotification(
                notification(32, 16, 5, 0x1_0000_0005L, 2));
        check(n != null, "a notification parses");
        if (n != null) {
            check(n.width == 32 && n.height == 16, "the notification is 32x16");
            check(n.sequence == 5, "the notification's sequence is 5");
            check(n.generation == 0x1_0000_0005L, "the generation combines its low and high halves");
            check(n.ntiles == 2, "the notification has 2 tiles");
        }
        byte[] badMagic = notification(32, 16, 0, 1, 0);
        badMagic[0] = 0x12;
        check(PanelShm.parseNotification(badMagic) == null, "a wrong magic does not parse");
        check(PanelShm.parseNotification(notification(0, 16, 0, 1, 0)) == null,
                "a notification with width 0 does not parse");
        check(PanelShm.parseNotification(notification(32, 16, 0, 1, 4097)) == null,
                "a notification with more than 4096 tiles does not parse");
        check(PanelShm.parseNotification(notification(32, 16, 0, 0, 0)) == null,
                "a notification with generation 0 does not parse");

        int[] r = PanelShm.parseTileRecord(
                ByteBuffer.allocate(20).order(ByteOrder.LITTLE_ENDIAN)
                        .putInt(16).putInt(0).putInt(16).putInt(16).putInt(1032).array());
        check(r != null && r[0] == 16 && r[1] == 0 && r[2] == 16 && r[3] == 16 && r[4] == 1032,
                "a tile record parses to x, y, w, h, offset");

        // A whole frame out of slot 0 (sequence 0) and out of slot 1 (sequence 1).
        ByteBuffer mem = fakeMemfd(7, 9);
        PanelShm.Frame f0 = PanelShm.readFrame(mem, SLOT, W, H, 0, 7, 0, new int[0][]);
        check(f0 != null, "a whole frame reads out of slot 0");
        if (f0 != null) {
            check(f0.sequence == 0 && f0.generation == 7, "the frame is sequence 0, generation 7");
            check(f0.width == W && f0.height == H, "the frame is 32x16");
            check(f0.tiles.size() == 1, "a whole frame is one tile");
            PanelLink.Tile t = f0.tiles.get(0);
            check(t.x == 0 && t.y == 0 && t.w == W && t.h == H, "the whole-frame tile is 0,0 32x16");
            byte[] b = bytesOf(t);
            boolean pixels = b.length == W * H * 4;
            for (int i = 0; pixels && i < b.length; ++i) pixels &= b[i] == (byte) (i & 0xFF);
            check(pixels, "the whole-frame tile has the slot's pixels");
        }
        PanelShm.Frame f1 = PanelShm.readFrame(mem, SLOT, W, H, 1, 9, 0, new int[0][]);
        check(f1 != null, "a whole frame reads out of slot 1");
        if (f1 != null) {
            byte[] b = bytesOf(f1.tiles.get(0));
            boolean pixels = b.length == W * H * 4;
            for (int i = 0; pixels && i < b.length; ++i) pixels &= b[i] == (byte) (0x80 + (i & 0x7F));
            check(pixels, "the slot-1 frame has slot 1's pixels, not slot 0's");
        }

        // A tile update out of slot 0 (sequence 2): two 16x16 tiles.
        int[][] rects = {rect(0, 0, 16, 16, 8), rect(16, 0, 16, 16, 8 + TILE0)};
        PanelShm.Frame f2 = PanelShm.readFrame(mem, SLOT, W, H, 2, 7, 2, rects);
        check(f2 != null, "a tile update reads");
        if (f2 != null) {
            check(f2.tiles.size() == 2, "two tiles read");
            PanelLink.Tile t0 = f2.tiles.get(0), t1 = f2.tiles.get(1);
            check(t0.x == 0 && t0.y == 0 && t0.w == 16 && t0.h == 16, "tile 0 is 0,0 16x16");
            check(t1.x == 16 && t1.y == 0 && t1.w == 16 && t1.h == 16, "tile 1 is 16,0 16x16");
            byte[] b0 = bytesOf(t0), b1 = bytesOf(t1);
            boolean pixels = b0.length == TILE0 && b1.length == TILE1;
            for (int i = 0; pixels && i < b0.length; ++i) pixels &= b0[i] == (byte) (i & 0xFF);
            for (int i = 0; pixels && i < b1.length; ++i) pixels &= b1[i] == (byte) ((TILE0 + i) & 0xFF);
            check(pixels, "the tile pixels are the slot's bytes");
            // The tiles are a copy: overwriting the memfd must not change them.
            for (int i = 0; i < b0.length; ++i) mem.put(8 + i, (byte) 0);
            byte[] b0after = bytesOf(t0);
            boolean copied = true;
            for (int i = 0; i < b0after.length; ++i) copied &= b0after[i] == (byte) (i & 0xFF);
            check(copied, "the returned tiles are a copy, not a view of the memfd");
        }

        // Sequence 3 reads slot 1 again (slots alternate with the sequence).
        PanelShm.Frame f3 = PanelShm.readFrame(fakeMemfd(7, 9), SLOT, W, H, 3, 9, 0, new int[0][]);
        check(f3 != null && f3.sequence == 3, "sequence 3 reads slot 1 again");

        // The server lapped this reader: the slot's generation is not the notification's.
        check(PanelShm.readFrame(fakeMemfd(7, 9), SLOT, W, H, 0, 8, 0, new int[0][]) == null,
                "a generation mismatch reads as nothing");
        check(PanelShm.readFrame(fakeMemfd(7, 9), SLOT, W, H, 2, 7, 2, rects) != null,
                "the matching generation reads (control)");
        ByteBuffer torn = fakeMemfd(7, 9);
        torn.putLong(0, 8);  // slot 0's generation moved past the notification's
        check(PanelShm.readFrame(torn, SLOT, W, H, 2, 7, 2, rects) == null,
                "a slot whose generation moved reads as nothing");

        // Bounds: a frame that does not fit the slot, and tiles out of bounds.
        check(PanelShm.readFrame(fakeMemfd(7, 9), SLOT, 64, 64, 0, 7, 0, new int[0][]) == null,
                "a whole frame bigger than a slot reads as nothing");
        check(PanelShm.readFrame(fakeMemfd(7, 9), SLOT, W, H, 2, 7, 1,
                new int[][]{rect(20, 0, 16, 16, 8)}) == null,
                "a tile past the frame's edge reads as nothing");
        check(PanelShm.readFrame(fakeMemfd(7, 9), SLOT, W, H, 2, 7, 1,
                new int[][]{rect(0, 0, 16, 16, SLOT - 512)}) == null,
                "a tile whose bytes run past the slot reads as nothing");
        check(PanelShm.readFrame(fakeMemfd(7, 9), SLOT, W, H, 2, 7, 1,
                new int[][]{rect(0, 0, 16, 16, 4)}) == null,
                "a tile offset inside the generation header reads as nothing");
        check(PanelShm.readFrame(fakeMemfd(7, 9), SLOT, W, H, 2, 7, 4097, new int[4097][]) == null,
                "more than 4096 tiles reads as nothing");
        check(PanelShm.readFrame(fakeMemfd(7, 9), SLOT, W, H, 2, 7, 1, null) == null,
                "a tile count with no records reads as nothing");
        check(PanelShm.readFrame(fakeMemfd(7, 9), SLOT, 0, H, 0, 7, 0, new int[0][]) == null,
                "a frame with width 0 reads as nothing");
        check(PanelShm.readFrame(fakeMemfd(7, 9), SLOT, W, H, 0, 7, 0, new int[0][]) != null,
                "a matching frame reads (control)");

        // The request packets: resync and which-pictures, 20 bytes each.
        byte[] resync = PanelShm.resyncPacket();
        check(resync.length == 20
                        && ByteBuffer.wrap(resync).order(ByteOrder.LITTLE_ENDIAN).getInt(0) == 0x52464449,
                "a resync packet is 20 bytes starting with 'IDFR'");
        boolean resyncZero = true;
        for (int i = 4; i < 20; ++i) resyncZero &= resync[i] == 0;
        check(resyncZero, "a resync packet is zeros after the magic");
        byte[] nopics = PanelShm.noPicturesPacket();
        ByteBuffer np = ByteBuffer.wrap(nopics).order(ByteOrder.LITTLE_ENDIAN);
        check(nopics.length == 20 && np.getInt(0) == 0x504E4449 && np.getInt(4) == 1,
                "a no-pictures packet is 20 bytes, 'IDNP' with 1");

        System.out.println(checks + " checks, " + failures + " failures");
        System.exit(failures == 0 ? 0 : 1);
    }

    private PanelShmTest() {
        throw new AssertionError();
    }
}
