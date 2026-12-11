// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the codeKeep ranges (kernel/codekeep.h): builds a synthetic
// dyld cache in a buffer (header + image list + paths) and checks that the
// libcorecrypto range comes out right, that neighbouring images and PCs
// outside the cache are not in it, that a path that only shares the prefix
// is not codeKeep, that a codeKeep image as the last entry falls back to the
// end of the shared region, and that a corrupt header yields no ranges.
//
//   scripts/test-codekeep.sh   (builds with the host C++ compiler, runs here)

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "codekeep.h"

namespace {

int g_passed = 0;
int g_failed = 0;

void ok(bool cond, const char* name) {
  if (cond) {
    ++g_passed;
    printf("ok      %s\n", name);
  } else {
    ++g_failed;
    printf("FAILED  %s\n", name);
  }
}

constexpr uint64_t kGuestBase = 0x180000000ull;
constexpr uint64_t kRegionSize = 0x200000000ull;
constexpr uint32_t kImagesOff = 0x400;
constexpr size_t kBufSize = 0x2000;

struct Entry {
  uint64_t addr;
  const char* path;
};

void put32(uint8_t* b, size_t off, uint32_t v) { memcpy(b + off, &v, 4); }
void put64(uint8_t* b, size_t off, uint64_t v) { memcpy(b + off, &v, 8); }

// Builds a synthetic cache with the given image list (sorted by address).
// Paths are written at 0x800 + i*0x40 (the longest path is 42 bytes, so
// 64-byte slots cannot overlap); returns the buffer (caller frees).
uint8_t* build_cache(const Entry* entries, int n) {
  auto* b = new uint8_t[kBufSize]();
  memcpy(b, "dyld_v1 arm64e", 14);
  put64(b, 0xE8, kRegionSize);
  put32(b, 0x1C0, kImagesOff);
  put32(b, 0x1C4, (uint32_t)n);
  for (int i = 0; i < n; ++i) {
    size_t e = kImagesOff + (size_t)i * 32;
    size_t p = 0x800 + (size_t)i * 0x40;
    put64(b, e, entries[i].addr);
    put64(b, e + 8, 0);   // mod_time
    put64(b, e + 16, 0);  // inode
    put32(b, e + 24, (uint32_t)p);
    put32(b, e + 28, 0);
    memcpy(b + p, entries[i].path, strlen(entries[i].path) + 1);
  }
  return b;
}

void check_middle() {
  // libcorecrypto in the middle; one entry shares only the path prefix.
  const Entry entries[] = {
      {0x180000000ull, "/usr/lib/dyld"},
      {0x180404000ull, "/usr/lib/libobjc.A.dylib"},
      {0x1d3800000ull, "/usr/lib/system/libcorecrypto.dylib.evil"},
      {0x1d3894000ull, "/usr/lib/system/libcorecrypto.dylib"},
      {0x1d3949000ull, "/usr/lib/system/libsystem_kernel.dylib"},
      {0x1e0000000ull, "/usr/lib/system/libdispatch.dylib"},
  };
  uint8_t* b = build_cache(entries, 6);
  uint64_t ranges[4][2] = {};
  int n = idroid::codekeep_ranges(b, kGuestBase, ranges, 4);
  ok(n == 1, "one codeKeep range");
  ok(n == 1 && ranges[0][0] == 0x1d3894000ull && ranges[0][1] == 0x1d3949000ull,
     "libcorecrypto range is [image, next image)");
  ok(idroid::codekeep_contains(b, kGuestBase, 0x1d3894c00ull), "pc inside __text is codeKeep");
  ok(idroid::codekeep_contains(b, kGuestBase, 0x1d3948fc0ull), "pc at end of __text is codeKeep");
  ok(!idroid::codekeep_contains(b, kGuestBase, 0x1d3949000ull), "next image is not codeKeep");
  ok(!idroid::codekeep_contains(b, kGuestBase, 0x1d3893fffull), "pc just below is not codeKeep");
  ok(!idroid::codekeep_contains(b, kGuestBase, 0x1d3800000ull), "prefix-only path is not codeKeep");
  ok(!idroid::codekeep_contains(b, kGuestBase, 0x18040e558ull), "libobjc pc is not codeKeep");
  ok(!idroid::codekeep_contains(b, kGuestBase, 0x104005ab0ull), "dyld standalone pc is not codeKeep");
  delete[] b;
}

void check_last() {
  // libcorecrypto as the last image: hi falls back to end of shared region.
  const Entry entries[] = {
      {0x180000000ull, "/usr/lib/dyld"},
      {0x1d3894000ull, "/usr/lib/system/libcorecrypto.dylib"},
  };
  uint8_t* b = build_cache(entries, 2);
  uint64_t ranges[4][2] = {};
  int n = idroid::codekeep_ranges(b, kGuestBase, ranges, 4);
  ok(n == 1 && ranges[0][0] == 0x1d3894000ull &&
         ranges[0][1] == kGuestBase + kRegionSize,
     "last image range ends at end of shared region");
  ok(idroid::codekeep_contains(b, kGuestBase, 0x1d3894c00ull), "last: pc inside is codeKeep");
  ok(!idroid::codekeep_contains(b, kGuestBase, 0x180000000ull), "last: dyld pc is not codeKeep");
  delete[] b;
}

void check_corrupt() {
  uint8_t* b = build_cache(
      (const Entry[]){{0x180000000ull, "/usr/lib/dyld"},
                      {0x1d3894000ull, "/usr/lib/system/libcorecrypto.dylib"}},
      2);
  uint64_t ranges[4][2] = {};
  ok(idroid::codekeep_ranges(nullptr, kGuestBase, ranges, 4) == 0, "null base gives no ranges");
  uint8_t bad[kBufSize] = {};
  ok(idroid::codekeep_ranges(bad, kGuestBase, ranges, 4) == 0, "bad magic gives no ranges");
  put32(b, 0x1C4, 0);
  ok(idroid::codekeep_ranges(b, kGuestBase, ranges, 4) == 0, "zero images gives no ranges");
  put32(b, 0x1C4, 20001);
  ok(idroid::codekeep_ranges(b, kGuestBase, ranges, 4) == 0, "too many images gives no ranges");
  // Unsorted list: swap the two entries' addresses.
  put32(b, 0x1C4, 2);
  put64(b, kImagesOff, 0x1d3894000ull);
  put64(b, kImagesOff + 32, 0x180000000ull);
  ok(idroid::codekeep_ranges(b, kGuestBase, ranges, 4) == 0, "unsorted list gives no ranges");
  delete[] b;
}

}  // namespace

int main() {
  check_middle();
  check_last();
  check_corrupt();
  printf("codekeep_test: %d passed, %d failed\n", g_passed, g_failed);
  return g_failed ? 1 : 0;
}
