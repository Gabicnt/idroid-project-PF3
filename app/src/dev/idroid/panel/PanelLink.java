// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.DataInputStream;
import java.io.EOFException;
import java.io.IOException;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.LinkedBlockingQueue;

/**
 * The client end of ikernel's panel link (kernel/hostlink.h): frames and the panel's power
 * state come in, touches and button changes go out. Reconnects for as long as it runs.
 *
 * Frames come VNC-style: a full frame ('IDFB') when the picture or its size first
 * appears, then tile updates ('IDFT') with only the 128x128 tiles that changed,
 * which the listener applies over the picture it already has. The client asks for
 * tiles with 'IDTL'; without it the server sends full frames, as before.
 */
final class PanelLink {
    static final int PORT = 27042;
    private static final int FRAME = 0x42464449;  // 'IDFB'
    private static final int TILES = 0x54464449;  // 'IDFT'
    private static final int POWER = 0x57504449;  // 'IDPW'
    private static final int TOUCH = 0x43544449;  // 'IDTC'
    private static final int KEY = 0x594B4449;    // 'IDKY'
    private static final int WHEEL = 0x52434449;  // 'IDCR'
    private static final int TIME = 0x4D544449;   // 'IDTM'
    private static final int NO_PICTURES = 0x504E4449;  // 'IDNP'
    private static final int TAKES_TILES = 0x4C544449;  // 'IDTL'
    /** Tiles are 128x128 on a 128-pixel grid, clipped at the frame's edges. */
    static final int TILE = 128;

    static final int DOWN = 0, MOVE = 1, UP = 2, CANCEL = 3;
    /** HID consumer page usages of the phone's buttons. */
    static final int USAGE_POWER = 0x30, USAGE_VOLUME_UP = 0xE9, USAGE_VOLUME_DOWN = 0xEA;
    /** A watch's Digital Crown, pressed (a phone's Home button). */
    static final int USAGE_HOME = 0x40;

    /** One changed tile: its rectangle in pixels (origin top left) and its RGBA bytes. */
    static final class Tile {
        final int x, y, w, h;
        final ByteBuffer pixels;  // w * h * 4 bytes, position 0
        Tile(int x, int y, int w, int h, ByteBuffer pixels) {
            this.x = x;
            this.y = y;
            this.w = w;
            this.h = h;
            this.pixels = pixels;
        }
    }

    interface Listener {
        /** A frame: width * height RGBA pixels in `pixels` (valid until the call returns). */
        void onFrame(int width, int height, ByteBuffer pixels);
        /** Changed tiles of a frame of `width` x `height`: apply each over the picture kept. */
        void onTiles(int width, int height, List<Tile> tiles);
        void onPower(boolean on);
        /** How often iOS draws at most, a second: what this screen should refresh at. */
        void onRefreshRate(int hz);
        void onConnection(PanelLink source, boolean connected);
    }

    private final Listener listener;
    private final LinkedBlockingQueue<byte[]> outgoing = new LinkedBlockingQueue<>();
    private volatile boolean running = true;
    private volatile Socket socket;
    private volatile boolean sharedMemory;  // the memfd path is up: the same picture comes over
    // the shm socket, so this link's frames are read and dropped (the socket stays open for
    // input, and power still comes through here). There is no 'IDSM': the kernel has no such
    // packet — its TCP reader closes the connection on any magic it does not know.
    private long touchTime;  // the time the server has for the touches that follow
    private Thread reader, writer;

    PanelLink(Listener listener) {
        this.listener = listener;
    }

    void start() {
        reader = new Thread(this::readLoop, "panel-link-in");
        writer = new Thread(this::writeLoop, "panel-link-out");
        reader.start();
        writer.start();
    }

    void stop() {
        running = false;
        Socket s = socket;
        if (s != null) {
            try { s.close(); } catch (IOException ignored) { }
        }
        reader.interrupt();
        writer.interrupt();
    }

    /**
     * A touch change that happened at `nanos` of the monotonic clock (a MotionEvent's time);
     * 0: now, as the server gets it.
     */
    synchronized void touch(long nanos, int finger, int phase, float x, float y) {
        if (nanos != touchTime) {
            touchTime = nanos;
            send(packet(TIME).putLong(nanos).putLong(0));
        }
        send(packet(TOUCH).putInt(finger).putInt(phase).putFloat(x).putFloat(y));
    }

    void key(int usage, boolean down) {
        send(packet(KEY).putInt(0x0C).putInt(usage).putInt(down ? 1 : 0).putInt(0));
    }

    /**
     * The shared-memory path is up (PanelShm holds the memfd): this link's
     * frames are ignored from here on — the same picture arrives over the shm
     * socket. The TCP socket stays open (input still goes over it), and the
     * server keeps sending its frames; they are read and dropped. No packet:
     * the kernel has no 'IDSM' (PROTOCOL.md).
     */
    void noteSharedMemory() {
        sharedMemory = true;
    }

