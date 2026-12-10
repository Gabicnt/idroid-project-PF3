// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for kernel/dircount.h (directory entry-count cache, #13):
// store/lookup hit and miss, mtime staleness, adjust (+1/-1, clamp at 0),
// invalidate, and round-robin eviction past the capacity. Pure header,
// runs on the build machine with the system compiler (x86_64); the aarch64
// path is proven by the ikernel build (scripts/build.sh) and the NDK build
// below.
#include <cstdint>
#include <cstdio>

#include "../../kernel/dircount.h"

using idroid::dircount::Cache;

static int failures = 0;
#define CHECK(cond, ...) do { \
  if (!(cond)) { ++failures; std::printf("FAIL %s:%d: ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } \
} while (0)

int main() {
  Cache c;
  // Absent: lookup misses.
  CHECK(c.lookup(1, 100, 10, 0) == -1, "lookup of an absent entry should be -1");
  CHECK(!c.adjust(1, 100, 1, 10, 0), "adjust of an absent entry should be false");

  // Store then lookup hits with the same mtime.
  c.store(1, 100, 42, 10, 500);
  CHECK(c.lookup(1, 100, 10, 500) == 42, "lookup should return the stored count 42");
  // A different device or inode misses.
  CHECK(c.lookup(2, 100, 10, 500) == -1, "lookup with a different device should miss");
  CHECK(c.lookup(1, 101, 10, 500) == -1, "lookup with a different inode should miss");
  // A different mtime is stale: miss (the directory changed).
  CHECK(c.lookup(1, 100, 10, 501) == -1, "lookup with a different mtime_nsec should miss");
  CHECK(c.lookup(1, 100, 11, 500) == -1, "lookup with a different mtime_sec should miss");

  // Adjust: +1 and -1, mtime updated; a stale mtime after adjust misses.
  CHECK(c.adjust(1, 100, 1, 11, 0), "adjust should succeed on a present entry");
  CHECK(c.lookup(1, 100, 11, 0) == 43, "count should be 43 after +1");
  CHECK(c.lookup(1, 100, 10, 500) == -1, "old mtime should miss after adjust");
  CHECK(c.adjust(1, 100, -3, 12, 0), "adjust -3 should succeed");
  CHECK(c.lookup(1, 100, 12, 0) == 40, "count should be 40 after -3");

  // Adjust clamps at 0 (a mutation the cache did not see must not drive the
  // count negative); the mtime check on the next read rescans anyway.
  CHECK(c.adjust(1, 100, -100, 13, 0), "adjust -100 should succeed");
  CHECK(c.lookup(1, 100, 13, 0) == 0, "count should clamp at 0, got %lld",
        (long long)c.lookup(1, 100, 13, 0));

  // Invalidate: lookup misses afterwards.
  c.invalidate(1, 100);
  CHECK(c.lookup(1, 100, 13, 0) == -1, "lookup should miss after invalidate");
  CHECK(!c.adjust(1, 100, 1, 14, 0), "adjust should fail after invalidate");

  // Store replaces an existing entry (same dev/ino, new count and mtime).
  c.store(1, 100, 7, 20, 0);
  c.store(1, 100, 9, 21, 0);
  CHECK(c.lookup(1, 100, 21, 0) == 9, "re-store should replace the count");
  CHECK(c.lookup(1, 100, 20, 0) == -1, "old mtime should miss after re-store");

  // Eviction: filling past the capacity evicts the oldest entries
  // (round-robin); the newest ones stay.
  {
    Cache e;
    for (int i = 0; i < Cache::kMax + 10; ++i)
      e.store(1, static_cast<uint64_t>(1000 + i), static_cast<uint64_t>(i), 30, 0);
    // The first 10 stored were evicted by the 10 after the table filled.
    for (int i = 0; i < 10; ++i)
      CHECK(e.lookup(1, static_cast<uint64_t>(1000 + i), 30, 0) == -1,
            "entry %d should have been evicted", i);
    for (int i = 10; i < Cache::kMax + 10; ++i)
      CHECK(e.lookup(1, static_cast<uint64_t>(1000 + i), 30, 0) == i,
            "entry %d should still be cached", i);
  }

  if (failures) {
    std::printf("dircounttest: %d FAILURES\n", failures);
    return 1;
  }
  std::printf("dircounttest: all ok\n");
  return 0;
}
