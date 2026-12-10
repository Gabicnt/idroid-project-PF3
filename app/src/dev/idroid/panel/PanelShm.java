// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.List;

/**
 * The panel's pictures with no copy through the kernel (PROTOCOL.md): the
 * memfd ikernel writes the changed tiles into, and its doorbell. The reader
 * waits on the doorbell, reads one generation from the mapping, and hands
 * the tiles to the panel, which applies them over the Bitmap it already has
 * (PanelView.applyTiles). If a generation is ever skipped or tears, the
 * reader stops and the TCP tiles take over for the rest of the run: the next
 * TCP connection starts with a full frame, which repairs any torn tile.
 *
 * The memfd and its doorbell reach the app as SCM_RIGHTS on a UNIX socket
 * (app/jni/panelshm.c, the same recvmsg pattern as display.c); the Java side
 * only ever reads the mapping. Where there is no JNI (or the server never
 * offers the memfd), nothing here runs and the TCP tiles carry the frames.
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

    /** The memfd's header, little-endian. Tile directory entries are 32 bytes. */
    static final int MAGIC = 0x4D464449;  // 'IDFM'
    static final int HEADER_SIZE = 64, TILE_ENTRY = 32;
    /** A generation is published whole: each frame advances it by exactly 2. */
    private static final int GENERATION_STEP = 2;

    /** One generation read from the memfd, its tiles copied out. */
    static final class Frame {
        final int generation, width, height;
        final List<PanelLink.Tile> tiles;
        Frame(int generation, int width, int height, List<PanelLink.Tile> tiles) {
            this.generation = generation;
            this.width = width;
            this.height = height;
            this.tiles = tiles;
        }
    }

    interface Listener {
        void onTiles(int width, int height, List<PanelLink.Tile> tiles);
        /** A generation was skipped or tore: the TCP tiles take over. */
        void onTorn();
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
        if (h != 0) nativeClose(h);  // wakes the doorbell wait, if it is in one
        if (reader != null) reader.interrupt();
    }

    /**
     * Reads one generation from the mapped memfd. Null where there is no
     * complete generation yet (empty, or being written) or where the
     * generation tore mid-read or fails its bounds: the caller tells the two
     * apart by the generation it sees now.
     */
    static Frame readGeneration(ByteBuffer mem) {
        mem.order(ByteOrder.LITTLE_ENDIAN);
        if (mem.getInt(0) != MAGIC) return null;  // not the panel's shared frame
        int gen0 = mem.getInt(4);
        if (gen0 == 0 || (gen0 & 1) != 0) return null;  // empty, or writing
        int width = mem.getInt(8), height = mem.getInt(12), count = mem.getInt(16);
        int dirOff = mem.getInt(20);
        if (width <= 0 || height <= 0 || width > 8192 || height > 8192
                || count < 0 || count > 4096 || dirOff < HEADER_SIZE) return null;
        if ((long) dirOff + (long) count * TILE_ENTRY > mem.capacity()) return null;
        List<PanelLink.Tile> tiles = new ArrayList<>(count);
        for (int i = 0; i < count; ++i) {
            int base = dirOff + i * TILE_ENTRY;
            int x = mem.getInt(base), y = mem.getInt(base + 4);
            int w = mem.getInt(base + 8), h = mem.getInt(base + 12);
            int off = mem.getInt(base + 16), size = mem.getInt(base + 20);
            if (w <= 0 || h <= 0 || x < 0 || y < 0 || x + w > width || y + h > height
                    || size != w * h * 4 || off < 0 || (long) off + size > mem.capacity()) return null;
            ByteBuffer src = mem.duplicate();
            src.position(off);
            src.limit(off + size);
            byte[] bytes = new byte[size];
            src.get(bytes);
            tiles.add(new PanelLink.Tile(x, y, w, h, ByteBuffer.wrap(bytes)));
        }
        if (mem.getInt(4) != gen0) return null;  // tore mid-read
        return new Frame(gen0, width, height, tiles);
    }

    private void readLoop() {
        ByteBuffer mem = null;
        int lastGen = 0;
        while (running) {
            if (handle == 0) {
                handle = nativeConnect(socketPath);
                if (handle == 0) {
                    sleep();
                    continue;
                }
                mem = nativeMap(handle);
                if (mem == null) {
                    nativeRelease(handle);
                    handle = 0;
                    sleep();
                    continue;
                }
                link.noteSharedMemory();
            }
            if (!nativeWaitDoorbell(handle)) break;  // closed
            Frame f = readGeneration(mem);
            if (f == null) {
                int now = mem.getInt(4);
                if (now != 0 && (now & 1) == 0 && now != lastGen) break;  // tore: a generation is lost
                continue;
            }
            if (f.generation == lastGen) continue;  // already applied
            if (f.generation != lastGen + GENERATION_STEP) break;  // skipped a generation
            lastGen = f.generation;
            listener.onTiles(f.width, f.height, f.tiles);
        }
        if (handle != 0) {
            nativeClose(handle);
            nativeRelease(handle);
            handle = 0;
        }
        if (running) listener.onTorn();  // the loop ended on a tear, not a stop
    }

    private void sleep() {
        try {
            Thread.sleep(500);
        } catch (InterruptedException e) {
            running = false;
        }
    }

    private static native long nativeConnect(String socketPath);

    private static native ByteBuffer nativeMap(long handle);

    private static native boolean nativeWaitDoorbell(long handle);

    private static native void nativeClose(long handle);

    private static native void nativeRelease(long handle);

    private PanelShm() {
        throw new AssertionError();
    }
}
