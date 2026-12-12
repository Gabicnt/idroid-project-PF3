// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"flag"
	"fmt"
	"os"
	"path/filepath"
)

// recache prepares the shared cache of an installed root again, in place, from the
// cryptex image: for a root whose cache an older fwprep prepared (no format marker, or
// an older one — cache.go), where a full install would be wrong.
//
// A prepared cache cannot be prepared again from itself: the slide is not idempotent
// (a file is prepared once, from the firmware's own), and the rewrite replaced the
// original instructions, so the old cache's bytes cannot be un-rewritten either. The
// pristine cache comes from the cryptex image alone: the System volume, the registry,
// the Data volume (private/var) and the disk image are never touched, and the root is
// never removed. What changes is only the cache directory, swapped in at the end.
//
// The app runs this before booting, when the marker is stale (app/src/.../CacheFormat):
// it is what keeps an update over an installed system from booting on a cache whose
// libcorecrypto an older fwprep rewrote (the FIPS self-test hashes it). It never
// downloads anything itself: the cryptex member must already be in the firmware
// directory (the app fetches only that member when it is missing), or come from a
// local IPSW (-local-ipsw, as in install). It never deletes the firmware directory's
// contents either: whether the cryptex stays for a later recache is the caller's call.
//
// Stopping it part way is safe: the live cache directory is only swapped at the very
// end, by two renames, and a run stopped between them finds the old cache aside and
// puts it back (recoverCacheDir). A failed run leaves the installed root exactly as it
// was, and the marker still stale, so the next run tries again.
func recache(args []string) error {
	fl := flag.NewFlagSet("recache", flag.ExitOnError)
	firmware := fl.String("firmware", "", "directory of the downloaded members")
	root := fl.String("root", "", "the installed root, whose shared cache is prepared again")
	local := fl.Bool("local-ipsw", false, "read a seekable IPSW on stdin or a passed descriptor")
	socket := fl.String("local-ipsw-socket", "", "private Unix socket for IPSW descriptor")
	// install always targets the POCO F3, which has RCpc (p0probe), so LDAPR
	// is left native by default; -target-lrcpc=false keeps the LDAR rewrite.
	targetLRCPC := fl.Bool("target-lrcpc", true, "target host has RCpc: leave LDAPR native")
	fl.Parse(args)
	if *firmware == "" || *root == "" {
		usage()
	}
	if _, err := os.Stat(filepath.Join(*root, "sbin/launchd")); err != nil {
		return fmt.Errorf("%s: no firmware installed (no sbin/launchd): run install, not recache", *root)
	}
	if err := recoverCacheDir(*root); err != nil {
		return fmt.Errorf("restore the cache a stopped recache left aside: %w", err)
	}
	dir := cacheDir(*root)
	if _, err := os.Stat(dir); err != nil {
		return fmt.Errorf("%s: no shared cache in the root: run install, not recache", dir)
	}
	img := func(name string) string { return filepath.Join(*firmware, name) }
	open := func(name string) (*image, error) { return openImage(img(name)) }
	if *local {
		source := os.Stdin
		if *socket != "" {
			var err error
			source, err = receiveFirmwareFD(*socket)
			if err != nil {
				return err
			}
			defer source.Close()
		}
		archive, err := openLocalIPSW(source, firmwares[phoneDevice])
		if err != nil {
			return err
		}
		open = func(name string) (*image, error) {
			r, size, err := archive.section(name)
			if err != nil {
				return nil, err
			}
			return openImageSource(img(name), r, size)
		}
	}
	staging := *root + ".cache-new"
	os.RemoveAll(staging)
	defer os.RemoveAll(staging) // a failed run leaves nothing behind; a swap renames it away

	// The pristine cache, out of the cryptex image alone: no other member is read.
	step("extract")
	im, err := open(cryptexImage)
	if err != nil {
		return err
	}
	err = extract(im, cryptexCachePath, staging, nil, progressBytes)
	im.Close()
	if err != nil {
		return fmt.Errorf("shared cache: %w", err)
	}

	step("cache")
	if err := prepareCache(staging, HostOptions(),
		isaRewriteOptions{hostLRCPC: *targetLRCPC},
		func(done, total int) { fmt.Printf("progress %d %d\n", done, total) }); err != nil {
		return fmt.Errorf("shared cache: %w", err)
	}

	if err := swapCacheDir(*root, staging); err != nil {
		return err
	}
	step("done")
	return nil
}

// cacheDir is the prepared cache's directory inside a root.
func cacheDir(root string) string {
	return filepath.Join(root, "private/preboot/Cryptexes/OS/System/Library/Caches/com.apple.dyld")
}

// cryptexCachePath is that directory inside the cryptex image (which install extracts
// whole to private/preboot/Cryptexes/OS).
const cryptexCachePath = "System/Library/Caches/com.apple.dyld"

// recoverCacheDir puts back the cache a recache left aside when it was stopped between
// the swap's two renames: without it the root would have no cache directory at all.
// Nothing to do where the cache directory is in place, or where neither is there.
func recoverCacheDir(root string) error {
	dir := cacheDir(root)
	if _, err := os.Lstat(dir); err == nil {
		return nil
	}
	old := dir + ".old"
	if _, err := os.Lstat(old); err != nil {
		return nil
	}
	return os.Rename(old, dir)
}

// swapCacheDir moves the prepared cache in staging into the root's cache directory, in
// two renames on the same file system: the old cache aside, then the prepared one in.
// The old cache is removed only once the new one is in place; if the second rename
// fails, the old cache is put back, so the root still boots.
func swapCacheDir(root, staging string) error {
	dir := cacheDir(root)
	old := dir + ".old"
	os.RemoveAll(old)
	if err := os.Rename(dir, old); err != nil {
		return fmt.Errorf("move the old cache aside: %w", err)
	}
	if err := os.Rename(staging, dir); err != nil {
		os.Rename(old, dir) // best effort: leave the root bootable
		return fmt.Errorf("move the prepared cache in: %w", err)
	}
	if err := os.RemoveAll(old); err != nil {
		return fmt.Errorf("remove the old cache: %w", err)
	}
	return nil
}
