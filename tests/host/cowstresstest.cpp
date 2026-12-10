// SPDX-License-Identifier: GPL-3.0-or-later

// Concurrent CoW fault stress test (brecha #8): the on_write_fault /
// prepare_write protocol (snapshot -> mprotect outside the lock -> revalidate
// + split out just the faulted page) exercised with real SIGSEGVs and real
// mprotect, by N threads faulting on the same pages at once.
//
// The fault-resolution logic here mirrors kernel/memobj.cpp line for line (same
// order: snapshot under the lock, mprotect outside it, revalidate + split, and
// re-protect + return true when a different map covers the page now). It is
// duplicated rather than linked because memobj.cpp cannot be linked standalone
// (it depends on the shm/ipc/proc/vm tables); the shared, testable piece is
// kernel/cow_map.h, which this test uses directly. The ikernel build proves
// memobj.cpp itself compiles; this test proves the protocol is correct under
// contention: no lost writes, no infinite fault loop, and the map ends empty.
//
// The spinlock is never held across a write to the protected region (the
// threads write outside the lock; the lock is only taken inside the fault
// handler and in prepare_range), so a fault can never interrupt a thread that
// holds the lock. An alarm(30) bounds an infinite fault loop.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../../kernel/cow_map.h"

namespace {
using namespace idroid::cow_map;
constexpr int kPages = 64;
constexpr uint64_t kPage = 4096;
constexpr int kThreads = 8;
constexpr int kRounds = 200;

Range g_map[kMax];
int g_used = 0;
std::atomic_flag g_lock = ATOMIC_FLAG_INIT;
std::atomic<uint32_t> g_cow{0};
uint8_t* g_region = nullptr;
std::atomic<uint64_t> g_faults{0};

struct Guard {
  Guard() { while (g_lock.test_and_set(std::memory_order_acquire)) {} }
  ~Guard() { g_lock.clear(std::memory_order_release); }
};

void erase_slot(int i) {
  if (g_map[i].cow_ro) g_cow.fetch_sub(1, std::memory_order_relaxed);
  erase(g_map, &g_used, i);
}
bool insert_slot(const Range& m) {
  if (!insert(g_map, &g_used, m)) return false;
  if (m.cow_ro) g_cow.fetch_add(1, std::memory_order_relaxed);
  return true;
}
bool split_out(int i, const Range& expected, uint64_t lo, uint64_t hi) {
  if (i < 0 || i >= g_used) return false;
  Range m = g_map[i];
  if (!same(m, expected) || m.lo > lo || m.hi < hi) return false;
  erase_slot(i);
  if (m.lo < lo) {
    Range left = m;
    left.hi = lo;
    if (!insert_slot(left) && left.cow_ro && (left.orig_prot & PROT_WRITE))
      mprotect(reinterpret_cast<void*>(left.lo), left.hi - left.lo, left.orig_prot);
  }
  if (hi < m.hi) {
    Range right = m;
    right.lo = hi;
    right.file_off += (hi - m.lo);
    if (!insert_slot(right) && right.cow_ro && (right.orig_prot & PROT_WRITE))
      mprotect(reinterpret_cast<void*>(right.lo), right.hi - right.lo, right.orig_prot);
  }
  return true;
}

// Whether the page containing `addr` is writable in this process, from
// /proc/self/maps. Mirrors the fallback in memobj::on_write_fault: when no CoW
// map covers a faulting address, this tells an already-resolved page (writable)
// apart from a genuinely read-only one. Only used on the rare no-map path.
bool page_writable(uint64_t addr) {
  int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  char line[1024];
  size_t ll = 0;
  char c;
  bool writable = false, done = false;
  while (!done && read(fd, &c, 1) == 1) {
    if (c != '\n') {
      if (ll < sizeof line - 1) line[ll++] = c;
      continue;
    }
    line[ll] = 0;
    ll = 0;
    unsigned long long lo = 0, hi = 0;
    char perms[8] = {};
    if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) == 3) {
      if (lo > addr) break;
      if (addr >= lo && addr < hi) {
        writable = perms[1] == 'w';
        done = true;
      }
    }
  }
  close(fd);
  return writable;
}

