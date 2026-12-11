// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// mustNotPanic runs fn and converts a panic into a test error, so one
// truncated input fails its own subtest instead of aborting the binary.
func mustNotPanic(t *testing.T, name string, fn func() error) error {
	t.Helper()
	var err error
	func() {
		defer func() {
			if r := recover(); r != nil {
				t.Errorf("%s: panicked: %v", name, r)
			}
		}()
		err = fn()
	}()
	return err
}

// realSubcache returns the smallest real subcache of the 27.2.1 firmware
// (dyld_shared_cache_arm64e.27, 32 KiB), or skips the test when the
// firmware is not checked out. The fixture is read-only: every test
// copies it into a temp dir first.
func realSubcache(t *testing.T) string {
	t.Helper()
	if dir := os.Getenv("FWPREP_FIXTURE_DIR"); dir != "" {
		if p := filepath.Join(dir, "dyld_shared_cache_arm64e.27"); fileExists(p) {
			return p
		}
	}
	// go test runs with the package directory as the working directory.
	if p := "../../../firmware/cryptex-os/dyld_shared_cache_arm64e.27"; fileExists(p) {
		return p
	}
	t.Skip("real subcache fixture not found (set FWPREP_FIXTURE_DIR)")
	return ""
}

func fileExists(p string) bool {
	_, err := os.Stat(p)
	return err == nil
}

func copyFixture(t *testing.T, src string, size int64) (dir, path string) {
	t.Helper()
	orig, err := os.ReadFile(src)
	if err != nil {
		t.Fatalf("read fixture: %v", err)
	}
	if size >= 0 && size < int64(len(orig)) {
		orig = orig[:size]
	}
	dir = t.TempDir()
	path = filepath.Join(dir, "dyld_shared_cache_arm64e.27")
	if err := os.WriteFile(path, orig, 0o644); err != nil {
		t.Fatalf("write truncated copy: %v", err)
	}
	return dir, path
}

func TestTruncatedCacheReturnsError(t *testing.T) {
	src := realSubcache(t)
	// Truncation points of the real .27 subcache (32 KiB, one
	// executable mapping [0, 0x4000)): every cut that removes a byte
	// the parser needs must be an error, never a panic. The 0x4000
	// cut is the boundary: the mapping fits exactly, so it must still
	// succeed (the check is <=, not <).
	cases := []struct {
		name    string
		size    int64
		wantErr bool
	}{
		{"empty", 0, true},
		{"smaller-than-header", 0x100, true},
		{"header-only", 0x200, true},
		{"mid-mapping-table", 0x240, true},
		{"mid-mapping-data", 0x1000, true},
		{"one-byte-short-of-mapping", 0x3FFF, true},
		{"exactly-mapping-end", 0x4000, false},
		{"intact", -1, false},
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			for _, entry := range []string{"prepareCache", "patchCache"} {
				dir, _ := copyFixture(t, src, c.size)
				err := mustNotPanic(t, entry, func() error {
					if entry == "prepareCache" {
						return prepareCache(dir, Options{}, isaRewriteOptions{}, nil)
					}
					return patchCache(dir, isaRewriteOptions{})
				})
				if c.wantErr && err == nil {
					t.Errorf("%s on %s-cut file: got nil error; want an error", entry, c.name)
				}
				if !c.wantErr && err != nil {
					t.Errorf("%s on %s-cut file: got error %v; want nil", entry, c.name, err)
				}
			}
		})
	}
}

func TestCorruptHeaderReturnsError(t *testing.T) {
	src := realSubcache(t)
	// Flip header fields to nonsense and assert the parser errors
	// instead of panicking (or silently parsing garbage).
	cases := []struct {
		name string
		mut  func(b []byte)
	}{
		{"plain-table-offset-huge", func(b []byte) { le.PutUint32(b[0x10:], 0xFFFFFF00) }},
		{"plain-table-count-huge", func(b []byte) { le.PutUint32(b[0x14:], 0xFFFFFFFF) }},
		{"slide-table-offset-huge", func(b []byte) { le.PutUint32(b[0x138:], 0xFFFFFF00) }},
		{"slide-table-count-huge", func(b []byte) { le.PutUint32(b[0x13c:], 0xFFFFFFFF) }},
		{"mapping-foff-huge", func(b []byte) { le.PutUint64(b[0x238+16:], 0xFFFFFFFFFFFFFFFF) }},
		{"mapping-size-huge", func(b []byte) { le.PutUint64(b[0x238+8:], 0xFFFFFFFFFFFFFFFF) }},
		{"slide-sfoff-huge", func(b []byte) {
			le.PutUint64(b[0x270+24:], 0xFFFFFFFFFFFFFFFF)
			le.PutUint64(b[0x270+32:], 0xFFFFFFFFFFFFFFFF)
		}},
		{"bad-magic", func(b []byte) { copy(b, "not_a_cache!") }},
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			orig, err := os.ReadFile(src)
			if err != nil {
				t.Fatalf("read fixture: %v", err)
			}
			c.mut(orig)
			dir := t.TempDir()
			if err := os.WriteFile(filepath.Join(dir, "dyld_shared_cache_arm64e.27"), orig, 0o644); err != nil {
				t.Fatalf("write corrupt copy: %v", err)
			}
			// A bad magic is skipped like the loader does — but where it
			// is the only file, the prepare must fail: a cache directory
			// with no valid cache in it is not a prepared cache (V13).
			// Everything else must be an error too.
			err = mustNotPanic(t, "prepareCache", func() error {
				return prepareCache(dir, Options{}, isaRewriteOptions{}, nil)
			})
			if c.name == "bad-magic" {
				if err == nil || !strings.Contains(err.Error(), "no valid shared cache") {
					t.Errorf("prepareCache on bad-magic file: got error %v; want \"no valid shared cache\"", err)
				}
				return
			}
			if err == nil {
				t.Errorf("prepareCache on %s file: got nil error; want an error", c.name)
			}
		})
	}
}

