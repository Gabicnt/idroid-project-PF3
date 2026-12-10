// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for kernel/fsync_coalesce.h (#14): the per-file group commit and
// the fsync_fd helper. Runs on the build machine with the system compiler
// (x86_64) — fdatasync/fsync behave the same here as on the device kernel
// for the cases covered; the aarch64 build proves the code compiles for the
// target.
//   scripts/test-fsync-local.sh
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../../kernel/fsync_coalesce.h"

using namespace idroid::fsync_coalesce;

namespace {
int failures = 0;
void check(bool ok, const char* what) {
  if (!ok) {
    ++failures;
    printf("FAIL: %s\n", what);
  }
}
}  // namespace

int main() {
  // 1. A waiter that joins a flush in flight shares the leader's result,
  //    and only one flush runs.
  {
    Coalescer c;
    bool shared = false;
    check(c.begin(1, 100, &shared) == 0 && !shared, "first begin is the leader");
    int waiter_result = -1;
    bool waiter_shared = false;
    std::atomic<bool> started{false};
    std::thread w([&] {
      started.store(true, std::memory_order_release);
      waiter_result = c.begin(1, 100, &waiter_shared);
    });
    // Wait for the thread to start, then give it a moment to take the lock
    // and join the flush in flight (microseconds of work; the margin is
    // generous on purpose — a blind sleep would be flaky on a loaded VM).
    for (int i = 0; i < 500 && !started.load(std::memory_order_acquire); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    check(started.load(), "waiter thread started");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    c.end(1, 100, EIO);
    w.join();
    check(waiter_shared, "waiter shares the in-flight flush");
    check(waiter_result == EIO, "waiter gets the leader's errno");
    check(c.flushes_run() == 1, "one flush ran for leader + waiter");
    check(c.files_tracked() == 0, "entry gone after the last waiter leaves");
  }

  // 2. Two different files never coalesce.
  {
    Coalescer c;
    bool s1 = false, s2 = false;
    check(c.begin(1, 100, &s1) == 0 && !s1, "file A leader");
    check(c.begin(1, 101, &s2) == 0 && !s2, "file B leader (no sharing across files)");
    check(c.flushes_run() == 2, "two flushes for two files");
    c.end(1, 100, 0);
    c.end(1, 101, 0);
    check(c.files_tracked() == 0, "entries gone after both flushes end");
  }

  // 3. fsync_fd on a real file: flushes, data intact, sequential fsyncs
  //    run separate flushes (nothing to share with).
  {
    char tmpl[] = "/tmp/fsync-test-XXXXXX";
    int fd = mkstemp(tmpl);
    check(fd >= 0, "mkstemp");
    const char data[5] = {'h', 'e', 'l', 'l', 'o'};
    check(write(fd, data, 5) == 5, "write");
    Coalescer c;
    check(fsync_fd(fd, c) == 0, "fsync_fd on a regular file");
    check(c.flushes_run() == 1, "one flush ran");
    check(fsync_fd(fd, c) == 0, "second fsync_fd");
    check(c.flushes_run() == 2, "sequential fsyncs do not share");
    char buf[6] = {};
    check(pread(fd, buf, 5, 0) == 5 && memcmp(buf, data, 5) == 0,
          "data intact after fsync");
    close(fd);
    unlink(tmpl);
  }

  // 4. fsync_fd on a directory: fsync (not fdatasync), and it does not go
  //    through the coalescer.
  {
    char tmpl[] = "/tmp/fsync-dir-XXXXXX";
    check(mkdtemp(tmpl) != nullptr, "mkdtemp");
    int fd = open(tmpl, O_RDONLY | O_DIRECTORY);
    check(fd >= 0, "open dir");
    Coalescer c;
    check(fsync_fd(fd, c) == 0, "fsync_fd on a directory");
    check(c.flushes_run() == 0, "directory fsync does not use the coalescer");
    close(fd);
    rmdir(tmpl);
  }

  // 5. Honest errors instead of fake success: bad fd is EBADF, a pipe is
  //    EINVAL (like Darwin) — the old code returned success for both.
  {
    Coalescer c;
    check(fsync_fd(-1, c) == EBADF, "bad fd is EBADF");
    int p[2];
    check(pipe(p) == 0, "pipe");
    check(fsync_fd(p[0], c) == EINVAL, "pipe read end is EINVAL, not fake success");
    check(fsync_fd(p[1], c) == EINVAL, "pipe write end is EINVAL, not fake success");
    close(p[0]);
    close(p[1]);
  }

  // 6. Concurrent fsync_fd on the same file: all return 0, no entry leaks,
  //    and the threads share flushes (at most one flush per caller, and in
  //    practice one — the count is timing-dependent, so only the bounds are
  //    asserted; the sharing itself is proven deterministically by test 1).
  {
    char tmpl[] = "/tmp/fsync-conc-XXXXXX";
    int fd = mkstemp(tmpl);
    check(fd >= 0, "mkstemp (concurrent)");
    check(write(fd, "x", 1) == 1, "write (concurrent)");
    Coalescer c;
    constexpr int kThreads = 8;
    std::atomic<int> ready{0};
    std::atomic<int> go{0};
    int results[kThreads];
    std::vector<std::thread> ts;
    for (int i = 0; i < kThreads; ++i) {
      ts.emplace_back([&, i] {
        ready.fetch_add(1, std::memory_order_relaxed);
        while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
        results[i] = fsync_fd(fd, c);
      });
    }
    while (ready.load(std::memory_order_relaxed) < kThreads) std::this_thread::yield();
    go.store(1, std::memory_order_release);
    for (auto& t : ts) t.join();
    bool all_ok = true;
    for (int r : results) all_ok &= (r == 0);
    check(all_ok, "concurrent fsync_fd all return 0");
    check(c.flushes_run() >= 1 && c.flushes_run() <= kThreads,
          "concurrent fsyncs share flushes");
    check(c.files_tracked() == 0, "no entries left after concurrent fsyncs");
    close(fd);
    unlink(tmpl);
  }

  if (failures) {
    printf("%d FAILURES\n", failures);
    return 1;
  }
  printf("fsync_coalesce_test: ok\n");
  return 0;
}
