// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for the Mach OOL-by-reference arena support (kernel/shm.cpp, #9):
// page-run allocation (alloc_page_run), the page-aligned Block, and the
// retain/free reference counting that keeps a block alive while a guest has
// it mapped. Links the real shm.cpp; runs on the build machine with the
// system compiler (x86_64). The aarch64 path is proven by the ikernel build
// (scripts/build.sh) and the NDK build below.
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>

#include "../../kernel/shm.h"

namespace idroid {
// Minimal stubs: the test only needs logf/fatal to link (fatal is never hit
// on a passing run).
void logf(const char* fmt, ...) {
  (void)fmt;
}
void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  std::abort();
}
}  // namespace idroid

using namespace idroid;

static int failures = 0;
#define CHECK(cond, ...) do { \
  if (!(cond)) { ++failures; std::printf("FAIL %s:%d: ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } \
} while (0)

int main() {
  shm::init();

  // alloc_page_run: the Block is page-aligned, the user pointer follows it,
  // and the run size is a whole number of host pages covering the request.
  void* p = shm::alloc_page_run(5000);
  CHECK(p != nullptr, "alloc_page_run returned null");
  void* base = shm::block_base(p);
  CHECK(base != nullptr, "block_base returned null");
  CHECK((reinterpret_cast<uintptr_t>(base) & 4095) == 0, "Block is not page-aligned: %p", base);
  CHECK(static_cast<uint8_t*>(p) - static_cast<uint8_t*>(base) == 24,
        "user data is not right after the Block header");
  uint64_t run = shm::block_size(p);
  CHECK(run % 4096 == 0, "run size %llu is not a whole number of pages", (unsigned long long)run);
  CHECK(run >= 5000 + 24, "run size %llu too small for 5000 bytes", (unsigned long long)run);
  CHECK(run == 8192, "run size for 5000 bytes should be 8192, got %llu", (unsigned long long)run);

  // A small alloc_page_run (below the 4 KiB threshold) still gets a page run.
  void* small = shm::alloc_page_run(100);
  CHECK(shm::block_size(small) == 4096, "small run size should be 4096, got %llu",
        (unsigned long long)shm::block_size(small));
  CHECK((reinterpret_cast<uintptr_t>(shm::block_base(small)) & 4095) == 0,
        "small Block is not page-aligned");

  // Reference counting: alloc gives refs=1. Retain -> 2. Free -> 1 (the block
  // is NOT returned to a free list: its data survives and a fresh alloc of the
  // same size gets a different block). Free again -> 0 (the block IS freed:
  // a fresh alloc of the same size reuses it, zeroed).
  std::memset(p, 0xAB, 5000);
  shm::retain(p);                       // refs 1 -> 2 (receiver maps it)
  shm::free(p);                         // refs 2 -> 1 (message storage freed)
  // The block must not have been reused: its data is intact, and a new alloc
  // of the same size lands elsewhere.
  CHECK(static_cast<uint8_t*>(p)[0] == 0xAB && static_cast<uint8_t*>(p)[4999] == 0xAB,
        "block data was clobbered while refs > 0");
  void* q = shm::alloc_page_run(5000);
  CHECK(q != p, "block was reused while refs > 0 (q == p)");
  CHECK(static_cast<uint8_t*>(p)[0] == 0xAB,
        "block data was clobbered by a later alloc while refs > 0");
  shm::free(q);
  shm::free(p);                         // refs 1 -> 0 (receiver deallocated)
  // Now the block is free: a fresh alloc of the same size reuses it, zeroed.
  void* r = shm::alloc_page_run(5000);
  CHECK(r == p, "freed block was not reused (r=%p, p=%p)", r, p);
  CHECK(static_cast<uint8_t*>(r)[0] == 0 && static_cast<uint8_t*>(r)[4999] == 0,
        "reused block was not zeroed");
  shm::free(r);

  // The small run is independent: freeing it does not touch the large one.
  std::memset(small, 0xCD, 100);
  shm::free(small);
  void* s2 = shm::alloc_page_run(100);
  CHECK(s2 == small, "small freed block was not reused");
  CHECK(static_cast<uint8_t*>(s2)[0] == 0, "small reused block was not zeroed");
  shm::free(s2);

  // try_alloc / try_alloc_page_run (#18): an allocation bigger than the
  // whole arena returns nullptr instead of killing the process, so a
  // guest-sized allocation can fail the send with MACH_SEND_NO_BUFFER. A
  // normal one still works and is zeroed.
  void* huge = shm::try_alloc((8ull << 30) + 1);
  CHECK(huge == nullptr, "try_alloc past the arena should return null, got %p", huge);
  void* huge_run = shm::try_alloc_page_run((8ull << 30) + 1);
  CHECK(huge_run == nullptr, "try_alloc_page_run past the arena should return null, got %p",
        huge_run);
  void* t = shm::try_alloc(64);
  CHECK(t != nullptr, "try_alloc of 64 bytes should succeed");
  CHECK(static_cast<uint8_t*>(t)[0] == 0, "try_alloc block was not zeroed");
  shm::free(t);
  void* tr = shm::try_alloc_page_run(5000);
  CHECK(tr != nullptr, "try_alloc_page_run of 5000 bytes should succeed");
  CHECK(shm::block_size(tr) == 8192, "try_alloc_page_run run size should be 8192, got %llu",
        (unsigned long long)shm::block_size(tr));
  shm::free(tr);

  if (failures) {
    std::printf("oolshmtest: %d FAILURES\n", failures);
    return 1;
  }
  std::printf("oolshmtest: all ok\n");
  return 0;
}
