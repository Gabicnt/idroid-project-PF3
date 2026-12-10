// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestCacheFormatMarkerRoundTrip(t *testing.T) {
	dir := t.TempDir()
	if got := readCacheFormatVersion(dir); got != 0 {
		t.Fatalf("absent marker: %d, want 0", got)
	}
	if err := writeCacheFormatMarker(dir, "lrcpc=true ldar=false nopauth=false"); err != nil {
		t.Fatal(err)
	}
	if got := readCacheFormatVersion(dir); got != cacheFormatVersion {
		t.Errorf("marker: %d, want %d", got, cacheFormatVersion)
	}
	b, err := os.ReadFile(filepath.Join(dir, cacheFormatMarkerName))
	if err != nil {
		t.Fatal(err)
	}
	lines := strings.Split(strings.TrimSpace(string(b)), "\n")
	if len(lines) != 2 || lines[0] != "idroid-cache-format 1" {
		t.Errorf("marker text:\n%s", b)
	}
	if lines[1] != "lrcpc=true ldar=false nopauth=false" {
		t.Errorf("marker detail: %q", lines[1])
	}
}

func TestCacheFormatVersionMalformed(t *testing.T) {
	for _, c := range []struct {
		text string
		want int
	}{
		{"", 0},
		{"idroid-cache-format\n", 0},         // no version
		{"idroid-cache-format 2\n", 2},       // a newer fwprep's marker reads as-is
		{"idroid-cache-format 1 extra\n", 0}, // trailing junk
		{"idroid-cache-format x\n", 0},       // not a number
		{"idroid-cache-format -1\n", 0},      // negative
		{"idroid-cache-format1\n", 0},        // missing space
		{"something else\n", 0},
	} {
		dir := t.TempDir()
		if err := os.WriteFile(filepath.Join(dir, cacheFormatMarkerName), []byte(c.text), 0o644); err != nil {
			t.Fatal(err)
		}
		if got := readCacheFormatVersion(dir); got != c.want {
			t.Errorf("%q: %d, want %d", c.text, got, c.want)
		}
	}
}