// slideFixture builds a minimal synthetic cache with one slide mapping:
// one page of 0x10 bytes at file offset 0x400, slide info v5 at 0x300
// (pageSize 0x10, one page, first fixup at offset 0), and the slide
// table at 0x200. The one chained fixup is raw 0x100 (offset 0x100,
// next 0) and becomes valueAdd + 0x100 = 0x1100.
func slideFixture(t *testing.T) []byte {
	t.Helper()
	b := make([]byte, 0x410)
	copy(b, "dyld_v1 ")
	le.PutUint32(b[0x138:], 0x200)
	le.PutUint32(b[0x13c:], 1)
	le.PutUint64(b[0x200:], 0x1000)
	le.PutUint64(b[0x208:], 0x10)
	le.PutUint64(b[0x210:], 0x400)
	le.PutUint64(b[0x218:], 0x300)
	le.PutUint64(b[0x220:], 0x20)
	le.PutUint32(b[0x234:], 4)
	le.PutUint32(b[0x300:], 5)
	le.PutUint32(b[0x304:], 0x10)
	le.PutUint32(b[0x308:], 1)
	le.PutUint64(b[0x310:], 0x1000)
	le.PutUint16(b[0x318:], 0)
	le.PutUint64(b[0x400:], 0x100)
	return b
}

func applySlideOne(b []byte) (int, error) {
	mappings, err := slideMappings(b)
	if err != nil {
		return 0, err
	}
	if len(mappings) == 0 {
		return 0, nil
	}
	return applySlideV5(b, mappings[0])
}

func TestApplySlideV5Bounds(t *testing.T) {
	t.Run("valid", func(t *testing.T) {
		b := slideFixture(t)
		var fixed int
		err := mustNotPanic(t, "applySlideV5", func() error {
			var err error
			fixed, err = applySlideOne(b)
			return err
		})
		if err != nil {
			t.Fatalf("applySlideV5 on valid slide info: %v", err)
		}
		if fixed != 1 {
			t.Errorf("fixed = %d; want 1", fixed)
		}
		if got := le.Uint64(b[0x400:]); got != 0x1100 {
			t.Errorf("fixup word = %#x; want %#x", got, 0x1100)
		}
	})
	t.Run("count-zero", func(t *testing.T) {
		b := slideFixture(t)
		le.PutUint32(b[0x308:], 0)
		var fixed int
		err := mustNotPanic(t, "applySlideV5", func() error {
			var err error
			fixed, err = applySlideOne(b)
			return err
		})
		if err != nil {
			t.Fatalf("applySlideV5 with count 0: %v", err)
		}
		if fixed != 0 {
			t.Errorf("fixed = %d; want 0", fixed)
		}
	})
	cases := []struct {
		name string
		mut  func(b []byte)
	}{
		{"slide-header-short", func(b []byte) { le.PutUint64(b[0x220:], 16) }}, // sfsize 16 < 24
		{"page-table-cut", func(b []byte) { le.PutUint64(b[0x220:], 24) }},     // needs 26
		{"count-huge", func(b []byte) { le.PutUint32(b[0x308:], 0xFFFFFFFF) }},
		{"page-size-zero", func(b []byte) { le.PutUint32(b[0x304:], 0) }},
		{"version-4", func(b []byte) { le.PutUint32(b[0x300:], 4) }},
		{"sfoff-past-eof", func(b []byte) { le.PutUint64(b[0x218:], 0x10000) }},
		{"chain-past-eof", func(b []byte) {
			// One 8-byte mapping at the very end of the file; the
			// first fixup chains to a second one past the end.
			le.PutUint64(b[0x208:], 8)
			le.PutUint64(b[0x210:], 0x408)
			le.PutUint64(b[0x400:], 0x100|(1<<52))
			// Shrink the buffer so the second fixup is past EOF.
			// (Done by truncating in the test body below.)
		}},
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			b := slideFixture(t)
			c.mut(b)
			if c.name == "chain-past-eof" {
				b = b[:0x408]
			}
			err := mustNotPanic(t, "applySlideV5", func() error {
				_, err := applySlideOne(b)
				return err
			})
			if err == nil {
				t.Errorf("applySlideV5 on %s slide info: got nil error; want an error", c.name)
			}
		})
	}
}

