// SPDX-License-Identifier: GPL-3.0-or-later

// Minimal guest address space for host tests (sysctltest, ...): reserves
// [kGuestLo, kGuestHi) PROT_NONE, installs the SIGSEGV/SIGBUS hook the
// kernel's signal handler runs, and hands out guest buffers from a bump
// allocator. The test writes its buffers into guest memory with plain
// memcpy (the pages are mapped in the test process) and passes guest
// addresses to the kernel entry points, so copyin/copyout exercise the
// real path — including the EFAULT path when the test passes a bad address
// on purpose. (guestmem_test keeps its own setup: it needs partly mapped
// pages, which a bump allocator cannot express.)
#pragma once

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

#include "../../kernel/guestmem.h"
#include "../../kernel/vm.h"

namespace guest_test {

namespace {
uint64_t g_next = 0;         // next free guest address (bump allocator)
uint64_t g_mapped_upto = 0;  // host pages mapped below this guest address
bool g_ready = false;

void on_fault(int sig, siginfo_t* si, void*) {
  idroid::guestmem::guarded_copy_fault(reinterpret_cast<uint64_t>(si->si_addr));
  signal(sig, SIG_DFL);
  raise(sig);
}
}  // namespace

// Reserves the guest range and installs the fault hook. Idempotent.
inline bool init() {
  if (g_ready) return true;
  struct sigaction sa{};
  sa.sa_sigaction = on_fault;
  sa.sa_flags = SA_SIGINFO;
  sigaction(SIGSEGV, &sa, nullptr);
  sigaction(SIGBUS, &sa, nullptr);
  void* r = mmap(reinterpret_cast<void*>(idroid::vm::kGuestLo),
                 idroid::vm::kGuestHi - idroid::vm::kGuestLo, PROT_NONE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (r == MAP_FAILED) return false;
  g_next = idroid::vm::kGuestLo;
  g_mapped_upto = idroid::vm::kGuestLo;
  g_ready = true;
  return true;
}

// Hands out n bytes of guest memory (8-byte aligned), mapping the host
// pages they need. Returns 0 when the reservation failed.
inline uint64_t alloc(size_t n) {
  uint64_t addr = (g_next + 7) & ~7ull;
  uint64_t end = addr + ((n + 7) & ~7ull);
  while (g_mapped_upto < end) {
    void* r = mmap(reinterpret_cast<void*>(g_mapped_upto), 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (r == MAP_FAILED) return 0;
    g_mapped_upto += 4096;
  }
  g_next = end;
  return addr;
}

// Copies host bytes into a guest buffer from alloc().
inline void put(uint64_t guest_addr, const void* data, size_t n) {
  memcpy(reinterpret_cast<void*>(guest_addr), data, n);
}

// Reads guest bytes back into a host buffer.
inline void get(void* data, uint64_t guest_addr, size_t n) {
  memcpy(data, reinterpret_cast<void*>(guest_addr), n);
}

// A guest address in the reserved range that was never mapped: reading or
// writing it faults into the guarded-copy net (EFAULT, not a crash).
inline uint64_t unmapped_addr() { return idroid::vm::kGuestLo + (1ull << 24); }

}  // namespace guest_test
