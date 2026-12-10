// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.List;

/**
 * The panel's pictures with no copy through the kernel (PROTOCOL.md, the
 * kernel's copy is kernel/hostlink.h — the two agree byte for byte): ikernel
 * writes the changed tiles into one of the memfd's two slots and tells this
 * reader about the frame on the Unix socket; the reader copies the tiles out
 * of the slot and hands them to the panel, which applies them over the Bitmap
 * it already has (PanelView.applyTiles). If a slot's generation does not
 * match the notification's, the server lapped the reader (it was more than
 * two frames behind): the reader asks for a resync ('IDFR') and the server
 * answers with a whole frame. If the socket itself breaks, the reader stops
 * and the TCP tiles take over for the rest of the run: the next TCP
 * connection starts with a full frame, which repairs any torn tile.
 *
 * The memfd reaches the app as SCM_RIGHTS on the socket (app/jni/panelshm.c,
 * the same recvmsg pattern as display.c); the Java side only ever reads the
 * mapping. Where there is no JNI (or the server never offers the memfd),
 * nothing here runs and the TCP tiles carry the frames.
 */
final class PanelShm {
    /** Whether this device has the JNI half (libidroidpanel). */
    static final boolean LOADED = load();

    private static boolean load() {
        try {
            System.loadLibrary("idroidpanel");
            return true;
        } catch (Throwable t) {
            return false;
        }
    }

    /** Wire magics, little-endian. */
    static final int HELLO = 0x48504449;    // 'IDPH'
    static final int FRAME = 0x4D464449;    // 'IDFM'
    static final int FULL = 0x42464449;     // 'IDFB'
    static final int POWER = 0x57504449;    // 'IDPW'
    static final int RESYNC = 0x52464449;   // 'IDFR'
    static final int NO_PICTURES = 0x504E4449;  // 'IDNP'
    /** Tiles are 128x128 on a 128-pixel grid, clipped at the frame's edges. */
    static final int TILE = 128;
    static final int MAX_TILES = 4096, MAX_FRAME = 8192;
    /** A slot holds one whole frame: u64 generation, then the pixels. */
    static final int SLOT_HEADER = 8;

    /** One frame notification ('IDFM', 28 bytes), parsed. */
    static final class Notification {
        final int width, height, sequence, ntiles;
        final long generation;
        Notification(int width, int height, int sequence, long generation, int ntiles) {
            this.width = width;
            this.height = height;
            this.sequence = sequence;
            this.generation = generation;
            this.ntiles = ntiles;
        }
    }

    /** One frame read out of a slot, its tiles copied out. */
    static final class Frame {
        final int sequence, width, height;
        final long generation;
        final List<PanelLink.Tile> tiles;
        Frame(int sequence, long generation, int width, int height, List<PanelLink.Tile> tiles) {
            this.sequence = sequence;
            this.generation = generation;
            this.width = width;
            this.height = height;
            this.tiles = tiles;
        }
    }

    interface Listener {
        void onTiles(int width, int height, List<PanelLink.Tile> tiles);
        /** The socket broke: the TCP tiles take over. */
        void onTorn();
        void onPower(boolean on);
        /** How often iOS draws at most, a second: what this screen should refresh at. */
        void onRefreshRate(int hz);
    }

    private final Listener listener;
    private final PanelLink link;
    private final String socketPath;
    private volatile boolean running;
    private volatile long handle;  // the native state, while the reader holds it
    private Thread reader;

    PanelShm(Listener listener, PanelLink link, String socketPath) {
        this.listener = listener;
        this.link = link;
        this.socketPath = socketPath;
    }

    /** Starts the reader (once); a no-op where there is no JNI half. */
    synchronized void start() {
        if (!LOADED || reader != null) return;
        running = true;
        reader = new Thread(this::readLoop, "panel-shm-in");
        reader.start();
    }

    /** Stops the reader; the TCP tiles carry the frames from here on. */
    synchronized void stop() {
        running = false;
        long h = handle;
        if (h != 0) nativeClose(h);  // wakes the socket read, if it is in one
        if (reader != null) reader.interrupt();
    }

