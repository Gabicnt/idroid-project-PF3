// SPDX-License-Identifier: GPL-3.0-or-later

// Images of the dyld shared cache whose code must stay byte-identical to the
// file. Their __TEXT is self-checked at run time: libcorecrypto's FIPS
// self-test hashes its own __TEXT at start-up (FIPS_POST) and fails on any
// change to it. The static rewrite already skips them
// (tools/fwprep/cache.go codeKeep — keep the two lists in sync); this is the
// run-time half: patch-on-first-trap (kernel/signals.cpp) must never rewrite
// a site inside one of them. Emulation stays (it changes no guest memory),
// so the site just keeps trapping instead of running patched.
//
// This file is deliberately free of ikernel dependencies (only <cstdint> and
// <cstring>) so the host test suite can compile it on x86_64, like
// kernel/isa_patch.h: tests/host/codekeep_test.cpp builds a synthetic cache
// in a buffer and checks the ranges against it.
//
// Layout used (dyld-1378, the same offsets kernel/loader.cpp reads):
//   cache header: imagesOffset u32 @0x1C0, imagesCount u32 @0x1C4,
//     sharedRegionSize u64 @0xE8.
//   images array: 32-byte entries {address u64, mod_time u64, inode u64,
//     path_offset u32, pad u32}, sorted by address; path_offset is relative
//     to the cache base (the path string lives in the imagesText mapping).

#ifndef IDROID_CODEKEEP_H
#define IDROID_CODEKEEP_H

#include <cstdint>
#include <cstring>

namespace idroid {

// Images whose code is self-checked. Mirrors tools/fwprep/cache.go
// codeKeep: if fwprep gains an entry, this list gains it too.
inline const char* const kCodeKeepPaths[] = {
    "/usr/lib/system/libcorecrypto.dylib",
};

// The [lo, hi) address ranges of the codeKeep images in the cache at
// `cache_base` (mapped at guest address `guest_base`; hi is the next
// image's address, for the last image the end of the shared region).
// At most `max_ranges` ranges are written. `file_size` is the size of the
// first cache file on the host: the header and the whole image list must
// fit in it, and a path must fit in the shared region — a corrupt header
// used to have this function memcpy past the mapping (V4). Returns the
// number of codeKeep images found, or 0 when the base is null, the header
// is not a dyld cache, the image list is not sane, or the list does not fit
// the file — the caller must not treat 0 as "nothing to keep" (see below).
inline int codekeep_ranges(const void* cache_base, uint64_t guest_base, uint64_t (*ranges)[2],
                           int max_ranges, uint64_t file_size) {
  if (cache_base == nullptr || ranges == nullptr || max_ranges <= 0) return 0;
  const auto* base = static_cast<const uint8_t*>(cache_base);
  if (file_size < 0x200) return 0;  // the header itself must be in the file
  if (std::memcmp(base, "dyld_v1", 7) != 0) return 0;
  uint32_t images_off = 0, images_cnt = 0;
  uint64_t region_size = 0;
  std::memcpy(&images_off, base + 0x1C0, 4);
  std::memcpy(&images_cnt, base + 0x1C4, 4);
  std::memcpy(&region_size, base + 0xE8, 8);
  // The loader refuses a list over 20000 entries; a header claiming more
  // (or an offset past the first megabyte) is not a cache we understand.
  if (images_cnt == 0 || images_cnt > 20000 || images_off == 0 ||
      images_off > (1u << 20) || region_size == 0)
    return 0;
  // The image list lives in the first cache file: every entry must be
  // inside it, or a corrupt header would read past the mapping. The
  // 64-bit sum cannot wrap on 32-bit fields.
  if (static_cast<uint64_t>(images_off) + static_cast<uint64_t>(images_cnt) * 32 > file_size)
    return 0;
  // The entries live in the mapped cache; read them through memcpy so a
  // short mapping cannot fault the caller (the caller mapped the header).
  int found = 0;
  uint64_t prev_addr = 0;
  for (uint32_t i = 0; i < images_cnt; ++i) {
    const uint8_t* e = base + images_off + static_cast<size_t>(i) * 32;
    uint64_t addr = 0;
    uint32_t path_off = 0;
    std::memcpy(&addr, e, 8);
    std::memcpy(&path_off, e + 24, 4);
    if (addr < prev_addr) return 0;  // not sorted: not a list we understand
    prev_addr = addr;
    if (path_off >= region_size) continue;
    // The path: at most 255 bytes, NUL-terminated inside them, and never
    // read past the end of the shared region (the path string lives in the
    // imagesText mapping, inside the region). A path with no NUL in range
    // is not a usable path — skip it instead of trusting a truncation.
    char path[256];
    uint64_t avail = region_size - path_off;
    size_t n = avail < sizeof path - 1 ? static_cast<size_t>(avail) : sizeof path - 1;
    std::memcpy(path, base + path_off, n);
    path[n] = '\0';
    if (std::memchr(path, '\0', n) == nullptr) continue;
    bool keep = false;
    for (const char* want : kCodeKeepPaths)
      if (std::strcmp(path, want) == 0) keep = true;
    if (!keep) continue;
    if (found >= max_ranges) break;
    uint64_t hi = 0;
    if (i + 1 < images_cnt) {
      std::memcpy(&hi, base + images_off + static_cast<size_t>(i + 1) * 32, 8);
      if (hi <= addr) continue;
    } else {
      hi = guest_base + region_size;
      if (hi <= addr) continue;
    }
    ranges[found][0] = addr;
    ranges[found][1] = hi;
    ++found;
  }
  return found;
}

// Whether `pc` is inside a codeKeep image of the cache at `cache_base`
// (mapped at guest address `guest_base`). A convenience wrapper over
// codekeep_ranges for callers that check one PC (the ranges are recomputed
// per call; the loader caches them instead). `file_size` bounds the header
// reads, as in codekeep_ranges.
inline bool codekeep_contains(const void* cache_base, uint64_t guest_base, uint64_t pc,
                              uint64_t file_size) {
  uint64_t ranges[4][2];
  int n = codekeep_ranges(cache_base, guest_base, ranges, 4, file_size);
  for (int i = 0; i < n; ++i)
    if (pc >= ranges[i][0] && pc < ranges[i][1]) return true;
  return false;
}

}  // namespace idroid

#endif  // IDROID_CODEKEEP_H
