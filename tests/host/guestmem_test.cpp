// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for kernel/guestmem.h (#17): copyin/copyout/copyinstr and the
// guarded-copy signal net. Sets up a minimal guest address space by hand
// (the range reserved PROT_NONE, a few pages mapped) and installs the same
// SIGSEGV/SIGBUS hook the kernel's signal handler runs, so a fault inside
// a guarded copy longjmps back instead of killing the test.
//   scripts/test-guestmem-local.sh
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

#include "../../kernel/guestmem.h"
#include "../../kernel/vm.h"

using namespace idroid;
using namespace idroid::guestmem;

namespace {
int failures = 0;
void check(bool ok, const char* what) {
  if (!ok) {
    ++failures;
    printf("FAIL: %s\n", what);
  }
}

// The test's signal hook: the guarded-copy net, then death for a real bug
// (a fault outside a guarded copy must still kill the process).
void on_fault(int sig, siginfo_t* si, void*) {
  guarded_copy_fault(reinterpret_cast<uint64_t>(si->si_addr));
  signal(sig, SIG_DFL);
  raise(sig);
}

void install_hooks() {
  struct sigaction sa{};
  sa.sa_sigaction = on_fault;
  sa.sa_flags = SA_SIGINFO;
  sigaction(SIGSEGV, &sa, nullptr);
  sigaction(SIGBUS, &sa, nullptr);
}

// Map host pages (4 KiB each) at a guest address.
bool map_pages(uint64_t addr, int npages) {
  void* r = mmap(reinterpret_cast<void*>(addr), static_cast<size_t>(npages) * 4096,
                 PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  return r != MAP_FAILED;
}
}  // namespace

int main() {
  install_hooks();
  // Reserve the whole guest range PROT_NONE, like vm::reserve_all().
  void* r = mmap(reinterpret_cast<void*>(vm::kGuestLo), vm::kGuestHi - vm::kGuestLo,
                 PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  check(r != MAP_FAILED, "reserve guest range");
  // Page A (0x100000000): a whole guest page mapped (4 host pages).
  // Page B (0x100004000): only its first host page mapped (partial guest page).
  // Page C (0x100008000): left unmapped.
  constexpr uint64_t kA = vm::kGuestLo;
  constexpr uint64_t kB = vm::kGuestLo + vm::kPage;
  constexpr uint64_t kC = vm::kGuestLo + 2 * vm::kPage;
  check(map_pages(kA, 4), "map page A");
  check(map_pages(kB, 1), "map first host page of B");

  // 1. copyin of a mapped page works and the bytes match.
  {
    char* p = reinterpret_cast<char*>(kA);
    for (int i = 0; i < 64; ++i) p[i] = static_cast<char>(i * 7 + 3);
    char buf[64] = {};
    check(copyin(buf, kA, 64), "copyin mapped page");
    check(memcmp(buf, p, 64) == 0, "copyin bytes match");
  }

  // 2. copyin outside the guest range fails without faulting.
  {
    char buf[8] = {};
    check(!copyin(buf, 0x1234, 8), "copyin below the guest range is EFAULT");
    check(!copyin(buf, vm::kGuestHi, 8), "copyin at the top of the range is EFAULT");
    check(!copyin(buf, vm::kGuestHi - 4, 8), "copyin running past the top is EFAULT");
    check(copyin(buf, vm::kGuestHi - 4, 0), "copyin len 0 is a no-op");
  }

  // 3. copyin of an unmapped guest page faults into the net and returns
  //    false — the process stays alive (this is the whole point of #17).
  {
    char buf[8] = {};
    check(!copyin(buf, kC, 8), "copyin unmapped page is EFAULT, not a crash");
    // And the guard is usable again after the fault.
    char buf2[64] = {};
    check(copyin(buf2, kA, 64), "copyin still works after a fault");
  }

  // 4. copyout to a mapped page lands; to an unmapped page it is EFAULT.
  {
    const char src[8] = {'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h'};
    check(copyout(kA + 128, src, 8), "copyout mapped page");
    check(memcmp(reinterpret_cast<void*>(kA + 128), src, 8) == 0, "copyout bytes land");
    check(!copyout(kC, src, 8), "copyout unmapped page is EFAULT");
  }

  // 5. copyinstr of a normal string.
  {
    char* p = reinterpret_cast<char*>(kA);
    memcpy(p + 256, "hello", 6);
    char dst[64] = {};
    check(copyinstr(dst, kA + 256, 64), "copyinstr normal string");
    check(strcmp(dst, "hello") == 0, "copyinstr string matches");
  }

  // 6. copyinstr with no NUL within maxlen fails (mapped page, no fault).
  {
    char* p = reinterpret_cast<char*>(kA);
    memset(p + 512, 'B', 64);
    char dst[64] = {};
    check(!copyinstr(dst, kA + 512, 64), "copyinstr without NUL in maxlen fails");
  }

  // 7. copyinstr whose NUL sits before the first unmapped byte of a partly
  //    mapped page still succeeds (the byte-by-byte fallback).
  {
    char* p = reinterpret_cast<char*>(kB);
    memset(p, 'A', 4096);
    memcpy(p + 100, "hello", 6);
    char dst[4096] = {};
    check(copyinstr(dst, kB + 100, 4096), "copyinstr NUL before the unmapped part");
    check(strcmp(dst, "hello") == 0, "copyinstr fallback string matches");
  }

  // 8. copyinstr with no NUL before the unmapped part fails.
  {
    char* p = reinterpret_cast<char*>(kB);
    memset(p, 'A', 4096);
    char dst[4096] = {};
    check(!copyinstr(dst, kB, 4096), "copyinstr no NUL before the unmapped part fails");
  }

  // 9. copyinstr of length zero fails.
  {
    char dst[1] = {};
    check(!copyinstr(dst, kA, 0), "copyinstr maxlen 0 fails");
  }

  if (failures) {
    printf("%d FAILURES\n", failures);
    return 1;
  }
  printf("guestmem_test: ok\n");
  return 0;
}
