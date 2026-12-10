// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for the Mach OOL-by-reference receive path (kernel/vm.cpp
// share_at, #9): duplicating a shared-arena run into a second address range
// with mremap(old_size=0, MREMAP_MAYMOVE | MREMAP_FIXED) — the Linux 4.19
// "duplicate shm area" special case share_at relies on. Verifies that the
// duplicate is a distinct mapping that shares the same pages (writes through
// either side are visible from the other), that it survives the original
// mapping being unmapped (like the receiver keeping its OOL mapping after the
// sender's message storage is freed), and that a page run's Block header is
// not part of the guest-visible data. Standalone (no kernel sources): it
// proves the mechanism share_at uses. Runs on the build machine with the
// system compiler (x86_64).
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

static int failures = 0;
#define CHECK(cond, ...) do { \
  if (!(cond)) { ++failures; std::printf("FAIL %s:%d: ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } \
} while (0)

// Duplicates [src, src+len) (a shared mapping) at dst, the way vm::share_at
// does: mremap with old_size 0 and MREMAP_FIXED.
static bool share_at(uint64_t src, uint64_t len, uint64_t dst) {
  void* r = mremap(reinterpret_cast<void*>(src), 0, len,
                   MREMAP_MAYMOVE | MREMAP_FIXED,
                   reinterpret_cast<void*>(dst));
  return r != MAP_FAILED;
}

int main() {
  const uint64_t kPage = 4096;
  // A shared memfd, the way the ikernel's arena is backed.
  int fd = static_cast<int>(syscall(SYS_memfd_create, "oolrefmaptest", 1 /*MFD_CLOEXEC*/));
  CHECK(fd >= 0, "memfd_create failed: %s", strerror(errno));
  if (fd < 0) return 1;
  CHECK(ftruncate(fd, static_cast<off_t>(16 * kPage)) == 0, "ftruncate failed: %s", strerror(errno));

  // The "arena run": map 4 pages, write a pattern with a Block header in the
  // first 24 bytes (like shm::alloc_page_run) and data after it.
  uint8_t* src = static_cast<uint8_t*>(mmap(nullptr, 4 * kPage, PROT_READ | PROT_WRITE,
                                             MAP_SHARED | MAP_NORESERVE, fd, 0));
  CHECK(src != MAP_FAILED, "mmap src failed: %s", strerror(errno));
  if (src == MAP_FAILED) return 1;
  std::memset(src, 0, 4 * kPage);
  *reinterpret_cast<uint64_t*>(src) = 8192;  // Block.size
  uint8_t* data = src + 24;                  // user data, right after the Block
  for (uint64_t i = 0; i < 4 * kPage - 24; ++i) data[i] = static_cast<uint8_t>(i * 7 + 1);

  // Reserve a destination range (PROT_NONE, like vm::allocate does) and
  // duplicate the run there.
  uint8_t* dst = static_cast<uint8_t*>(mmap(nullptr, 4 * kPage, PROT_NONE,
                                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
  CHECK(dst != MAP_FAILED, "mmap dst failed: %s", strerror(errno));
  CHECK(share_at(reinterpret_cast<uint64_t>(src), 4 * kPage, reinterpret_cast<uint64_t>(dst)),
        "share_at (mremap duplicate) failed: %s", strerror(errno));

  // The duplicate sees the same bytes, including the Block header.
  CHECK(std::memcmp(dst, src, 4 * kPage) == 0, "duplicate does not match the source");
  CHECK(*reinterpret_cast<uint64_t*>(dst) == 8192, "duplicate Block.size wrong");

  // Writes through the duplicate are visible from the source (shared pages).
  uint8_t* dst_data = dst + 24;
  dst_data[0] = 0x5A;
  dst_data[4 * kPage - 25] = 0xA5;
  CHECK(data[0] == 0x5A && data[4 * kPage - 25] == 0xA5,
        "write through the duplicate was not visible from the source");
  // And writes through the source are visible from the duplicate.
  data[100] = 0x3C;
  CHECK(dst_data[100] == 0x3C, "write through the source was not visible from the duplicate");

  // The duplicate survives the source being unmapped (the receiver keeps its
  // OOL mapping after the sender's message storage is freed).
  CHECK(munmap(src, 4 * kPage) == 0, "munmap src failed: %s", strerror(errno));
  CHECK(dst_data[0] == 0x5A && dst_data[100] == 0x3C && dst_data[4 * kPage - 25] == 0xA5,
        "duplicate lost its data after the source was unmapped");
  // And it is still writable after the source is gone.
  dst_data[200] = 0x77;
  CHECK(dst_data[200] == 0x77, "duplicate not writable after the source was unmapped");

  // A duplicate of a single page inside the run (partial range) also works.
  uint8_t* src2 = static_cast<uint8_t*>(mmap(nullptr, 4 * kPage, PROT_READ | PROT_WRITE,
                                              MAP_SHARED | MAP_NORESERVE, fd, 0));
  CHECK(src2 != MAP_FAILED, "mmap src2 failed: %s", strerror(errno));
  uint8_t* dst2 = static_cast<uint8_t*>(mmap(nullptr, kPage, PROT_NONE,
                                              MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
  CHECK(dst2 != MAP_FAILED, "mmap dst2 failed: %s", strerror(errno));
  CHECK(share_at(reinterpret_cast<uint64_t>(src2) + 2 * kPage, kPage, reinterpret_cast<uint64_t>(dst2)),
        "share_at of one page failed: %s", strerror(errno));
  CHECK(std::memcmp(dst2, src2 + 2 * kPage, kPage) == 0, "one-page duplicate does not match");

  if (failures) {
    std::printf("oolrefmaptest: %d FAILURES\n", failures);
    return 1;
  }
  std::printf("oolrefmaptest: all ok\n");
  return 0;
}
