// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.util.Log;

import android.util.Base64;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Date;
import java.util.Enumeration;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.TimeZone;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/**
 * This project's own files for iOS's side that the package carries as assets and puts into
 * the root at every boot, so that they are always of the package's build: the speaker's
 * driver (guest/audio, scripts/build-audio.sh), which scripts/install-audio.sh puts there
 * from a computer, the installer and DNS daemons, and the optional camera provider.
 * The app also installs the managed preference for an 8-bit framebuffer.
 */
final class GuestFiles {
    private static final String TAG = "iDroid";

    private GuestFiles() { }

    static void install(Context c, File root) {
        if (Device.current(c) != Device.PHONE) {  // the daemons and the driver are built for iOS
            // fwprep's part of an update all the same: its daemon lists and the cache's code
            // patches for a root an older build prepared (iDroid's own jobs it leaves out there).
            daemonJobs(c, root);
            registry(c, root);
            return;
        }
        copy(c, "assets/audio/iDroidAudio.driver/", new File(root, "Library/Audio/Plug-Ins/HAL/iDroidAudio.driver"));
        copy(c, "assets/daemons/", new File(root, "usr/libexec"));
        daemonJobs(c, root);
        shallowFramebuffer(root);
        timeZone(root);
        registry(c, root);
        camera(c, root);
    }

