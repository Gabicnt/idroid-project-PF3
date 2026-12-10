// SPDX-License-Identifier: GPL-3.0-or-later

// Cache of directory entry counts for getattrlist (#13), keyed by
// (st_dev, st_ino), with mtime validation. The count is filled by one full
// readdir scan the first time a directory is seen; later reads are O(1)
// while the directory's mtime is unchanged. Mutations the ikernel
// intercepts adjust the cached count in O(1) (adjust); any mutation it
// misses (a file created by open, the host changing a directory) is caught
// by the mtime check on the next read, which rescans. A lookup returns -1
// when the entry is absent or the mtime differs, so a stale count is never
// returned. Bounded (128 entries, round-robin eviction); the caller holds
// the lock (a std::mutex in bsd_fs.cpp) — the cache itself has no lock.
#pragma once

#include <cstdint>

namespace idroid::dircount {

struct Cache {
  static constexpr int kMax = 128;
  struct Entry {
    uint64_t dev = 0, ino = 0, count = 0;
    int64_t mtime_sec = 0, mtime_nsec = 0;
    bool valid = false;
  };
  Entry entries[kMax];
  int next_evict = 0;

  int find(uint64_t dev, uint64_t ino) const {
    for (int i = 0; i < kMax; ++i) {
      const Entry& e = entries[i];
      if (e.valid && e.dev == dev && e.ino == ino) return i;
    }
    return -1;
  }

  // The cached count, or -1 when absent or the mtime differs.
  int64_t lookup(uint64_t dev, uint64_t ino, int64_t mtime_sec, int64_t mtime_nsec) const {
    int i = find(dev, ino);
    if (i < 0) return -1;
    const Entry& e = entries[i];
    if (e.mtime_sec != mtime_sec || e.mtime_nsec != mtime_nsec) return -1;
    return static_cast<int64_t>(e.count);
  }

  // Stores (or replaces) the count for (dev, ino) with its mtime.
  void store(uint64_t dev, uint64_t ino, uint64_t count, int64_t mtime_sec, int64_t mtime_nsec) {
    int i = find(dev, ino);
    if (i < 0) {
      i = next_evict;
      next_evict = (next_evict + 1) % kMax;
    }
    entries[i] = {dev, ino, count, mtime_sec, mtime_nsec, true};
  }

  // Adjusts the cached count by delta (a mutation) and updates the mtime.
  // False when there is no entry for (dev, ino). A negative result clamps
  // at 0 (a mutation the cache did not see must not drive the count below
  // zero; the mtime check on the next read rescans anyway).
  bool adjust(uint64_t dev, uint64_t ino, int64_t delta, int64_t mtime_sec, int64_t mtime_nsec) {
    int i = find(dev, ino);
    if (i < 0) return false;
    Entry& e = entries[i];
    int64_t c = static_cast<int64_t>(e.count) + delta;
    e.count = c < 0 ? 0 : static_cast<uint64_t>(c);
    e.mtime_sec = mtime_sec;
    e.mtime_nsec = mtime_nsec;
    return true;
  }

  // Removes the entry for (dev, ino) (invalidate).
  void invalidate(uint64_t dev, uint64_t ino) {
    int i = find(dev, ino);
    if (i >= 0) entries[i].valid = false;
  }
};

}  // namespace idroid::dircount