    /** Parses a 28-byte 'IDFM' notification. Null where it is not one, or its bounds are bad. */
    static Notification parseNotification(byte[] msg) {
        if (msg == null || msg.length < 28) return null;
        ByteBuffer b = ByteBuffer.wrap(msg).order(ByteOrder.LITTLE_ENDIAN);
        if (b.getInt(0) != FRAME) return null;
        int width = b.getInt(4), height = b.getInt(8), sequence = b.getInt(12);
        long generation = b.getInt(16) & 0xFFFFFFFFL | (long) b.getInt(20) << 32;
        int ntiles = b.getInt(24);
        if (width <= 0 || height <= 0 || width > MAX_FRAME || height > MAX_FRAME
                || ntiles < 0 || ntiles > MAX_TILES || generation == 0) return null;
        return new Notification(width, height, sequence, generation, ntiles);
    }

    /** Parses a 20-byte tile record (x, y, w, h, offset in the slot). */
    static int[] parseTileRecord(byte[] rec) {
        if (rec == null || rec.length < 20) return null;
        ByteBuffer b = ByteBuffer.wrap(rec).order(ByteOrder.LITTLE_ENDIAN);
        return new int[]{b.getInt(0), b.getInt(4), b.getInt(8), b.getInt(12), b.getInt(16)};
    }

    /** A 20-byte 'IDFR' packet: ask the server for a whole frame. */
    static byte[] resyncPacket() {
        return packet(RESYNC).putInt(0).putInt(0).putInt(0).putInt(0).array();
    }

    /** A 20-byte 'IDNP' packet: which pictures this client takes (1: none the GPU's host shows). */
    static byte[] noPicturesPacket() {
        return packet(NO_PICTURES).putInt(1).putInt(0).putInt(0).putInt(0).array();
    }

    private static ByteBuffer packet(int magic) {
        return ByteBuffer.allocate(20).order(ByteOrder.LITTLE_ENDIAN).putInt(magic);
    }

    /**
     * Reads one frame out of the memfd's slot for `sequence`. The slot is
     * `sequence % 2`; its generation must be the notification's, before and
     * after the copy — a mismatch means the server lapped this reader (or
     * overwrote the slot mid-copy) and the frame is thrown away. Null where
     * the frame does not fit the slot, a tile is out of bounds, or the
     * generation does not match. The tiles are a copy, not a view of the memfd.
     */
    static Frame readFrame(ByteBuffer mem, int slotBytes, int width, int height,
                           int sequence, long generation, int ntiles, int[][] rects) {
        if (mem == null || slotBytes <= 0 || width <= 0 || height <= 0
                || width > MAX_FRAME || height > MAX_FRAME
                || ntiles < 0 || ntiles > MAX_TILES || rects == null || rects.length != ntiles
                || mem.capacity() < (long) slotBytes * 2) return null;
        mem.order(ByteOrder.LITTLE_ENDIAN);
        long slot = (long) (sequence & 1) * slotBytes;
        if (mem.getLong((int) slot) != generation) return null;
        List<PanelLink.Tile> tiles = new ArrayList<>(ntiles == 0 ? 1 : ntiles);
        if (ntiles == 0) {
            long size = (long) width * height * 4;
            if (size + SLOT_HEADER > slotBytes) return null;
            tiles.add(copyTile(mem, (int) (slot + SLOT_HEADER), 0, 0, width, height));
        } else {
            for (int[] r : rects) {
                if (r == null || r.length < 5) return null;
                int x = r[0], y = r[1], w = r[2], h = r[3], off = r[4];
                if (w <= 0 || h <= 0 || x < 0 || y < 0 || x + w > width || y + h > height
                        || off < SLOT_HEADER || (long) off + (long) w * h * 4 > slotBytes) return null;
                tiles.add(copyTile(mem, (int) (slot + off), x, y, w, h));
            }
        }
        if (mem.getLong((int) slot) != generation) return null;  // tore mid-read
        return new Frame(sequence, generation, width, height, tiles);
    }

