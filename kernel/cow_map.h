// SPDX-License-Identifier: GPL-3.0-or-later

// The per-process CoW snapshot map: a sorted, non-overlapping set of ranges.
//
// The guest's write-protected CoW snapshot ranges live in a small array (at
// most 512 entries). Every lookup used to scan it linearly; now the array is
// kept sorted by `lo` and looked up by binary search (O(log 512) per fault
// instead of O(512)). The array is only ever touched under memobj's LocalGuard
// (one lock), so these are plain functions over a caller-provided array, not
// atomics. Pure logic, no dependency on the rest of the ikernel, so a host
// test (tests/host/cowmaptest.cpp) can exercise it.
//
// Invariants (the callers uphold them; insert() does not check for overlaps):
// - ranges[0..*used) is sorted by lo, and no two ranges overlap.
// - insert() keeps the order; erase() shifts down to keep it.
// - When the array is full, insert() evicts the first non-cow_ro entry (only
//   a fast-path reuse hint is lost); it fails only when every entry is cow_ro.
#pragma once

#include <cstdint>

namespace idroid::cow_map {

// One write-protected CoW snapshot range (mirrors memobj::LocalMap).
struct Range {
  uint64_t lo, hi;
  int entry_id;       // > 0: mem-<entry_id>; 0: transient write-guard during snapshot copy
  uint64_t file_off;  // offset into mem-<entry_id>
  int orig_prot;      // logical guest protection
  bool cow_ro;        // true => host mapping is write-protected (orig_prot & ~PROT_WRITE)
  bool shared;        // true => MAP_SHARED on mutable mem-<entry_id>
  bool immutable;     // true => entry_id is an immutable CoW snapshot
};

inline constexpr int kMax = 512;

inline bool same(const Range& a, const Range& b) {
  return a.lo == b.lo && a.hi == b.hi && a.entry_id == b.entry_id && a.file_off == b.file_off &&
         a.orig_prot == b.orig_prot && a.cow_ro == b.cow_ro && a.shared == b.shared &&
         a.immutable == b.immutable;
}

// Index of the first range with lo >= `lo`, or *used when there is none.
inline int lower_bound(const Range* ranges, int used, uint64_t lo) {
  int l = 0, r = used;
  while (l < r) {
    int m = (l + r) >> 1;
    if (ranges[m].lo < lo) l = m + 1;
    else r = m;
  }
  return l;
}

inline void erase(Range* ranges, int* used, int i) {
  if (i < 0 || i >= *used) return;
  for (int j = i + 1; j < *used; ++j) ranges[j - 1] = ranges[j];
  --*used;
  ranges[*used] = {};
}

// Inserts `m` keeping the array sorted by lo. Returns false only when the
// array is full and every entry is cow_ro (nothing safe to evict).
inline bool insert(Range* ranges, int* used, const Range& m) {
  if (*used >= kMax) {
    int victim = -1;
    for (int i = 0; i < *used; ++i)
      if (!ranges[i].cow_ro) {
        victim = i;
        break;
      }
    if (victim < 0) return false;
    erase(ranges, used, victim);
  }
  int at = lower_bound(ranges, *used, m.lo);
  for (int j = *used; j > at; --j) ranges[j] = ranges[j - 1];
  ranges[at] = m;
  ++*used;
  return true;
}

// Index of the range covering `addr`, or -1. At most one range covers an
// address (they do not overlap), so the rightmost range with lo <= addr is
// the only candidate.
inline int find_covering(const Range* ranges, int used, uint64_t addr) {
  if (!used) return -1;
  int i = lower_bound(ranges, used, addr + 1) - 1;
  if (i < 0) return -1;
  return addr < ranges[i].hi ? i : -1;
}

// Index of the first range that can overlap [lo, hi) (the first with hi > lo),
// or -1. The caller scans forward while ranges[i].lo < hi.
inline int find_first_overlap(const Range* ranges, int used, uint64_t lo, uint64_t hi) {
  if (!used || hi <= lo) return -1;
  // First range with hi > lo: binary search on hi via the sorted lo order.
  // The candidate is the range covering lo, or the next one after it.
  int i = find_covering(ranges, used, lo);
  if (i >= 0) return i;
  i = lower_bound(ranges, used, lo);
  if (i < used && ranges[i].lo < hi) return i;
  return -1;
}

}  // namespace idroid::cow_map
