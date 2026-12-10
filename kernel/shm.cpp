// SPDX-License-Identifier: GPL-3.0-or-later

#include "shm.h"

#include <fcntl.h>
#include <linux/futex.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstddef>
#include <climits>
#include <cstring>
#include <new>
#include <ctime>

#include "log.h"

namespace idroid::shm {
namespace {

// Arena: a header, then memory handed out in size classes (powers of two from 32 bytes to
// 1 MiB, each with a free list) and, above that, whole runs of pages from a bump pointer
// (large blocks are kept on their own free list by exact page count).
constexpr uint64_t kArenaSize = 8ull << 30;  // virtual; pages are allocated on touch
constexpr int kClasses = 16;                 // 32 << 0 .. 32 << 15 (1 MiB)

struct Block {  // header in front of every allocation
  uint64_t size;  // class size or page-run size
  Block* next;    // free list link
  // References on this block: 1 when handed out by alloc. free() drops one
  // and only returns the block to a free list at 0, so a block mapped into a
  // guest (Mach OOL by reference, #9) stays alive past the message that
  // carried it until the guest deallocates it. Lock-free: Blocks live in the
  // shared arena and are touched from many processes.
  std::atomic<uint32_t> refs{0};
  // 1 when allocated by alloc_page_run (a whole page run). A page run always
  // goes back to the large free list, even when its size happens to match a
  // size class (4096, 8192, ...) — otherwise alloc_page_run would never find
  // it again and the block would be lost to the page-run allocator.
  uint32_t page_run{0};
};

struct Header {
  Lock lock;
  uint64_t bump;  // offset of the first unused byte
  Block* free_class[kClasses];
  Block* free_large;
};

Header* g_hdr;
uint8_t* g_base;

int class_of(size_t n) {
  size_t c = 32;
  for (int i = 0; i < kClasses; ++i, c <<= 1)
    if (n <= c) return i;
  return -1;
}

}  // namespace

namespace {

constexpr uint32_t kWaiters = FUTEX_WAITERS, kTid = FUTEX_TID_MASK;
// How long a locker sleeps before it looks whether the owner still exists.
constexpr long kOwnerCheckNs = 100 * 1000 * 1000;
constexpr uint64_t kLookUs = 4;  // brief spin for short critical sections without starving preempted holders

inline uint64_t ticks() {
#ifdef __aarch64__
  uint64_t t;
  asm volatile("mrs %0, cntvct_el0" : "=r"(t));
  return t;
#else
  // Host test fallback (x86_64): nanoseconds from the monotonic clock, so
  // tick_rate() is 1e9 and the Lock's timeout math is unchanged.
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
#endif
}
inline uint64_t tick_rate() {
#ifdef __aarch64__
  uint64_t f;
  asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
  return f;
#else
  return 1000000000ull;
#endif
}

// Does thread `tid` (of any process) still run? /proc/<tid>/stat: "pid (comm) state ...";
// a zombie (a main thread that ended, a process nobody has reaped yet) holds nothing.
bool thread_alive(uint32_t tid) {
  char path[40], buf[256];
  snprintf(path, sizeof path, "/proc/%u/stat", tid);
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return errno != ENOENT && errno != ESRCH;  // cannot tell: assume it runs
  ssize_t n = read(fd, buf, sizeof buf - 1);
  close(fd);
  if (n <= 0) return false;
  buf[n] = 0;
  const char* paren = strrchr(buf, ')');
  return !(paren && paren[1] == ' ' && (paren[2] == 'Z' || paren[2] == 'X'));
}

}  // namespace

void Lock::lock() {
  uint32_t tid = static_cast<uint32_t>(gettid());
  bool waited = false, looked = false;
  while (true) {
    uint32_t v = s_.load(std::memory_order_relaxed);
    if ((v & kTid) == 0) {
      // Free: take it. After a wait keep the waiters bit, others may still sleep on it.
      uint32_t nv = tid | (waited || (v & kWaiters) ? kWaiters : 0);
      if (s_.compare_exchange_weak(v, nv, std::memory_order_acquire)) return;
      continue;
    }
    if (!looked) {
      // Short spin for uncontended-microsecond critical sections; sleep quickly if the
      // holder is preempted or doing heavier work.
      looked = true;
      static const uint64_t kLimit = [] {
        uint64_t l = tick_rate() * kLookUs / 1000000;
        return l ? l : 1;
      }();
      uint64_t t0 = ticks();
      do {
#ifdef __aarch64__
        asm volatile("yield");
#else
        asm volatile("pause");
#endif
        v = s_.load(std::memory_order_relaxed);
      } while ((v & kTid) != 0 && ticks() - t0 < kLimit);
      continue;
    }
    if (!(v & kWaiters)) {
      if (!s_.compare_exchange_weak(v, v | kWaiters, std::memory_order_relaxed)) continue;
      v |= kWaiters;
    }
    struct timespec ts = {0, kOwnerCheckNs};
    long r = syscall(SYS_futex, &s_, FUTEX_WAIT, v, &ts, nullptr, 0);
    waited = true;
    if (r < 0 && errno == ETIMEDOUT && !thread_alive(v & kTid)) {
      // The owner died holding it (SIGKILL from launchd, a crash inside the kernel):
      // whoever replaces the dead owner's word has the lock.
      if (s_.compare_exchange_strong(v, tid | kWaiters, std::memory_order_acquire)) {
        logf("ikernel: recovered a lock whose owner (thread %u) died", v & kTid);
        return;
      }
    }
  }
}

void Lock::unlock() {
  uint32_t v = s_.exchange(0, std::memory_order_release);
  if (v & kWaiters) syscall(SYS_futex, &s_, FUTEX_WAKE, 1, nullptr, nullptr, 0);
}

void futex_wake_one(std::atomic<uint32_t>* w) {
  syscall(SYS_futex, w, FUTEX_WAKE, 1, nullptr, nullptr, 0);
}

void futex_wake_all(std::atomic<uint32_t>* w) {
  syscall(SYS_futex, w, FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
}

void wake_all(std::atomic<uint32_t>* w) {
  w->fetch_add(1, std::memory_order_release);
  futex_wake_all(w);
}

bool wait(std::atomic<uint32_t>* w, uint32_t expect, int64_t timeout_ns) {
  struct timespec ts, *tp = nullptr;
  if (timeout_ns >= 0) {
    ts = {static_cast<time_t>(timeout_ns / 1000000000), static_cast<long>(timeout_ns % 1000000000)};
    tp = &ts;
  }
  long r = syscall(SYS_futex, w, FUTEX_WAIT, expect, tp, nullptr, 0);
  return !(r < 0 && errno == ETIMEDOUT);
}

void init() {
  int fd = static_cast<int>(syscall(SYS_memfd_create, "ikernel-shared", 1 /*MFD_CLOEXEC*/));
  if (fd < 0 || ftruncate(fd, static_cast<off_t>(kArenaSize)) != 0) fatal("shared arena: memfd");
  void* p = mmap(nullptr, kArenaSize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, fd, 0);
  if (p == MAP_FAILED) fatal("shared arena: mmap");
  close(fd);
  g_base = static_cast<uint8_t*>(p);
  g_hdr = reinterpret_cast<Header*>(g_base);
  new (g_hdr) Header();
  g_hdr->bump = (sizeof(Header) + 63) & ~63ull;
}

// Takes a whole run of host pages from the arena (caller holds the arena lock).
// Reuses an exact-size run from the large free list when there is one; else
// bumps a fresh, page-aligned run. Sets *fresh when the run is fresh (already
// zero). The Block is page-aligned either way. Returns nullptr instead of
// killing the process when the arena is exhausted, unless fatal_on_fail.
Block* alloc_large_locked(size_t n, bool* fresh, bool fatal_on_fail) {
  uint64_t size = (n + sizeof(Block) + 4095) & ~4095ull;
  Block* b = nullptr;
  Block** prev = &g_hdr->free_large;
  for (b = g_hdr->free_large; b; prev = &b->next, b = b->next)
    if (b->size == size) {
      *prev = b->next;
      break;
    }
  if (!b) {
    *fresh = true;
    g_hdr->bump = (g_hdr->bump + 4095) & ~4095ull;
    if (g_hdr->bump + size > kArenaSize) {
      if (fatal_on_fail) fatal("shared arena exhausted");
      return nullptr;
    }
    b = reinterpret_cast<Block*>(g_base + g_hdr->bump);
    g_hdr->bump += size;
  }
  return b;
}

void* alloc_impl(size_t n, bool fatal_on_fail) {
  int c = class_of(n + sizeof(Block));
  Block* b;
  bool fresh = false;  // fresh arena memory is already zero (memfd pages)
  {
    Hold h(g_hdr->lock);
    if (c >= 0) {
      uint64_t size = 32ull << c;
      if ((b = g_hdr->free_class[c])) {
        g_hdr->free_class[c] = b->next;
      } else {
        fresh = true;
        if (g_hdr->bump + size > kArenaSize) {
          if (fatal_on_fail) fatal("shared arena exhausted");
          return nullptr;
        }
        b = reinterpret_cast<Block*>(g_base + g_hdr->bump);
        g_hdr->bump += size;
      }
      b->size = size;
    } else {
      b = alloc_large_locked(n, &fresh, fatal_on_fail);
      if (!b) return nullptr;
      b->size = (n + sizeof(Block) + 4095) & ~4095ull;
    }
  }
  // The block is the caller's alone by now: cleared without the arena's lock, which every
  // message of every process takes.
  b->next = nullptr;
  b->refs.store(1, std::memory_order_relaxed);
  b->page_run = 1;
  void* r = b + 1;
  if (!fresh) memset(r, 0, b->size - sizeof(Block));
  return r;
}

void* alloc(size_t n) { return alloc_impl(n, true); }

void* try_alloc(size_t n) { return alloc_impl(n, false); }

// Allocates a whole run of host pages (the Block is page-aligned), for Mach OOL
// by reference (#9): the run can be duplicated into a guest address range with
// mremap, which needs a page-aligned source. Always a fresh or reused exact-size
// run; never a size class (those are not page-aligned).
void* alloc_page_run_impl(size_t n, bool fatal_on_fail) {
  Block* b;
  bool fresh = false;
  {
    Hold h(g_hdr->lock);
    b = alloc_large_locked(n, &fresh, fatal_on_fail);
    if (!b) return nullptr;
    b->size = (n + sizeof(Block) + 4095) & ~4095ull;
  }
  b->next = nullptr;
  b->refs.store(1, std::memory_order_relaxed);
  b->page_run = 1;
  void* r = b + 1;
  if (!fresh) memset(r, 0, b->size - sizeof(Block));
  return r;
}

void* alloc_page_run(size_t n) { return alloc_page_run_impl(n, true); }

void* try_alloc_page_run(size_t n) { return alloc_page_run_impl(n, false); }

// The Block (page-aligned for a page run) backing a user pointer, for mapping
// the run into a guest range. Only valid for pointers from alloc_page_run.
void* block_base(void* p) {
  if (!p) return nullptr;
  return static_cast<Block*>(p) - 1;
}

// The whole run size (page-aligned) of the block backing a user pointer from
// alloc_page_run.
uint64_t block_size(void* p) {
  if (!p) return 0;
  return (static_cast<Block*>(p) - 1)->size;
}

void zero(void* p, size_t len) {
  uintptr_t a = reinterpret_cast<uintptr_t>(p), e = a + len;
  uintptr_t pa = (a + 4095) & ~uintptr_t{4095}, pe = e & ~uintptr_t{4095};
  if (pe <= pa) { memset(p, 0, len); return; }
  memset(p, 0, pa - a);
  if (madvise(reinterpret_cast<void*>(pa), pe - pa, MADV_REMOVE) != 0)
    memset(reinterpret_cast<void*>(pa), 0, pe - pa);
  memset(reinterpret_cast<void*>(pe), 0, e - pe);
}

// Takes one reference on a block (Mach OOL by reference, #9): the block stays
// alive past the free that drops the message's reference, until the guest that
// has it mapped deallocates it.
void retain(void* p) {
  if (!p) return;
  Block* b = static_cast<Block*>(p) - 1;
  b->refs.fetch_add(1, std::memory_order_relaxed);
}

void free(void* p) {
  if (!p) return;
  Block* b = static_cast<Block*>(p) - 1;
  // Drops one reference; only at zero does the block go back to a free list.
  // A block still mapped into a guest (refs > 0) keeps its pages: no
  // MADV_REMOVE, no reuse, so the guest's mapping stays valid.
  if (b->refs.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
  int c = class_of(b->size);
  // A page run always goes back to the large free list, even when its size
  // matches a size class (4096, 8192, ...): alloc_page_run only looks there.
  const bool small = !b->page_run && c >= 0 && (32ull << c) == b->size;
  // Give a large block's pages back to the memfd (before the lock: it is still the
  // caller's alone); the block stays reusable.
  if (!small) madvise(reinterpret_cast<uint8_t*>(b) + 4096, b->size > 4096 ? b->size - 4096 : 0, MADV_REMOVE);
  Hold h(g_hdr->lock);
  if (small) {
    b->next = g_hdr->free_class[c];
    g_hdr->free_class[c] = b;
  } else {
    b->next = g_hdr->free_large;
    g_hdr->free_large = b;
  }
}

}  // namespace idroid::shm