    private static PanelLink.Tile copyTile(ByteBuffer mem, int at, int x, int y, int w, int h) {
        byte[] bytes = new byte[w * h * 4];
        ByteBuffer src = mem.duplicate();
        src.position(at);
        src.limit(at + bytes.length);
        src.get(bytes);
        return new PanelLink.Tile(x, y, w, h, ByteBuffer.wrap(bytes));
    }

    private void readLoop() {
        ByteBuffer mem = null;
        int slotBytes = 0;
        byte[] hdr = new byte[16];
        while (running) {
            if (handle == 0) {
                handle = nativeConnect(socketPath);
                if (handle == 0) {
                    sleep();
                    continue;
                }
                slotBytes = nativeSlotBytes(handle);
                mem = nativeMap(handle);
                if (mem == null || slotBytes <= 0) {
                    nativeRelease(handle);
                    handle = 0;
                    sleep();
                    continue;
                }
                mem.order(ByteOrder.LITTLE_ENDIAN);
                link.noteSharedMemory();
                // The pictures the GPU's host shows come as its buffers (DisplayLink), not here.
                if (DisplayLink.LOADED) nativeSend(handle, noPicturesPacket());
            }
            if (!nativeReadExact(handle, hdr, 0, 16)) break;  // closed
            ByteBuffer h = ByteBuffer.wrap(hdr).order(ByteOrder.LITTLE_ENDIAN);
            int magic = h.getInt(0);
            if (magic == POWER) {
                int on = h.getInt(4), hz = h.getInt(8);
                if (hz > 0) listener.onRefreshRate(hz);
                listener.onPower(on != 0);
            } else if (magic == FULL) {
                int w = h.getInt(4), hh = h.getInt(8);
                if (w <= 0 || hh <= 0 || w > MAX_FRAME || hh > MAX_FRAME) break;
                byte[] px = new byte[w * hh * 4];
                if (!nativeReadExact(handle, px, 0, px.length)) break;
                listener.onTiles(w, hh, java.util.Collections.singletonList(
                        new PanelLink.Tile(0, 0, w, hh, ByteBuffer.wrap(px))));
            } else if (magic == FRAME) {
                byte[] rest = new byte[12];
                if (!nativeReadExact(handle, rest, 0, 12)) break;
                byte[] msg = new byte[28];
                System.arraycopy(hdr, 0, msg, 0, 16);
                System.arraycopy(rest, 0, msg, 16, 12);
                Notification n = parseNotification(msg);
                if (n == null) break;  // not the panel's stream any more
                int[][] rects = new int[n.ntiles][];
                boolean ok = true;
                for (int i = 0; i < n.ntiles; ++i) {
                    byte[] rec = new byte[20];
                    if (!nativeReadExact(handle, rec, 0, 20)) {
                        ok = false;
                        break;
                    }
                    rects[i] = parseTileRecord(rec);
                }
                if (!ok) break;
                Frame f = readFrame(mem, slotBytes, n.width, n.height,
                        n.sequence, n.generation, n.ntiles, rects);
                if (f == null) {
                    // Lapped or torn: ask for a whole frame; the server re-seeds its hashes.
                    nativeSend(handle, resyncPacket());
                    continue;
                }
                listener.onTiles(f.width, f.height, f.tiles);
            } else {
                break;  // not the panel's stream any more
            }
        }
        if (handle != 0) {
            nativeClose(handle);
            nativeRelease(handle);
            handle = 0;
        }
        if (running) listener.onTorn();  // the loop ended on a break, not a stop
    }

    private void sleep() {
        try {
            Thread.sleep(500);
        } catch (InterruptedException e) {
            running = false;
        }
    }

    private static native long nativeConnect(String socketPath);

    private static native int nativeSlotBytes(long handle);

    private static native ByteBuffer nativeMap(long handle);

    private static native boolean nativeReadExact(long handle, byte[] buf, int off, int len);

    private static native boolean nativeSend(long handle, byte[] packet);

    private static native void nativeClose(long handle);

    private static native void nativeRelease(long handle);

    private PanelShm() {
        throw new AssertionError();
    }
}
