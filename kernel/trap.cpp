// SPDX-License-Identifier: GPL-3.0-or-later

#include "trap.h"

#include <atomic>
#include <ctime>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

#include "gen/trap_names.inc"
#include "log.h"
#include "signals.h"
#include "proc.h"
#include "vm.h"

namespace idroid::trap {
namespace {

// The guest's return addresses: lr, then the frame-pointer chain (frames are in guest
// memory, which is this process's memory). The frames are read with
// process_vm_readv, never a bare dereference: a corrupt fp (an unmapped page
// inside the guest range) used to fault here, inside trap dispatch — and,
// when dispatch runs in the signal handler, inside the handler itself,
// killing the process with no crash lines (the audiomxd symptom).
void log_frames(int tid, const ucontext_t* uc) {
  char buf[1024];
  int n = snprintf(buf, sizeof buf, "[%d]   from %#llx lr %#llx", tid, (unsigned long long)uc->uc_mcontext.pc,
                   (unsigned long long)uc->uc_mcontext.regs[30]);
  uint64_t fp = uc->uc_mcontext.regs[29];
  for (int i = 0; i < 24 && !(fp & 7) && vm::range_in_guest(fp, 16); ++i) {
    uint64_t f[2];
    iovec local{&f, sizeof f}, remote{reinterpret_cast<void*>(fp), sizeof f};
    if (process_vm_readv(static_cast<pid_t>(syscall(SYS_getpid)), &local, 1, &remote, 1, 0) !=
        static_cast<ssize_t>(sizeof f))
      break;
    if (f[1] == 0) break;
    n += snprintf(buf + n, sizeof buf - n, " %#llx", (unsigned long long)(f[1] & 0xffffffffffull));
    if (n >= static_cast<int>(sizeof buf) - 24 || f[0] <= fp) break;
    fp = f[0];
  }
  logf("%s", buf);
}

}  // namespace

// SIGSYS trap counters (gargalo #2): per-number counts of the traps that
// still arrive via seccomp, plus the fast-svc calls that bypassed the trap.
// dispatch() runs both in the SIGSYS handler and on the fast-svc path, so
// the counters take the arrival kind with them. Only relaxed atomics and
// clock_gettime (async-signal-safe); no allocation, no locking.
namespace {
constexpr size_t kNumBsd = sizeof(gen::kBsd) / sizeof(gen::kBsd[0]);
constexpr size_t kNumMach = sizeof(gen::kMach) / sizeof(gen::kMach[0]);
std::atomic<uint64_t> g_trap_bsd[kNumBsd]{};
std::atomic<uint64_t> g_trap_mach[kNumMach]{};
std::atomic<uint64_t> g_trap_bsd_other{0};
std::atomic<uint64_t> g_trap_mach_other{0};
std::atomic<uint64_t> g_trap_platform{0};
std::atomic<uint64_t> g_trap_total{0};
std::atomic<uint64_t> g_fast_total{0};
std::atomic<uint64_t> g_trap_start_ns{0};    // CLOCK_MONOTONIC at the first trap
std::atomic<uint64_t> g_last_summary_ns{0};  // CLOCK_MONOTONIC at the last summary

uint64_t now_ns() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

void count_dispatch(const uint64_t* x, bool via_signal) {
  if (!via_signal) {
    g_fast_total.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  uint64_t total = g_trap_total.fetch_add(1, std::memory_order_relaxed) + 1;
  uint64_t start = g_trap_start_ns.load(std::memory_order_relaxed);
  if (start == 0) {
    uint64_t now = now_ns();
    // First trap claims t=0; a lost race only shifts it by one trap.
    g_trap_start_ns.compare_exchange_strong(start, now, std::memory_order_relaxed);
    g_last_summary_ns.store(now, std::memory_order_relaxed);
  }
  uint64_t num = x[16];
  if (num == 0x80000000ull) {
    g_trap_platform.fetch_add(1, std::memory_order_relaxed);
  } else if (static_cast<int64_t>(num) < 0) {
    int n = static_cast<int>(-static_cast<int64_t>(num));
    if (n >= 0 && static_cast<size_t>(n) < kNumMach)
      g_trap_mach[n].fetch_add(1, std::memory_order_relaxed);
    else
      g_trap_mach_other.fetch_add(1, std::memory_order_relaxed);
  } else {
    int n = static_cast<int>(num);
    if (n == 0) n = static_cast<int>(x[0]);  // indirect BSD: number in x0
    if (n >= 0 && static_cast<size_t>(n) < kNumBsd)
      g_trap_bsd[n].fetch_add(1, std::memory_order_relaxed);
    else
      g_trap_bsd_other.fetch_add(1, std::memory_order_relaxed);
  }
  // One-line rate summary every 1024 traps, at most every 5 s, so the boot
  // log shows the residual rate without a line per trap.
  if ((total & 1023) == 0) {
    uint64_t now = now_ns();
    uint64_t last = g_last_summary_ns.load(std::memory_order_relaxed);
    if (now - last >= 5ull * 1000000000ull &&
        g_last_summary_ns.compare_exchange_strong(last, now, std::memory_order_relaxed))
      log_syscall_counts();
  }
}
}  // namespace

void log_syscall_counts() {
  uint64_t total = g_trap_total.load(std::memory_order_relaxed);
  uint64_t fast = g_fast_total.load(std::memory_order_relaxed);
  uint64_t start = g_trap_start_ns.load(std::memory_order_relaxed);
  double elapsed = start ? static_cast<double>(now_ns() - start) / 1e9 : 0.0;
  double rate = elapsed > 0 ? static_cast<double>(total) / elapsed : 0.0;
  logf("ikernel: syscalls: %llu SIGSYS traps + %llu fast-svc in %.1fs (%.0f traps/s)",
       (unsigned long long)total, (unsigned long long)fast, elapsed, rate);
  // Top 10 trap numbers, single pass with a 10-entry insertion table.
  struct Entry { uint64_t count; const char* name; };
  Entry top[10]{};
  auto consider = [&top](uint64_t count, const char* name) {
    if (!count) return;
    for (int i = 0; i < 10; ++i) {
      if (count > top[i].count) {
        for (int j = 9; j > i; --j) top[j] = top[j - 1];
        top[i] = {count, name};
        return;
      }
    }
  };
  for (size_t n = 0; n < kNumBsd; ++n)
    consider(g_trap_bsd[n].load(std::memory_order_relaxed), bsd_name(static_cast<int>(n)));
  for (size_t n = 0; n < kNumMach; ++n)
    consider(g_trap_mach[n].load(std::memory_order_relaxed), mach_name(static_cast<int>(n)));
  consider(g_trap_platform.load(std::memory_order_relaxed), "platform");
  consider(g_trap_bsd_other.load(std::memory_order_relaxed), "bsd-other");
  consider(g_trap_mach_other.load(std::memory_order_relaxed), "mach-other");
  for (int i = 0; i < 10 && top[i].count; ++i)
    logf("ikernel: syscalls: #%d %s %llu", i + 1, top[i].name, (unsigned long long)top[i].count);
}

uint64_t trap_total() { return g_trap_total.load(std::memory_order_relaxed); }
uint64_t fast_total() { return g_fast_total.load(std::memory_order_relaxed); }
uint64_t trap_count_bsd(int n) {
  if (n < 0 || static_cast<size_t>(n) >= kNumBsd) return 0;
  return g_trap_bsd[n].load(std::memory_order_relaxed);
}
uint64_t trap_count_mach(int n) {
  if (n < 0 || static_cast<size_t>(n) >= kNumMach) return 0;
  return g_trap_mach[n].load(std::memory_order_relaxed);
}
uint64_t trap_count_platform() { return g_trap_platform.load(std::memory_order_relaxed); }
uint64_t trap_count_other() {
  return g_trap_bsd_other.load(std::memory_order_relaxed) +
         g_trap_mach_other.load(std::memory_order_relaxed);
}

const char* bsd_name(int n) {
  if (n >= 0 && n < static_cast<int>(sizeof gen::kBsd / sizeof gen::kBsd[0]) && gen::kBsd[n].name)
    return gen::kBsd[n].name;
  return "?";
}
const char* mach_name(int n) {
  if (n >= 0 && n < static_cast<int>(sizeof gen::kMach / sizeof gen::kMach[0]) && gen::kMach[n].name)
    return gen::kMach[n].name;
  return "?";
}

void dispatch(ucontext_t* uc, bool via_signal) {
  // Probes go in once the program is past its start (dyld maps over the cache's pages).
  // probe_tick() is only called with probes armed: with them off it would run on
  // every dispatch for nothing (gargalo #2, Passo 3).
  if (g_probes_on) probe_tick();
  Ctx c{uc, current_thread()};
  count_dispatch(c.x(), via_signal);
  uint64_t* x = c.x();
  uint64_t num = x[16];
  if (num == 0x80000000ull) {  // platform call
    switch (static_cast<uint32_t>(x[3])) {
      case 2:  // set cthread: the guest's TPIDRRO_EL0, which its code reads from x18
        if (c.th) c.th->tsd = x[0];
        x[18] = x[0];
        break;
      case 3:
        x[0] = c.th ? c.th->tsd : x[18];
        break;
      default:
        ILOG(kMissing, "platform call %llu", (unsigned long long)x[3]);
        break;
    }
    return;
  }
  if (static_cast<int64_t>(num) < 0) {
    int n = static_cast<int>(-static_cast<int64_t>(num));
    uint64_t a[9];
    for (int i = 0; i < 9; ++i) a[i] = x[i];
    ILOG(kEnter, "[%d] > mach %s(%#llx, %#llx, %#llx, %#llx, %#llx, %#llx)", c.th ? c.th->host_tid : 0, mach_name(n),
         (unsigned long long)x[0], (unsigned long long)x[1], (unsigned long long)x[2],
         (unsigned long long)x[3], (unsigned long long)x[4], (unsigned long long)x[5]);
    if (log_on(Log::kTrap) && log_on(Log::kCaller)) log_frames(c.th ? c.th->host_tid : 0, uc);
    uint64_t kr = mach(c, n, a);
    ILOG(kTrap, "[%d] mach %s(%#llx, %#llx, %#llx, %#llx) = %#llx", c.th ? c.th->host_tid : 0,
         mach_name(n), (unsigned long long)a[0], (unsigned long long)a[1],
         (unsigned long long)a[2], (unsigned long long)a[3], (unsigned long long)kr);
    x[0] = kr;
    return;
  }
  int n = static_cast<int>(num);
  uint64_t a[9];
  if (n == 0) {
    n = static_cast<int>(x[0]);
    for (int i = 0; i < 8; ++i) a[i] = x[i + 1];
    a[8] = 0;
  } else {
    for (int i = 0; i < 9; ++i) a[i] = x[i];
  }
  ILOG(kEnter, "[%d] > %s(%#llx, %#llx, %#llx, %#llx)", c.th ? c.th->host_tid : 0, bsd_name(n),
       (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2], (unsigned long long)a[3]);
  if (log_on(Log::kTrap) && log_on(Log::kCaller)) log_frames(c.th ? c.th->host_tid : 0, uc);
  Sys r = bsd(c, n, a);
  ILOG(kTrap, "[%d] %s(%#llx, %#llx, %#llx, %#llx) = %s%#llx", c.th ? c.th->host_tid : 0,
       bsd_name(n), (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2],
       (unsigned long long)a[3], r.err ? "errno " : "",
       (unsigned long long)(r.err ? static_cast<uint64_t>(r.err) : r.v0));
  constexpr uint64_t kCarry = 1ull << 29;
  if (r.err) {
    x[0] = static_cast<uint64_t>(r.err);
    uc->uc_mcontext.pstate |= kCarry;
  } else {
    x[0] = r.v0;
    x[1] = r.v1;
    uc->uc_mcontext.pstate &= ~kCarry;
  }
}

void guest_crashed(int sig) {
  logf("ikernel: guest process ends on signal %d", sig);
  proc::on_exit(proc::linux_signal_to_darwin(sig));
  signal(sig, SIG_DFL);
  raise(sig);  // the parent's wait sees the signal
  _exit(128 + sig);
}

}  // namespace idroid::trap
