// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for kernel/cow_map.h: sorted insert, shift-down erase, binary
// search for covering/overlapping ranges, and the sorted-order invariant
// under churn (including eviction when full).
// Runs on the build machine with the system compiler; the aarch64 build in
// test-cowmap-local.sh proves it compiles for the target.
#include <cstdint>
#include <cstdio>
#include <vector>

#include "../../kernel/cow_map.h"

namespace {
using namespace idroid::cow_map;
int failures = 0;
void check(bool ok, const char* what) {
  if (!ok) {
    ++failures;
    printf("FAIL: %s\n", what);
  }
}
Range r(uint64_t lo, uint64_t hi, bool cow = true) {
  return Range{lo, hi, 1, 0, 7, cow, false, true};
}
bool sorted(const Range* a, int used) {
  for (int i = 1; i < used; ++i)
    if (a[i - 1].lo >= a[i].lo || a[i - 1].hi > a[i].lo) return false;
  return true;
}
}  // namespace

int main() {
  Range a[kMax];
  int used = 0;

  // Insert out of order; the array stays sorted and non-overlapping.
  check(insert(a, &used, r(300, 400)), "insert 300-400");
  check(insert(a, &used, r(100, 200)), "insert 100-200");
  check(insert(a, &used, r(500, 600)), "insert 500-600");
  check(insert(a, &used, r(200, 300)), "insert 200-300");
  check(used == 4 && sorted(a, used), "array sorted after out-of-order inserts");
  check(a[0].lo == 100 && a[1].lo == 200 && a[2].lo == 300 && a[3].lo == 500, "insert order");

  // find_covering: inside, on the edges, in the gaps, outside.
  check(find_covering(a, used, 100) == 0, "covering at lo");
  check(find_covering(a, used, 199) == 0, "covering at hi-1");
  check(find_covering(a, used, 200) == 1, "covering at the next lo");
  check(find_covering(a, used, 250) == 1, "covering in the middle");
  check(find_covering(a, used, 400) == -1, "gap between ranges is not covered");
  check(find_covering(a, used, 450) == -1, "gap is not covered");
  check(find_covering(a, used, 599) == 3, "covering at the last hi-1");
  check(find_covering(a, used, 600) == -1, "at the last hi is not covered");
  check(find_covering(a, used, 50) == -1, "before the first is not covered");
  check(find_covering(a, used, 1000) == -1, "after the last is not covered");

  // find_first_overlap: touching edges do not overlap.
  check(find_first_overlap(a, used, 200, 300) == 1, "first overlap exact");
  check(find_first_overlap(a, used, 150, 250) == 0, "first overlap straddling");
  check(find_first_overlap(a, used, 400, 500) == -1, "gap range has no overlap");
  check(find_first_overlap(a, used, 400, 501) == 3, "overlap starts at the next range");
  check(find_first_overlap(a, used, 600, 700) == -1, "past the end has no overlap");
  check(find_first_overlap(a, used, 0, 100) == -1, "ending at the first lo has no overlap");
  check(find_first_overlap(a, used, 0, 101) == 0, "overlap into the first range");

  // Erase keeps the order; erasing the middle and the ends.
  erase(a, &used, 1);
  check(used == 3 && sorted(a, used) && a[0].lo == 100 && a[1].lo == 300, "erase middle keeps order");
  erase(a, &used, 0);
  erase(a, &used, used - 1);
  check(used == 1 && a[0].lo == 300, "erase ends keeps order");

  // Full array: evicts a non-cow_ro entry, fails when all are cow_ro.
  used = 0;
  for (int i = 0; i < kMax; ++i) check(insert(a, &used, r(i * 0x1000, i * 0x1000 + 0x1000)), "fill");
  check(used == kMax && sorted(a, used), "full array is sorted");
  check(!insert(a, &used, r(0x1000000, 0x1001000)), "insert fails when full of cow_ro");
  // Make one entry evictable and retry: it goes, the new one lands sorted.
  a[100].cow_ro = false;
  check(insert(a, &used, r(0x1000000, 0x1001000)), "insert evicts a non-cow_ro entry");
  check(used == kMax && sorted(a, used), "still sorted and full after eviction");
  check(find_covering(a, used, 0x1000050) >= 0, "evicted slot holds the new range");

  // Churn: random inserts/erases keep the array sorted and non-overlapping.
  used = 0;
  uint32_t s = 0xabcdef;
  auto rnd = [&] {
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s;
  };
  for (int i = 0; i < 5000; ++i) {
    uint64_t lo = (rnd() % 512) * 0x1000;
    if ((rnd() & 1) && used < kMax) {
      // Insert a one-page range, removing overlaps first (like the callers do).
      int j = find_first_overlap(a, used, lo, lo + 0x1000);
      while (j >= 0 && j < used && a[j].lo < lo + 0x1000) erase(a, &used, j);
      insert(a, &used, r(lo, lo + 0x1000));
    } else if (used) {
      erase(a, &used, rnd() % used);
    }
    if (!sorted(a, used)) {
      check(false, "sorted after churn");
      break;
    }
  }
  check(sorted(a, used), "sorted after churn");

  if (failures) {
    printf("cowmaptest: %d FAILURES\n", failures);
    return 1;
  }
  printf("cowmaptest: all checks passed\n");
  return 0;
}
