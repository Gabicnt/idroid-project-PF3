// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.io.IOException;

/**
 * Swapping a prepared root into place (FirmwareInstall): the live root is
 * only ever moved aside, never deleted first — deleting it and then
 * renaming the new one in leaves no root at all (and no Data volume) if
 * the process dies or the rename fails between the two steps. Two renames
 * on the same file system, like the recache's swapCacheDir: the old root
 * aside, the new one in, and only then the old one removed. A run stopped
 * between the renames is recovered by the next install or boot.
 */
final class RootSwap {
    private RootSwap() { }

    /** Puts back a root a stopped swap left aside (root missing, root.old there). */
    static void recover(File root) {
        if (root.exists()) return;
        File old = new File(root.getPath() + ".old");
        if (old.exists()) old.renameTo(root);
    }

    /**
     * Moves the prepared root in staging into place. Throws where the swap
     * cannot be made, leaving the old root where it was.
     */
    static void swap(File root, File staging) throws IOException {
        File old = new File(root.getPath() + ".old");
        deleteTree(old); // a stale leftover of a swap that ran to its end
        if (root.exists() && !root.renameTo(old))
            throw new IOException("cannot move the old " + root + " aside");
        if (!staging.renameTo(root)) {
            if (old.exists()) old.renameTo(root); // best effort: leave the old root in place
            throw new IOException("cannot rename " + staging);
        }
        if (!deleteTree(old)) throw new IOException("cannot remove the old " + root);
    }

    /** Removes a file tree; true where nothing is left (or was ever there). */
    static boolean deleteTree(File f) {
        if (f.isDirectory() && !java.nio.file.Files.isSymbolicLink(f.toPath())) {
            File[] all = f.listFiles();
            if (all != null) for (File c : all) deleteTree(c);
        }
        return f.delete() || !f.exists();
    }
}