    private static void camera(Context c, File root) {
        File staging = new File(c.getFilesDir(), "camera-provider");
        if (copy(c, "assets/camera/", staging) == 0) return;
        try {
            org.json.JSONObject lenses = CameraLink.capabilities(c);
            File inventory = new File(c.getFilesDir(), "camera-capabilities.json");
            android.util.AtomicFile file = new android.util.AtomicFile(inventory);
            FileOutputStream out = file.startWrite();
            try {
                out.write(lenses.toString().getBytes(java.nio.charset.StandardCharsets.UTF_8));
                file.finishWrite(out);
            } catch (IOException e) {
                file.failWrite(out);
                throw e;
            }
            if (lenses.length() == 0) return;
            File fwprep = new File(c.getApplicationInfo().nativeLibraryDir, "libfwprep.so");
            Process p = new ProcessBuilder(fwprep.getPath(), "camera", root.getPath(),
                    new File(staging, "ISP.mediacapture").getPath(), inventory.getPath())
                    .redirectErrorStream(true)
                    .redirectOutput(new File(c.getFilesDir(), "fwprep-camera.log")).start();
            if (!p.waitFor(30, java.util.concurrent.TimeUnit.SECONDS)) {
                p.destroyForcibly();
                Log.w(TAG, "Camera preparation timed out");
            } else if (p.exitValue() != 0) Log.w(TAG, "Camera preparation failed (files/fwprep-camera.log)");
        } catch (IOException | android.hardware.camera2.CameraAccessException | org.json.JSONException | SecurityException e) {
            Log.w(TAG, "Cannot prepare camera", e);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    /**
     * iOS's time zone, Android's: /var/db/timezone/localtime names the zone, as the firmware's
     * own Settings writes it (a link into /var/db/timezone/zoneinfo, which tzinit points at the
     * system's zone data). `fwprep data` makes a Data volume with UTC there; without this the
     * status bar's clock is the phone's less its offset from UTC. Set at every boot, so that a
     * zone Android changed to while iOS was off holds at the next. A zone the firmware's data
     * does not have leaves the link as it is.
     */
    private static void timeZone(File root) {
        String zone = java.util.TimeZone.getDefault().getID();
        if (!zone.matches("[A-Za-z0-9_+-]+(/[A-Za-z0-9_+-]+)*")) return;
        if (!new File(root, "usr/share/zoneinfo.default/" + zone).isFile()) {
            Log.w(TAG, "iOS's zone data has no " + zone + ": its time zone stays as it is");
            return;
        }
        File link = new File(root, "private/var/db/timezone/localtime");
        String target = "/var/db/timezone/zoneinfo/" + zone;
        try {
            if (target.equals(android.system.Os.readlink(link.getPath()))) return;
        } catch (android.system.ErrnoException e) {
            // No link yet, or not a link: made below.
        }
        try {
            File fresh = new File(link.getPath() + ".new");
            fresh.delete();
            link.getParentFile().mkdirs();
            android.system.Os.symlink(target, fresh.getPath());
            android.system.Os.rename(fresh.getPath(), link.getPath());
        } catch (android.system.ErrnoException e) {
            Log.w(TAG, "cannot set iOS's time zone", e);
        }
    }

    /**
     * The IOKit registry of this build's fwprep: `fwprep registry -root` makes it again when an
     * older one made it, from the device tree the root keeps, or, in a root installed before
     * it kept one, from the download's or by updating the existing registry in place.
     */
    private static void registry(Context c, File root) {
        File fwprep = new File(c.getApplicationInfo().nativeLibraryDir, "libfwprep.so");
        if (!fwprep.exists()) return;
        File tree = new File(FirmwareDownload.dir(c), Device.current(c).deviceTree());
        java.util.List<String> cmd = new java.util.ArrayList<>(
                Arrays.asList(fwprep.getPath(), "registry", "-root", root.getPath()));
        if (tree.exists()) cmd.add(tree.getPath());
        try {
            Process p = new ProcessBuilder(cmd)
                    .redirectErrorStream(true)
                    .redirectOutput(new File(root.getParentFile(), "fwprep-registry.log"))
                    .start();
            if (!p.waitFor(30, java.util.concurrent.TimeUnit.SECONDS)) p.destroy();
            else if (p.exitValue() != 0) Log.w(TAG, "fwprep registry failed (files/fwprep-registry.log)");
        } catch (IOException e) {
            Log.w(TAG, "cannot make the registry again", e);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    /**
     * Core Animation composites into an 8-bit framebuffer: a managed preference of the user,
     * CAEnableDeepFramebuffer false, which `fwprep data` writes into a Data volume it makes, and
     * this into one made before. Without it the firmware's display (extended colour) gets a
     * deep framebuffer, RGB10A8_2P_XR10 with its alpha in a plane of its own, whose pipelines
     * read that plane in place, which a GPU without VK_EXT_attachment_feedback_loop_layout
     * cannot (backboardd aborts), and whose 10-bit words the display shows as 8-bit ones.
     * A file there with the key already false is left as it is; one with it true is
     * set false, and one without it gains it — in whatever form the file is in.
     * (V19) fwprep writes this file as a binary plist, so the old code — which
     * only knew XML and left any file containing the key alone — left a binary
     * file with the key true untouched, and never set a true XML value false.
     */
    private static void shallowFramebuffer(File root) {
        File f = new File(root, "private/var/Managed Preferences/mobile/.GlobalPreferences.plist");
        String key = "CAEnableDeepFramebuffer";
        try {
            if (!f.exists()) {
                putPlist(f, freshPlist(key).getBytes(StandardCharsets.UTF_8));
                return;
            }
            byte[] all = readAll(f);
            if (isBinaryPlist(all)) {
                Bplist plist = new Bplist(all);
                int flipped = plist.setFalse(key);
                if (flipped > 0) {
                    putPlist(f, all);  // the bool flipped in place, same size
                } else if (flipped == 0) {
                    // already false: leave it
                } else {
                    // Key absent: rebuild the file as XML, keeping every key.
                    Object model = plist.parseObject(plist.topObject);
                    if (!(model instanceof Map)) throw new IOException("top object is not a dict");
                    @SuppressWarnings("unchecked")
                    Map<String, Object> top = (Map<String, Object>) model;
                    top.put(key, Boolean.FALSE);
                    putPlist(f, toXmlPlist(top).getBytes(StandardCharsets.UTF_8));
                }
                return;
            }
            // XML: string-edit, on ISO-8859-1 so every byte round-trips
            // (the key and the tags are ASCII; the rest is left alone).
            String xml = new String(all, StandardCharsets.ISO_8859_1);
            int ki = xml.indexOf("<key>" + key + "</key>");
            if (ki >= 0) {
                int after = ki + "<key>".length() + key.length() + "</key>".length();
                int nextKey = xml.indexOf("<key>", after);
                int trueAt = xml.indexOf("<true/>", after);
                int falseAt = xml.indexOf("<false/>", after);
                if (trueAt >= 0 && (nextKey < 0 || trueAt < nextKey) && (falseAt < 0 || trueAt < falseAt)) {
                    xml = xml.substring(0, trueAt) + "<false/>" + xml.substring(trueAt + "<true/>".length());
                    putPlist(f, xml.getBytes(StandardCharsets.ISO_8859_1));
                } else if (falseAt >= 0 && (nextKey < 0 || falseAt < nextKey) && (trueAt < 0 || falseAt < trueAt)) {
                    // already false: leave it
                } else {
                    Log.w(TAG, "cannot set the framebuffer's depth: " + key + " is not a bool in " + f);
                }
            } else {
                int dictEnd = xml.lastIndexOf("</dict>");
                if (dictEnd < 0) {
                    Log.w(TAG, "cannot set the framebuffer's depth: no dict in " + f);
                } else {
                    xml = xml.substring(0, dictEnd) + "\t<key>" + key + "</key>\n\t<false/>\n" + xml.substring(dictEnd);
                    putPlist(f, xml.getBytes(StandardCharsets.ISO_8859_1));
                }
            }
        } catch (IOException e) {
            Log.w(TAG, "cannot set the framebuffer's depth", e);
        }
    }

    private static String freshPlist(String key) {
        return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                + "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                + "<plist version=\"1.0\">\n<dict>\n\t<key>" + key + "</key>\n\t<false/>\n</dict>\n</plist>\n";
    }

    /** A plist's bytes into place, as a new file renamed over: a process that has the old one mapped keeps its own. */
    private static void putPlist(File f, byte[] bytes) throws IOException {
        if (!f.getParentFile().isDirectory() && !f.getParentFile().mkdirs()) throw new IOException("no " + f.getParent());
        File fresh = new File(f.getPath() + ".new");
        try (OutputStream out = new FileOutputStream(fresh)) {
            out.write(bytes);
        }
        fresh.setReadable(true, false);
        if (!fresh.renameTo(f)) throw new IOException("cannot put " + f + " in place");
    }

    private static boolean isBinaryPlist(byte[] b) {
        return b.length >= 8 && "bplist00".equals(new String(b, 0, 8, StandardCharsets.US_ASCII));
    }

    /**
     * A binary plist (bplist00), read-only: the trailer and offset table, and a generic
     * model (dict, array, string, integer, real, bool, data, date) for rebuilding one
     * as XML. Anything it cannot read is an IOException, never a half-written file:
     * the caller leaves the file alone on it.
     */
    private static final class Bplist {
        final byte[] b;
        final int offsetIntSize, objectRefSize;
        final long numObjects, topObject, offsetTableOffset;

        Bplist(byte[] b) throws IOException {
            this.b = b;
            if (b.length < 8 + 32 || !isBinaryPlist(b)) throw new IOException("not a binary plist");
            int trailer = b.length - 32;
            offsetIntSize = b[trailer + 6] & 0xFF;
            objectRefSize = b[trailer + 7] & 0xFF;
            numObjects = readBE(trailer + 8, 8);
            topObject = readBE(trailer + 16, 8);
            offsetTableOffset = readBE(trailer + 24, 8);
            if (offsetIntSize < 1 || offsetIntSize > 8 || objectRefSize < 1 || objectRefSize > 8
                    || numObjects < 1 || numObjects > Integer.MAX_VALUE
                    || topObject >= numObjects || offsetTableOffset >= b.length)
                throw new IOException("bad binary plist trailer");
        }

        void need(long off, long len) throws IOException {
            if (off < 0 || len < 0 || off + len > b.length) throw new IOException("binary plist: read past the end");
        }

        long readBE(long off, int bytes) throws IOException {
            need(off, bytes);
            long v = 0;
            for (int i = 0; i < bytes; i++) v = (v << 8) | (b[(int) off + i] & 0xFF);
            return v;
        }

        long offsetOf(long ref) throws IOException {
            if (ref < 0 || ref >= numObjects) throw new IOException("binary plist: bad object reference");
            return readBE(offsetTableOffset + ref * offsetIntSize, offsetIntSize);
        }

        long readRef(long off) throws IOException {
            return readBE(off, objectRefSize);
        }

        /** A length and the offset its data starts at: the low nibble, or an int object after a 0xF marker. */
        long[] readLength(long off) throws IOException {
            need(off, 1);
            int info = b[(int) off] & 0x0F;
            if (info != 0x0F) return new long[]{info, off + 1};
            need(off + 1, 1);
            int intBytes = 1 << (b[(int) off + 1] & 0x0F);
            if (intBytes > 8) throw new IOException("binary plist: length too long");
            return new long[]{readBE(off + 2, intBytes), off + 2 + intBytes};
        }

        /** The object a reference points at: dict, array, string, integer, real, bool, data or date. */
        Object parseObject(long ref) throws IOException {
            long off = offsetOf(ref);
            need(off, 1);
            int marker = b[(int) off] & 0xFF;
            int type = marker >> 4, info = marker & 0x0F;
            switch (type) {
                case 0:
                    if (marker == 0x08) return Boolean.FALSE;
                    if (marker == 0x09) return Boolean.TRUE;
                    if (marker == 0x00) return null;
                    throw new IOException("binary plist: bad simple object");
                case 1: {
                    int bytes = 1 << info;
                    if (bytes > 8) throw new IOException("binary plist: integer too long");
                    long v = readBE(off + 1, bytes);
                    if (bytes < 8 && (v & (1L << (bytes * 8 - 1))) != 0) v |= -1L << (bytes * 8);
                    return v;
                }
                case 2: {
                    int bytes = 1 << info;
                    if (bytes == 4) return (double) Float.intBitsToFloat((int) readBE(off + 1, 4));
                    if (bytes == 8) return Double.longBitsToDouble(readBE(off + 1, 8));
                    throw new IOException("binary plist: bad real");
                }
                case 3: {
                    if (info != 3) throw new IOException("binary plist: bad date");
                    double seconds = Double.longBitsToDouble(readBE(off + 1, 8));
                    return new Date((long) ((seconds + 978307200.0) * 1000.0));  // 2001-01-01 to Unix epoch
                }
                case 4: {
                    long[] len = readLength(off);
                    need(len[1], len[0]);
                    return Arrays.copyOfRange(b, (int) len[1], (int) (len[1] + len[0]));
                }
                case 5: {
                    long[] len = readLength(off);
                    need(len[1], len[0]);
                    return new String(b, (int) len[1], (int) len[0], StandardCharsets.US_ASCII);
                }
                case 6: {
                    long[] len = readLength(off);
                    need(len[1], len[0] * 2);
                    return new String(b, (int) len[1], (int) (len[0] * 2), StandardCharsets.UTF_16BE);
                }
                case 0xA: {
                    long[] len = readLength(off);
                    if (len[0] > Integer.MAX_VALUE) throw new IOException("binary plist: array too long");
                    List<Object> list = new ArrayList<>();
                    for (long i = 0; i < len[0]; i++) list.add(parseObject(readRef(len[1] + i * objectRefSize)));
                    return list;
                }
                case 0xD: {
                    long[] len = readLength(off);
                    long keysOff = len[1], valsOff = keysOff + len[0] * objectRefSize;
                    Map<String, Object> map = new LinkedHashMap<>();
                    for (long i = 0; i < len[0]; i++) {
                        Object k = parseObject(readRef(keysOff + i * objectRefSize));
                        if (!(k instanceof String)) throw new IOException("binary plist: dict key is not a string");
                        map.put((String) k, parseObject(readRef(valsOff + i * objectRefSize)));
                    }
                    return map;
                }
                default:
                    throw new IOException("binary plist: unsupported object");
            }
        }

        /**
         * The top dict's `key` set false: 1 where its bool was flipped in
         * place (0x09 true to 0x08 false, the same size), 0 where it was
         * already false, -1 where the key is absent. A value that is not
         * a bool, or a top object that is not a dict, is an IOException:
         * the caller leaves the file alone on it.
         */
        int setFalse(String key) throws IOException {
            long topOff = offsetOf(topObject);
            need(topOff, 1);
            if ((b[(int) topOff] >> 4) != 0xD) throw new IOException("binary plist: top object is not a dict");
            long[] len = readLength(topOff);
            long keysOff = len[1], valsOff = keysOff + len[0] * objectRefSize;
            for (long i = 0; i < len[0]; i++) {
                Object k = parseObject(readRef(keysOff + i * objectRefSize));
                if (!key.equals(k)) continue;
                long valOff = offsetOf(readRef(valsOff + i * objectRefSize));
                need(valOff, 1);
                int vm = b[(int) valOff] & 0xFF;
                if (vm == 0x09) {
                    b[(int) valOff] = 0x08;
                    return 1;
                }
                if (vm == 0x08) return 0;
                throw new IOException("binary plist: " + key + " is not a bool");
            }
            return -1;
        }
    }

    /** A generic plist model (from Bplist) as XML, keeping every key. Null has no XML form and fails. */
    private static String toXmlPlist(Object value) throws IOException {
        StringBuilder out = new StringBuilder();
        out.append("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n");
        out.append("<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n");
        out.append("<plist version=\"1.0\">\n");
        writeXmlValue(out, value, 0);
        out.append("</plist>\n");
        return out.toString();
    }

    private static void writeXmlValue(StringBuilder out, Object v, int depth) throws IOException {
        StringBuilder indent = new StringBuilder();
        for (int i = 0; i < depth; i++) indent.append('\t');
        if (v instanceof Boolean) {
            out.append(indent).append((Boolean) v ? "<true/>\n" : "<false/>\n");
        } else if (v instanceof Long) {
            out.append(indent).append("<integer>").append(v).append("</integer>\n");
        } else if (v instanceof Double) {
            out.append(indent).append("<real>").append(v).append("</real>\n");
        } else if (v instanceof String) {
            out.append(indent).append("<string>").append(xmlEscape((String) v)).append("</string>\n");
        } else if (v instanceof byte[]) {
            out.append(indent).append("<data>").append(Base64.encodeToString((byte[]) v, Base64.DEFAULT)).append("</data>\n");
        } else if (v instanceof Date) {
            SimpleDateFormat fmt = new SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ss'Z'", Locale.ROOT);
            fmt.setTimeZone(TimeZone.getTimeZone("UTC"));
            out.append(indent).append("<date>").append(fmt.format((Date) v)).append("</date>\n");
        } else if (v instanceof List) {
            out.append(indent).append("<array>\n");
            for (Object item : (List<?>) v) writeXmlValue(out, item, depth + 1);
            out.append(indent).append("</array>\n");
        } else if (v instanceof Map) {
            out.append(indent).append("<dict>\n");
            for (Map.Entry<?, ?> e : ((Map<?, ?>) v).entrySet()) {
                if (!(e.getKey() instanceof String)) throw new IOException("XML plist: dict key is not a string");
                out.append(indent).append("\t<key>").append(xmlEscape((String) e.getKey())).append("</key>\n");
                writeXmlValue(out, e.getValue(), depth + 1);
            }
            out.append(indent).append("</dict>\n");
        } else {
            throw new IOException("XML plist: unsupported value");
        }
    }

    private static String xmlEscape(String s) {
        return s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;");
    }

    /**
     * fwprep owns the job cache, which a firmware install replaces: `fwprep job` decides what
     * a root needs (an older prune version, a missing stamp, iDroid's jobs, the guest daemons
     * present) and changes nothing where it is current, so it runs before every boot.
     */
    private static void daemonJobs(Context c, File root) {
        if (!new File(root, "System/Library/xpc/launchd.plist").exists()) return;
        File fwprep = new File(c.getApplicationInfo().nativeLibraryDir, "libfwprep.so");
        if (!fwprep.exists()) {
            Log.w(TAG, "no fwprep in this build: cannot register guest daemons");
            return;
        }
        try {
            // (V23) always run it: fwprep job is idempotent (DeepEqual on
            // the jobs it wants), and the old skip — the cache containing
            // "dev.idroid.installd" — went stale whenever a job's
            // arguments changed, leaving the daemons registered with the
            // old ones. A missing cache is a no-op for fwprep job.
            Process p = new ProcessBuilder(fwprep.getPath(), "job", "-root", root.getPath())
                    .redirectErrorStream(true)
                    .redirectOutput(new File(root.getParentFile(), "fwprep-job.log"))
                    .start();
            if (!p.waitFor(30, java.util.concurrent.TimeUnit.SECONDS)) {
                p.destroy();
                if (!p.waitFor(30, java.util.concurrent.TimeUnit.SECONDS)) p.destroyForcibly();
                try { p.waitFor(); } catch (InterruptedException e) { Thread.currentThread().interrupt(); }
                Log.w(TAG, "fwprep job timed out (files/fwprep-job.log)");
            } else if (p.exitValue() != 0) Log.w(TAG, "fwprep job failed (files/fwprep-job.log)");
        } catch (IOException e) {
            Log.w(TAG, "cannot register guest daemons", e);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    /**
     * The package's files under `prefix` into `to`, where they differ; none: nothing.
     * Returns how many files the package has there (0 also when it cannot be read).
     */
    private static int copy(Context c, String prefix, File to) {
        int files = 0;
        try (ZipFile apk = new ZipFile(c.getApplicationInfo().sourceDir)) {
            for (Enumeration<? extends ZipEntry> all = apk.entries(); all.hasMoreElements(); ) {
                ZipEntry e = all.nextElement();
                if (e.isDirectory() || !e.getName().startsWith(prefix)) continue;
                files++;
                File f = new File(to, e.getName().substring(prefix.length()));
                if (!f.getCanonicalPath().startsWith(to.getCanonicalPath() + File.separator)) continue;
                f.getParentFile().mkdirs();
                byte[] bytes;
                try (InputStream in = apk.getInputStream(e)) {
                    bytes = readAll(in);
                }
                if (f.exists() && f.length() == bytes.length && Arrays.equals(bytes, readAll(f))) continue;
                // A new file, not the old one written over: a process that has it mapped keeps its own.
                File fresh = new File(f.getPath() + ".new");
                try (OutputStream out = new FileOutputStream(fresh)) {
                    out.write(bytes);
                }
                if (!fresh.renameTo(f)) throw new IOException("cannot put " + f + " in place");
                f.setExecutable(true, false);
            }
        } catch (IOException e) {
            Log.w(TAG, "cannot install " + prefix, e);
            return 0;
        }
        return files;
    }

    private static byte[] readAll(InputStream in) throws IOException {
        ByteArrayOutputStream all = new ByteArrayOutputStream();
        byte[] buf = new byte[65536];
        for (int n; (n = in.read(buf)) > 0; ) all.write(buf, 0, n);
        return all.toByteArray();
    }

    private static byte[] readAll(File f) throws IOException {
        try (InputStream in = new FileInputStream(f)) {
            return readAll(in);
        }
    }
}
