// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for the shared-memory reader's pure-Java half (no Android, no
// JNI): a fake memfd in a heap buffer, filled the way the kernel fills it,
// and checks that readGeneration returns the tiles, refuses a bad mapping,
// and hands the caller a copy of the pixels, not a view of the memfd.
// Run with tests/run-panel-tests.sh; exits 0 only when every check passes.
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

    /** A fake memfd: 200x150, two tiles (one full 128x128, one clipped at the edge). */
    private static ByteBuffer fakeMemfd(int generation) {
        int dirOff = 64, pixOff = 128;
        int tile0 = 128 * 128 * 4, tile1 = 72 * 128 * 4;
        ByteBuffer mem = ByteBuffer.allocate(pixOff + tile0 + tile1).order(ByteOrder.LITTLE_ENDIAN);
        mem.putInt(0, 0x4D464449);  // 'IDFM'
        mem.putInt(4, generation);
        mem.putInt(8, 200);
        mem.putInt(12, 150);
        mem.putInt(16, 2);
        mem.putInt(20, dirOff);
        mem.putInt(24, pixOff);
        // Tile 0: 0,0 128x128 at pixOff.
        mem.putInt(dirOff, 0).putInt(dirOff + 4, 0).putInt(dirOff + 8, 128).putInt(dirOff + 12, 128);
        mem.putInt(dirOff + 16, pixOff).putInt(dirOff + 20, tile0);
        // Tile 1: 128,0 72x128 (clipped at the frame's right edge) after tile 0.
        mem.putInt(dirOff + 32, 128).putInt(dirOff + 36, 0).putInt(dirOff + 40, 72);
        mem.putInt(dirOff + 44, 128).putInt(dirOff + 48, pixOff + tile0).putInt(dirOff + 52, tile1);
        for (int i = 0; i < tile0; ++i) mem.put(pixOff + i, (byte) (i & 0xFF));
        for (int i = 0; i < tile1; ++i) mem.put(pixOff + tile0 + i, (byte) (0xA0 + (i & 0x0F)));
        return mem;
    }

    private static byte[] bytesOf(PanelLink.Tile t) {
        byte[] b = new byte[t.pixels.remaining()];
        t.pixels.duplicate().get(b);
        return b;
    }

    public static void main(String[] args) {
        ByteBuffer mem = fakeMemfd(2);
        PanelShm.Frame f = PanelShm.readGeneration(mem);
        check(f != null, "a complete generation reads");
        if (f != null) {
            check(f.generation == 2, "the generation is the header's (2)");
            check(f.width == 200 && f.height == 150, "the frame is 200x150");
            check(f.tiles.size() == 2, "two tiles read");
            PanelLink.Tile t0 = f.tiles.get(0), t1 = f.tiles.get(1);
            check(t0.x == 0 && t0.y == 0 && t0.w == 128 && t0.h == 128, "tile 0 is 0,0 128x128");
            check(t1.x == 128 && t1.y == 0 && t1.w == 72 && t1.h == 128,
                    "tile 1 is the edge-clipped 128,0 72x128");
            byte[] b0 = bytesOf(t0), b1 = bytesOf(t1);
            boolean pixels = b0.length == 128 * 128 * 4 && b1.length == 72 * 128 * 4;
            for (int i = 0; pixels && i < b0.length; ++i) pixels &= b0[i] == (byte) (i & 0xFF);
            for (int i = 0; pixels && i < b1.length; ++i) pixels &= b1[i] == (byte) (0xA0 + (i & 0x0F));
            check(pixels, "the tile pixels are the memfd's bytes");
            // The tiles are a copy: overwriting the memfd must not change them.
            for (int i = 0; i < b0.length; ++i) mem.put(128 + i, (byte) 0);
            byte[] b0after = bytesOf(t0);
            boolean copied = true;
            for (int i = 0; i < b0after.length; ++i) copied &= b0after[i] == (byte) (i & 0xFF);
            check(copied, "the returned tiles are a copy, not a view of the memfd");
        }

        ByteBuffer empty = fakeMemfd(0);
        check(PanelShm.readGeneration(empty) == null, "an empty generation (0) reads as nothing");
        ByteBuffer writing = fakeMemfd(3);
        check(PanelShm.readGeneration(writing) == null, "a generation being written (odd) reads as nothing");
        ByteBuffer badMagic = fakeMemfd(2);
        badMagic.putInt(0, 0x12345678);
        check(PanelShm.readGeneration(badMagic) == null, "a wrong magic reads as nothing");
        ByteBuffer badCount = fakeMemfd(2);
        badCount.putInt(16, 4097);
        check(PanelShm.readGeneration(badCount) == null, "a tile count over 4096 reads as nothing");
        ByteBuffer badTile = fakeMemfd(2);
        badTile.putInt(64, 150);  // tile 0 starts at x=150: 150+128 past the frame's right edge
        check(PanelShm.readGeneration(badTile) == null, "a tile past the frame's edge reads as nothing");
        ByteBuffer badSize = fakeMemfd(2);
        badSize.putInt(64 + 20, 128 * 128 * 4 - 4);  // tile 0's size is not w*h*4
        check(PanelShm.readGeneration(badSize) == null, "a tile with the wrong byte size reads as nothing");
        ByteBuffer none = fakeMemfd(2);
        none.putInt(16, 0);
        PanelShm.Frame n = PanelShm.readGeneration(none);
        check(n != null && n.tiles.isEmpty(), "a generation with no changed tiles reads as an empty frame");

        System.out.println(checks + " checks, " + failures + " failures");
        System.exit(failures == 0 ? 0 : 1);
    }

    private PanelShmTest() {
        throw new AssertionError();
    }
}
