// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for the V10 kevent migration: the changelist/eventlist accesses
// in kernel/kevent.cpp (load/store, workq_collect's list copyout) used a
// bare memcpy on guest addresses; an unmapped page inside the guest range
// faulted the process. They now go through copyin/copyout, so a bad
// address is skipped (changelist) or -1 (eventlist) instead of a host
// fault. Links the real kernel/kevent.cpp; the rest of the kernel is
// stubs below. Runs under qemu-aarch64-static (no phone or firmware):
//   scripts/test-kevent-local.sh
//
// Exit code: 0 when every case passes, 1 otherwise. A SIGSEGV/SIGBUS
// anywhere in the test fails it outright (the old code dies on cases 2-3);
// the fault handler runs the guarded-copy net first, exactly like the
// production signal entry, so a fault inside a guarded copy returns to
// the copy instead of killing the process.

#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include "guestmem.h"
#include "ipc.h"
#include "kevent.h"
#include "log.h"
#include "vm.h"

using namespace idroid;

namespace {

int g_passed = 0;
int g_failed = 0;

void ok(bool cond, const char* name) {
  if (cond) {
    ++g_passed;
    printf("PASS: %s\n", name);
  } else {
    ++g_failed;
    printf("FAIL: %s\n", name);
  }
}

// Any fault outside a guarded copy is the bug back; a fault inside one
// longjmps back to the copy (the production signal entry does this).
void on_fault(int sig, siginfo_t* si, void*) {
  guestmem::guarded_copy_fault(reinterpret_cast<uint64_t>(si->si_addr));
  char buf[160];
  int n = snprintf(buf, sizeof buf, "FAIL: test faulted with signal %d at %#llx (bare guest dereference?)\n",
                   sig, (unsigned long long)reinterpret_cast<uint64_t>(si->si_addr));
  if (n > 0) {
    ssize_t ignored = write(2, buf, static_cast<size_t>(n));
    (void)ignored;
  }
  _exit(1);
}

void install_hooks() {
  struct sigaction sa{};
  sa.sa_sigaction = on_fault;
  sa.sa_flags = SA_SIGINFO;
  sigaction(SIGSEGV, &sa, nullptr);
  sigaction(SIGBUS, &sa, nullptr);
}

bool map_pages(uint64_t addr, int npages) {
  void* r = mmap(reinterpret_cast<void*>(addr), static_cast<size_t>(npages) * 4096,
                 PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  return r != MAP_FAILED;
}

constexpr uint64_t kChanges = vm::kGuestLo + 0x10000;   // changelist page (kevent_qos_s)
constexpr uint64_t kList = vm::kGuestLo + 0x20000;      // eventlist page
constexpr uint64_t kData = vm::kGuestLo + 0x30000;      // data page
constexpr uint64_t kUnmapped = vm::kGuestLo + 0x40000;  // inside the guest range, PROT_NONE

// kevent_qos_s, the widest form (which == 374, 72 bytes): ident, filter,
// flags, qos, udata, fflags, xflags, data, ext[4].
constexpr int16_t kEvfiltUser = -10;
constexpr uint16_t kEvAdd = 0x1, kEvEnable = 0x4, kEvClear = 0x20;
constexpr uint32_t kNoteTrigger = 0x01000000;

void put_change(uint64_t at, uint64_t ident, uint64_t udata) {
  uint8_t e[72] = {};
  memcpy(e, &ident, 8);
  int16_t filter = kEvfiltUser;
  memcpy(e + 8, &filter, 2);
  uint16_t flags = kEvAdd | kEvEnable | kEvClear;
  memcpy(e + 10, &flags, 2);
  uint32_t qos = 0;
  memcpy(e + 12, &qos, 4);
  memcpy(e + 16, &udata, 8);
  uint32_t fflags = kNoteTrigger;
  memcpy(e + 24, &fflags, 4);
  memcpy(reinterpret_cast<void*>(at), e, sizeof e);
}

}  // namespace

// ---- stubs for what kernel/kevent.cpp needs (the test links it directly) ----
namespace idroid {
uint32_t g_log_mask = 0;
char g_log_only[256] = {};
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  std::abort();
}
namespace commpage {
uint64_t g_timebase_numer = 1, g_timebase_denom = 1;
}  // namespace commpage
namespace ipc {
bool peek(uint32_t, uint32_t*, uint32_t*) { return false; }
uint64_t receive_into(uint32_t, uint64_t, uint64_t, uint32_t, uint32_t*) { return 0; }
void set_ready_hook(uint32_t, ReadyHook, uint64_t) {}
void clear_ready_hook(uint32_t) {}
}  // namespace ipc
namespace proc {
int32_t self_pid() { return 1; }
std::atomic<uint32_t>* events_word() {
  static std::atomic<uint32_t> w{0};
  return &w;
}
bool event_state(int32_t, uint32_t*, uint32_t*, bool*, int32_t*) { return false; }
bool poll_children() { return false; }
}  // namespace proc
namespace threads {
void kevent_request(bool) {}
void workloop_request(uint64_t, int32_t) {}
}  // namespace threads
namespace shm {
bool wait(std::atomic<uint32_t>*, uint32_t, int64_t) { return false; }
}  // namespace shm
ThreadHost* current_thread() { return nullptr; }
int create_host_thread(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*) { return 0; }
}  // namespace idroid

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  install_hooks();
  // Reserve the whole guest range PROT_NONE, like vm::reserve_all().
  void* r = mmap(reinterpret_cast<void*>(vm::kGuestLo), vm::kGuestHi - vm::kGuestLo, PROT_NONE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  ok(r != MAP_FAILED, "reserve guest range");
  if (r == MAP_FAILED) {
    printf("%d passed, %d failed\n", g_passed, g_failed);
    return 1;
  }
  ok(map_pages(kChanges, 1) && map_pages(kList, 1) && map_pages(kData, 1), "map test pages");

  // ---- 1. positive control: EVFILT_USER + NOTE_TRIGGER fires once ----
  put_change(kChanges, 1234, 0xABCD);
  kevent::workq_apply(kChanges, 1);
  uint64_t left = 0;
  int n = kevent::workq_collect(0, 0, kList, kData, 4096, &left, false);
  ok(n == 1, "workq: user event delivers one event");
  {
    uint8_t e[72];
    memcpy(e, reinterpret_cast<void*>(kList), sizeof e);
    uint64_t ident = 0, udata = 0;
    int16_t filter = 0;
    uint32_t fflags = 0;
    memcpy(&ident, e, 8);
    memcpy(&filter, e + 8, 2);
    memcpy(&udata, e + 16, 8);
    memcpy(&fflags, e + 24, 4);
    ok(ident == 1234 && filter == kEvfiltUser && udata == 0xABCD && (fflags & kNoteTrigger),
       "workq: delivered event has the registered ident/filter/udata/fflags");
  }
  // EV_CLEAR consumed it: a second collect finds nothing.
  n = kevent::workq_collect(0, 0, kList, kData, 4096, &left, false);
  ok(n == 0, "workq: EV_CLEAR event does not deliver twice");

  // ---- 2. unmapped changelist: skipped, no crash ----
  // workq_apply on an unmapped changelist returns (the change is skipped);
  // the old code died in load()'s memcpy. The knote from case 1 is still
  // registered, so a later collect still works.
  kevent::workq_apply(kUnmapped, 1);
  ok(true, "workq_apply: unmapped changelist returns without faulting");
  put_change(kChanges, 1234, 0xABCD);
  kevent::workq_apply(kChanges, 1);  // re-trigger the same knote
  n = kevent::workq_collect(0, 0, kList, kData, 4096, &left, false);
  ok(n == 1, "workq: still delivers after the skipped change");

  // ---- 3. unmapped eventlist: -1, no crash ----
  put_change(kChanges, 777, 0x777);
  kevent::workq_apply(kChanges, 1);
  n = kevent::workq_collect(0, 0, kUnmapped, kData, 4096, &left, false);
  ok(n == -1, "workq_collect: unmapped eventlist returns -1, no fault");

  printf("%d passed, %d failed\n", g_passed, g_failed);
  return g_failed ? 1 : 0;
}
