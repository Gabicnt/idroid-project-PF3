// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestSwapCacheDir(t *testing.T) {
	root := t.TempDir()
	dir := cacheDir(root)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "dyld_shared_cache_arm64e"), []byte("old"), 0o644); err != nil {
		t.Fatal(err)
	}
	staging := root + ".cache-new"
	if err := os.MkdirAll(staging, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(staging, "dyld_shared_cache_arm64e"), []byte("new"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(staging, cacheFormatMarkerName), []byte("idroid-cache-format 1\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := swapCacheDir(root, staging); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Lstat(staging); !os.IsNotExist(err) {
		t.Errorf("staging still there: %v", err)
	}
	if _, err := os.Lstat(dir + ".old"); !os.IsNotExist(err) {
		t.Errorf("old cache still there: %v", err)
	}
	b, err := os.ReadFile(filepath.Join(dir, "dyld_shared_cache_arm64e"))
	if err != nil || string(b) != "new" {
		t.Errorf("cache after swap: %q, %v", b, err)
	}
	if got := readCacheFormatVersion(dir); got != 1 {
		t.Errorf("marker after swap: %d, want 1", got)
	}
}

func TestRecoverCacheDir(t *testing.T) {
	root := t.TempDir()
	dir := cacheDir(root)
	if err := recoverCacheDir(root); err != nil {
		t.Fatalf("neither there: %v", err)
	}
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "dyld_shared_cache_arm64e"), []byte("live"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := recoverCacheDir(root); err != nil {
		t.Fatalf("cache in place: %v", err)
	}
	// A run stopped between the swap's renames: the cache directory is gone,
	// the old one is aside. The next run puts it back, and the root boots.
	if err := os.Rename(dir, dir+".old"); err != nil {
		t.Fatal(err)
	}
	if err := recoverCacheDir(root); err != nil {
		t.Fatal(err)
	}
	b, err := os.ReadFile(filepath.Join(dir, "dyld_shared_cache_arm64e"))
	if err != nil || string(b) != "live" {
		t.Errorf("cache after recovery: %q, %v", b, err)
	}
	if _, err := os.Lstat(dir + ".old"); !os.IsNotExist(err) {
		t.Errorf("old cache still there: %v", err)
	}
}

func TestRecacheRefuses(t *testing.T) {
	fw := t.TempDir()
	for _, c := range []struct {
		name, root string
		setup      func(root string) error
		want       string
	}{
		{"no root at all", filepath.Join(t.TempDir(), "root"), nil, "no firmware installed"},
		{"root without launchd", t.TempDir(), func(root string) error {
			return os.MkdirAll(filepath.Join(root, "sbin"), 0o755)
		}, "no firmware installed"},
		{"root without a cache", t.TempDir(), func(root string) error {
			if err := os.MkdirAll(filepath.Join(root, "sbin"), 0o755); err != nil {
				return err
			}
			return os.WriteFile(filepath.Join(root, "sbin/launchd"), nil, 0o755)
		}, "no shared cache"},
	} {
		if c.setup != nil {
			if err := c.setup(c.root); err != nil {
				t.Fatal(err)
			}
		}
		err := recache([]string{"-firmware", fw, "-root", c.root})
		if err == nil || !strings.Contains(err.Error(), c.want) {
			t.Errorf("%s: err %v, want containing %q", c.name, err, c.want)
		}
	}
}