    /**
     * The shared-memory path tore: this link's frames carry the picture again.
     * The TCP stream never stopped, so its next tiles apply over the Bitmap
     * the shm path kept — the same pixels, from the same picture — and the
     * next (re)connect starts with a full frame, which repairs any torn tile.
     */
    void dropSharedMemory() {
        sharedMemory = false;
    }

    /** A wheel's turn (a watch's Digital Crown), in a scroll event's units: positive scrolls down. */
    void wheel(float turn) {
        send(packet(WHEEL).putFloat(turn).putInt(0).putInt(0).putInt(0));
    }

    private static ByteBuffer packet(int magic) {
        return ByteBuffer.allocate(20).order(ByteOrder.LITTLE_ENDIAN).putInt(magic);
    }

    private void send(ByteBuffer packet) {
        if (socket != null) outgoing.offer(packet.array());
    }

    private static int readIntLE(DataInputStream in) throws IOException {
        int b0 = in.read(), b1 = in.read(), b2 = in.read(), b3 = in.read();
        if ((b0 | b1 | b2 | b3) < 0) throw new EOFException();
        return b0 | (b1 << 8) | (b2 << 16) | (b3 << 24);
    }

    private void readLoop() {
        ByteBuffer pixels = null;
        byte[] header = new byte[16];
        while (running) {
            try (Socket s = new Socket()) {
                s.connect(new InetSocketAddress("127.0.0.1", PORT), 1000);
                s.setTcpNoDelay(true);
                synchronized (this) {  // a new server has no time for the touches yet
                    outgoing.clear();
                    touchTime = 0;
                    socket = s;
                }
                // Tiles instead of full frames, and none of the GPU's pictures.
                send(packet(TAKES_TILES).putInt(1).putInt(0).putInt(0).putInt(0));
                // The pictures the GPU's host shows come as its buffers (DisplayLink), not here.
                if (DisplayLink.LOADED) send(packet(NO_PICTURES).putInt(1).putInt(0).putInt(0).putInt(0));
                listener.onConnection(this, true);
                DataInputStream in = new DataInputStream(s.getInputStream());
                while (running) {
                    in.readFully(header);
                    ByteBuffer h = ByteBuffer.wrap(header).order(ByteOrder.LITTLE_ENDIAN);
                    int magic = h.getInt(), a = h.getInt(), b = h.getInt();
                    if (magic == POWER) {
                        if (b > 0) listener.onRefreshRate(b);
                        listener.onPower(a != 0);
                    } else if (magic == FRAME && a > 0 && b > 0 && a <= 8192 && b <= 8192) {
                        int size = a * b * 4;
                        if (pixels == null || pixels.capacity() != size) pixels = ByteBuffer.allocate(size);
                        in.readFully(pixels.array(), 0, size);
                        // The memfd path carries the same picture: read and drop.
                        if (!sharedMemory) {
                            pixels.rewind();
                            listener.onFrame(a, b, pixels);
                        }
                    } else if (magic == TILES && a > 0 && b > 0 && a <= 8192 && b <= 8192) {
                        List<Tile> tiles = readTiles(in, a, b);
                        if (!sharedMemory) listener.onTiles(a, b, tiles);
                    } else {
                        throw new IOException("unexpected message " + Integer.toHexString(magic));
                    }
                }
            } catch (IOException e) {
                // Not running yet, or gone: try again.
            } finally {
                if (socket != null) {
                    socket = null;
                    listener.onConnection(this, false);
                }
            }
            try {
                Thread.sleep(500);
            } catch (InterruptedException e) {
                return;
            }
        }
    }

    /** Reads one tile update: a count, then per tile its rectangle and its RGBA bytes. */
    private static List<Tile> readTiles(DataInputStream in, int width, int height) throws IOException {
        int count = readIntLE(in);
        if (count < 0 || count > 4096) throw new IOException("bad tile count " + count);
        List<Tile> tiles = new ArrayList<>(count);
        for (int i = 0; i < count; ++i) {
            int x = readIntLE(in), y = readIntLE(in), w = readIntLE(in), h = readIntLE(in);
            if (w <= 0 || h <= 0 || x < 0 || y < 0 || x + w > width || y + h > height)
                throw new IOException("bad tile " + x + "," + y + " " + w + "x" + h);
            byte[] bytes = new byte[w * h * 4];
            in.readFully(bytes);
            tiles.add(new Tile(x, y, w, h, ByteBuffer.wrap(bytes)));
        }
        return tiles;
    }

    private void writeLoop() {
        while (running) {
            try {
                byte[] packet = outgoing.take();
                Socket s = socket;
                if (s == null) continue;
                OutputStream out = s.getOutputStream();
                out.write(packet);
                out.flush();
            } catch (InterruptedException e) {
                return;
            } catch (IOException e) {
                // The reader notices the broken connection and reconnects.
            }
        }
    }
}