// Mirrors memobj::on_write_fault.
bool resolve_fault(uint64_t addr) {
  uint64_t page = addr & ~(kPage - 1);
  // Resolve against the map as it is now; if another thread changed it while
  // the mprotect was in flight, discard the snapshot and try again against
  // the new map. Never re-protect: a re-protect can race another thread's
  // split and leave the page read-only with no map tracking it.
  for (int attempt = 0; attempt < 8; ++attempt) {
    Range snap;
    {
      Guard g;
      int i = find_covering(g_map, g_used, addr);
      if (i < 0 || !g_map[i].cow_ro) {
        // No CoW map: already resolved (writable) or genuinely read-only.
        return page_writable(addr);
      }
      if (!(g_map[i].orig_prot & PROT_WRITE)) return false;
      snap = g_map[i];
    }
    mprotect(reinterpret_cast<void*>(page), kPage, snap.orig_prot);
    {
      Guard g;
      int i = find_covering(g_map, g_used, addr);
      if (i < 0) return true;
      if (same(g_map[i], snap)) {
        split_out(i, snap, page, page + kPage);
        return true;
      }
      // A different map covers the page now; loop and resolve against it.
    }
  }
  return true;
}

// Mirrors memobj::prepare_write (one map at a time).
bool prepare_range(uint64_t addr, uint64_t len) {
  if (!len) return false;
  uint64_t hi = addr + len;
  bool changed = false;
  for (;;) {
    Range snap;
    uint64_t ulo, uhi;
    bool found = false;
    {
      Guard g;
      for (int i = find_first_overlap(g_map, g_used, addr, hi);
           i >= 0 && i < g_used && g_map[i].lo < hi; ++i) {
        const Range& m = g_map[i];
        if (!m.cow_ro || !(m.orig_prot & PROT_WRITE)) continue;
        snap = m;
        ulo = m.lo > addr ? m.lo : addr;
        uhi = m.hi < hi ? m.hi : hi;
        found = true;
        break;
      }
    }
    if (!found) break;
    mprotect(reinterpret_cast<void*>(ulo), uhi - ulo, snap.orig_prot);
    changed = true;
    Guard g;
    int i = find_covering(g_map, g_used, ulo);
    if (i >= 0 && same(g_map[i], snap)) split_out(i, snap, ulo, uhi);
  }
  return changed;
}

void on_segv(int, siginfo_t* si, void*) {
  g_faults.fetch_add(1, std::memory_order_relaxed);
  uint64_t addr = reinterpret_cast<uint64_t>(si->si_addr);
  uint64_t base = reinterpret_cast<uint64_t>(g_region);
  if (addr < base || addr >= base + kPages * kPage) {
    fprintf(stderr, "cowstresstest: fault OUTSIDE the region: %#llx (region %#llx..%#llx)\n",
            (unsigned long long)addr, (unsigned long long)base,
            (unsigned long long)(base + kPages * kPage));
    _exit(3);
  }
  if (!resolve_fault(addr)) {
    // A genuinely read-only page: the write must not succeed. Dump the map so
    // the failure is diagnosable, then re-raise with the default action.
    fprintf(stderr, "cowstresstest: resolve_fault refused addr %#llx page %#llx\n",
            (unsigned long long)addr, (unsigned long long)(addr & ~(kPage - 1)));
    {
      Guard g;
      for (int i = 0; i < g_used; ++i)
        fprintf(stderr, "  map[%d] %#llx..%#llx entry=%d orig_prot=%d cow_ro=%d\n", i,
                (unsigned long long)g_map[i].lo, (unsigned long long)g_map[i].hi,
                g_map[i].entry_id, g_map[i].orig_prot, (int)g_map[i].cow_ro);
    }
    signal(SIGSEGV, SIG_DFL);
    raise(SIGSEGV);
  }
}

