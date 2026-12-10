// SPDX-License-Identifier: GPL-3.0-or-later

// Coalescing of concurrent fdatasync calls per file (#14, group commit à la
// PostgreSQL with commit_delay=0): while a flush is in flight for a file,
// new fsync requests for the same file wait and share its result instead of
// paying a second flush. A request that arrives after the flush finished
// starts a new one (it may cover data written after the last flush started).
// Keyed by (st_dev, st_ino), so two fds to the same file coalesce and an fd
// number reused for another file does not. A generation counter per file
// keeps a waiter from returning a later flush's result by mistake: it wakes
// when the generation it joined completes. The map only holds files with a
// flush in flight or waiters; entries are erased when the last waiter leaves
// and no flush is in flight, so it does not grow with the number of files
// ever fsynced. All state changes happen under one mutex; the actual flush
// runs outside it. Per-process (each forked guest task has its own copy).
#pragma once

#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <utility>

namespace idroid::fsync_coalesce {

struct Coalescer {
  struct FileState {
    bool in_flight = false;
    int result = 0;       // errno of the last completed flush (0 = ok)
    int waiters = 0;
    uint64_t gen = 0;     // bumped on every completed flush
    std::condition_variable cv;
  };
  struct Key {
    uint64_t dev, ino;
    bool operator<(const Key& o) const {
      return dev < o.dev || (dev == o.dev && ino < o.ino);
    }
  };

  // Begins an fsync for the file (dev, ino). If a flush is already in flight
  // for this file, waits for it and returns its errno (shared, *shared =
  // true). Otherwise returns 0 with *shared = false: the caller is the
  // leader and must run the flush, then call end(dev, ino, errno).
  int begin(uint64_t dev, uint64_t ino, bool* shared) {
    std::shared_ptr<FileState> st;
    uint64_t my_gen = 0;
    {
      std::lock_guard<std::mutex> lk(mu_);
      auto& entry = files_[Key{dev, ino}];
      if (!entry) entry = std::make_shared<FileState>();
      st = entry;
      if (st->in_flight) {
        st->waiters++;
        my_gen = st->gen;
        *shared = true;
      } else {
        st->in_flight = true;
        flushes_run_.fetch_add(1, std::memory_order_relaxed);
        *shared = false;
        return 0;
      }
    }
    std::unique_lock<std::mutex> lk(mu_);
    st->cv.wait(lk, [&] { return st->gen != my_gen; });
    int r = st->result;
    if (--st->waiters == 0 && !st->in_flight) files_.erase(Key{dev, ino});
    return r;
  }

  // Called by the leader after running the flush, with the flush's errno
  // (0 on success). Wakes all waiters.
  void end(uint64_t dev, uint64_t ino, int result_errno) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = files_.find(Key{dev, ino});
    if (it == files_.end()) return;
    std::shared_ptr<FileState> st = it->second;
    st->in_flight = false;
    st->result = result_errno;
    st->gen++;
    st->cv.notify_all();
    if (st->waiters == 0) files_.erase(it);
  }

  // Flushes run by leaders (for tests and the log summary).
  uint64_t flushes_run() const { return flushes_run_.load(std::memory_order_relaxed); }
  // Files with a flush in flight or waiters right now.
  size_t files_tracked() const {
    std::lock_guard<std::mutex> lk(mu_);
    return files_.size();
  }

 private:
  mutable std::mutex mu_;
  std::map<Key, std::shared_ptr<FileState>> files_;
  std::atomic<uint64_t> flushes_run_{0};
};

// One coalescer per guest process (defined in bsd_fs.cpp; each forked guest
// task has its own copy, so no cross-process sharing to worry about).
extern Coalescer g_fsync_coalescer;

// Flushes fd to stable storage and returns 0 or a Linux errno (never
// throws). Regular files go through the coalescer: one fdatasync covers
// concurrent fsyncs of the same file, and the error of the shared flush is
// the error they all get. Directories get a host fsync, not fdatasync —
// fdatasync on a directory does not guarantee the directory entry, and it
// is the entry that makes a rename durable. Anything else (pipes, sockets,
// devices) gets a bare fdatasync, whose honest error (EINVAL on Linux, like
// Darwin) is returned as-is instead of a fake success.
//
// Note on fd reuse: the fd is resolved by fstat up front, so a close+reopen
// of the same number in another thread between the fstat and the flush would
// flush the wrong file. That TOCTOU is pre-existing in this codebase (every
// fd-taking syscall has it — there are no file structs to hold a reference
// to); the coalescer at least keys on (dev, ino), so a reused number for a
// different file never shares another file's flush.
inline int fsync_fd(int fd, Coalescer& c) {
  struct stat st;
  if (::fstat(fd, &st) != 0) return errno;
  if (S_ISDIR(st.st_mode)) return ::fsync(fd) == 0 ? 0 : errno;
  if (!S_ISREG(st.st_mode)) return ::fdatasync(fd) == 0 ? 0 : errno;
  bool shared = false;
  int r = c.begin(static_cast<uint64_t>(st.st_dev), static_cast<uint64_t>(st.st_ino), &shared);
  if (shared) return r;
  int e = ::fdatasync(fd) == 0 ? 0 : errno;
  c.end(static_cast<uint64_t>(st.st_dev), static_cast<uint64_t>(st.st_ino), e);
  return e;
}

// Call counters for the fsync family (same pattern as the SIGSYS trap
// counters in trap.cpp: relaxed atomics, no locking, one-line summary in
// the log without a line per call). Defined in bsd_fs.cpp.
void count_fsync(bool ok);
void count_sync();
void log_fsync_counts();

}  // namespace idroid::fsync_coalesce