func TestFileBytesBounds(t *testing.T) {
	b := make([]byte, 0x1000)
	f := fileBytes{b}
	// need: exact fit passes, one byte past fails.
	if err := f.need(0x1000, 0); err != nil {
		t.Errorf("need(len, 0) = %v; want nil", err)
	}
	if err := f.need(0x1000, 1); err == nil {
		t.Errorf("need(len, 1) = nil; want an error")
	}
	if err := f.need(0x1000-8, 8); err != nil {
		t.Errorf("need(len-8, 8) = %v; want nil", err)
	}
	// u32/u64 at the last whole word pass, one byte further fails.
	if _, err := f.u32(0x1000 - 4); err != nil {
		t.Errorf("u32(len-4) = %v; want nil", err)
	}
	if _, err := f.u32(0x1000 - 3); err == nil {
		t.Errorf("u32(len-3) = nil; want an error")
	}
	if _, err := f.u64(0x1000 - 8); err != nil {
		t.Errorf("u64(len-8) = %v; want nil", err)
	}
	if _, err := f.u64(0x1000 - 7); err == nil {
		t.Errorf("u64(len-7) = nil; want an error")
	}
	// table: the check itself must not overflow — a huge count is an
	// error, not a wrapped-around pass.
	if err := f.table(0x200, 0xFFFFFFFF, 56); err == nil {
		t.Errorf("table(count 0xFFFFFFFF) = nil; want an error")
	}
	if err := f.table(0x200, 0xFFFFFFFF, 32); err == nil {
		t.Errorf("table(count 0xFFFFFFFF, stride 32) = nil; want an error")
	}
	if err := f.table(0x20000, 1, 56); err == nil {
		t.Errorf("table(off past EOF) = nil; want an error")
	}
	// Exact fit: off + count*stride == len passes.
	if err := f.table(0x200, (0x1000-0x200)/56, 56); err != nil {
		t.Errorf("table(exact fit) = %v; want nil", err)
	}
	if err := f.table(0x200, (0x1000-0x200)/56+1, 56); err == nil {
		t.Errorf("table(one entry past exact fit) = nil; want an error")
	}
}

func TestPrepareRealCacheByteIdentical(t *testing.T) {
	src := realSubcache(t)
	orig, err := os.ReadFile(src)
	if err != nil {
		t.Fatalf("read fixture: %v", err)
	}
	// prepareCache on one copy, the sequential pipeline on another:
	// the bounds checks must not change a single byte of a valid file.
	dirA := t.TempDir()
	pathA := filepath.Join(dirA, "dyld_shared_cache_arm64e.27")
	if err := os.WriteFile(pathA, orig, 0o644); err != nil {
		t.Fatalf("write copy A: %v", err)
	}
	if err := mustNotPanic(t, "prepareCache", func() error {
		return prepareCache(dirA, Options{}, isaRewriteOptions{}, nil)
	}); err != nil {
		t.Fatalf("prepareCache on intact real subcache: %v", err)
	}
	// Sequential reference on a second copy: slide, then one
	// tpidrro pass per executable mapping, then one rewriteISA pass
	// over all mappings, then the code patches. The bounds checks
	// must not change a single byte of a valid file.
	seq := append([]byte(nil), orig...)
	if err := mustNotPanic(t, "sequential reference", func() error {
		slide, err := slideMappings(seq)
		if err != nil {
			return err
		}
		for _, m := range slide {
			if m.sfsize == 0 {
				continue
			}
			if _, err := applySlideV5(seq, m); err != nil {
				return err
			}
		}
		mappings, err := plainMappings(seq)
		if err != nil {
			return err
		}
		for _, m := range mappings {
			if m.initp&4 == 0 {
				continue
			}
			rewriteTpidrro(seq, m)
		}
		if _, err := rewriteISA(seq, isaRewriteOptions{}); err != nil {
			return err
		}
		_, err = applyCodePatches(seq)
		return err
	}); err != nil {
		t.Fatalf("sequential reference: %v", err)
	}
	prepared, err := os.ReadFile(pathA)
	if err != nil {
		t.Fatalf("read prepared copy: %v", err)
	}
	if !bytes.Equal(prepared, seq) {
		t.Errorf("prepareCache on real subcache differs from the sequential reference")
		for i := range prepared {
			if prepared[i] != seq[i] {
				t.Errorf("first differing byte at %#x: prepared %#02x, sequential %#02x", i, prepared[i], seq[i])
				break
			}
		}
	}
}