void worker(int id) {
  // Each thread writes its own byte in every page, in a rotating order, so
  // concurrent faults on the same page are the norm and no two threads share
  // a byte (a lost write is detected by the final check, not by a race).
  for (int r = 0; r < kRounds; ++r) {
    for (int p = 0; p < kPages; ++p) {
      int page = (p + r + id) % kPages;
      g_region[page * kPage + id] = static_cast<uint8_t>(id + r);
    }
  }
}

void bulk_writer() {
  // prepare_write's pattern: unprotect a multi-page range up front, then write
  // it, while the other threads fault on the same pages.
  for (int r = 0; r < 50; ++r) {
    uint64_t base = reinterpret_cast<uint64_t>(g_region) + (r % 4) * 16 * kPage;
    prepare_range(base, 16 * kPage);
    for (int p = 0; p < 16; ++p)
      g_region[(r % 4) * 16 * kPage + p * kPage + 100] = static_cast<uint8_t>(r);
  }
}
}  // namespace

int main() {
  alarm(30);  // an infinite fault loop fails instead of hanging
  g_region = static_cast<uint8_t*>(
      mmap(nullptr, kPages * kPage, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (g_region == MAP_FAILED) {
    perror("mmap");
    return 1;
  }
  memset(g_region, 0, kPages * kPage);

  struct sigaction sa{};
  sa.sa_sigaction = on_segv;
  sa.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigemptyset(&sa.sa_mask);
  if (sigaction(SIGSEGV, &sa, nullptr) != 0) {
    perror("sigaction");
    return 1;
  }

  // One CoW range over the whole region, then write-protect it.
  {
    Guard g;
    insert_slot(Range{reinterpret_cast<uint64_t>(g_region),
                      reinterpret_cast<uint64_t>(g_region) + kPages * kPage, 1, 0,
                      PROT_READ | PROT_WRITE, true, false, true});
  }
  if (mprotect(g_region, kPages * kPage, PROT_READ) != 0) {
    perror("mprotect");
    return 1;
  }

  std::vector<std::thread> th;
  for (int i = 0; i < kThreads; ++i) th.emplace_back(worker, i);
  std::thread bulk(bulk_writer);
  for (auto& t : th) t.join();
  bulk.join();

  int failures = 0;
  // Every worker byte holds the last round's value; the bulk bytes too.
  for (int p = 0; p < kPages; ++p) {
    for (int id = 0; id < kThreads; ++id) {
      uint8_t want = static_cast<uint8_t>(id + kRounds - 1);
      if (g_region[p * kPage + id] != want) {
        if (failures < 5)
          printf("FAIL: page %d thread %d: got %d want %d\n", p, id, g_region[p * kPage + id], want);
        ++failures;
      }
    }
    // The bulk writer's last round for block p/16 is the largest r <= 49 with
    // r%4 == p/16: 48, 49, 46, 47 for blocks 0..3.
    static const uint8_t kLastBulk[4] = {48, 49, 46, 47};
    uint8_t want_bulk = kLastBulk[p / 16];
    if (g_region[p * kPage + 100] != want_bulk) {
      if (failures < 5)
        printf("FAIL: page %d bulk byte: got %d want %d\n", p, g_region[p * kPage + 100], want_bulk);
      ++failures;
    }
  }
  {
    Guard g;
    if (g_used != 0) {
      printf("FAIL: map not empty after all faults: %d entries left\n", g_used);
      ++failures;
    }
    if (g_cow.load(std::memory_order_relaxed) != 0) {
      printf("FAIL: cow count not zero: %u\n", g_cow.load(std::memory_order_relaxed));
      ++failures;
    }
  }
  printf("cowstresstest: %llu faults, %d failures\n",
         (unsigned long long)g_faults.load(), failures);
  if (failures) return 1;
  printf("cowstresstest: all checks passed\n");
  return 0;
}
