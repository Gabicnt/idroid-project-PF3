// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;
import java.io.IOException;

/**
 * The prepared shared cache's format version (tools/fwprep/cache.go): the marker
 * .idroid-cache-format beside the cache files says which fwprep prepared them. A cache
 * without the marker, or with an older version, was prepared by a fwprep whose bytes
 * differ — the dry-merge's rewrote libcorecrypto, which the FIPS self-test hashes —
 * and must be prepared again (FirmwareRecache) before booting.
 */
final class CacheFormat {
    /** The version this build's fwprep writes; keep in sync with cacheFormatVersion in tools/fwprep/cache.go. */
    static final int CURRENT_FORMAT = 1;
    /** The cache directory, under the root. */
    static final String CACHE_REL = "root/private/preboot/Cryptexes/OS/System/Library/Caches/com.apple.dyld";
    /** The marker's name, inside the cache directory. */
    static final String MARKER = ".idroid-cache-format";

    private CacheFormat() { }

    static File marker(Context c) {
        return new File(Kernel.home(c), CACHE_REL + "/" + MARKER);
    }

    /** The format version the marker claims, or 0 where there is none or it does not parse. */
    static int readFormat(Context c) {
        try (BufferedReader r = new BufferedReader(new FileReader(marker(c)))) {
            String line = r.readLine();
            if (line == null || !line.startsWith("idroid-cache-format ")) return 0;
            return Integer.parseInt(line.substring("idroid-cache-format ".length()).trim());
        } catch (IOException | RuntimeException e) {
            return 0;
        }
    }

    /** Is the installed root's cache from an older fwprep, needing to be prepared again? */
    static boolean needsRecache(Context c) {
        return Kernel.hasFirmware(c) && readFormat(c) != CURRENT_FORMAT;
    }
}
