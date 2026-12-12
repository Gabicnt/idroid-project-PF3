// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for the silent audiomxd death (2026-12-11): the process died with
// host signal 11 ("ended without notice") 7 times per boot and never printed
// a crash report, while crash reporting itself worked (coreservicesd's
// breakpoint produced a full report). Three places that read guest memory
// with a bare dereference could fault inside the signal handler or trap
// dispatch and kill the process before any line was logged:
//
//   - kernel/signals.cpp log_guest_frames: the frame-pointer walk read
//     [fp] straight from guest memory; a corrupt fp (an unmapped page
//     inside the guest range) faulted inside the handler.
//   - kernel/trap.cpp log_frames: the same walk in trap dispatch.
//   - kernel/isa_compat.cpp ldapr: the LDAPR emulator probed the operand
//     with process_vm_readv and then loaded it with a bare atomic load;
//     a page unmapped between the two faulted inside the SIGILL handler.
//
// The fix reads guest frames through process_vm_readv (never a bare
// dereference), does the LDAPR load under the guarded-copy net, and finds
// the ThreadHost in idroid_signal_entry from TPIDR_EL0 instead of sp (a
// faulting thread with an exhausted or corrupt stack had sp pointing at
// unmapped memory, and the old sp-derived magic probe faulted inside the
// handler before dispatch).
//
// Runs under qemu-aarch64-static -cpu cortex-a53 (a core without LRCPC,
// like the Kryo 585, so the LDAPR path is taken), no phone or firmware:
//   scripts/test-crashframes-local.sh
//
// Exit code: 0 when every case passes, 1 otherwise. A SIGSEGV/SIGBUS
// anywhere in the test fails it outright (the old code dies on case 2).

#include <asm/hwcap.h>
#include <asm/sigcontext.h>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include "guestmem.h"
#include "isa_compat.h"
#include "isa_patch.h"
#include "loader.h"
#include "log.h"
#include "signals.h"
#include "vm.h"

using namespace idroid;

namespace {

int g_passed = 0;
int g_failed = 0;
int g_skipped = 0;
// qemu-aarch64-static does not implement process_vm_readv (ENOSYS), so the
// readv-dependent cases cannot run there; they run on the device, where the
// kernel implements it (the production code already relies on it).
bool g_readv_ok = false;

void probe_readv() {
  char src[8] = "probe!";
  char dst[8] = {};
  struct iovec l{dst, sizeof dst}, r{src, sizeof src};
  g_readv_ok = process_vm_readv(static_cast<pid_t>(syscall(SYS_getpid)), &l, 1, &r, 1, 0) ==
               static_cast<ssize_t>(sizeof dst);
}

void ok(bool cond, const char* name) {
  if (cond) {
    ++g_passed;
    printf("PASS: %s\n", name);
  } else {
    ++g_failed;
    printf("FAIL: %s\n", name);
  }
}

// Any fault in this test is the bug back: the old bare dereference.
void on_fault(int sig, siginfo_t* si, void*) {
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

// In the forked child only: a fault inside a guarded guest copy longjmps
// back to the copy (what the production signal entry does); any other
// fault is the bug back.
void child_on_fault(int sig, siginfo_t* si, void*) {
  guestmem::guarded_copy_fault(reinterpret_cast<uint64_t>(si->si_addr));
  _exit(1);
}

// Forks, runs fn() in the child, and returns the child's exit code, or
// 128+sig when it died on a signal. The child closes the shared log fd
// (its crash_report writes would corrupt the parent's read_log) and
// installs the guarded-copy net as its fault handler.
template <typename F>
int run_in_child(F&& fn) {
  pid_t pid = fork();
  if (pid < 0) return -1;
  if (pid == 0) {
    close(kLogFd);
    struct sigaction sa{};
    sa.sa_sigaction = child_on_fault;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    fn();
    _exit(0);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  if (WIFEXITED(status)) return WEXITSTATUS(status);
  if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
  return -1;
}

// The log goes to fd 1000 (kLogFd); point it at a memfd we read back
// (no filesystem path: /tmp does not exist on Android).
int g_logfd = -1;
char g_logbuf[8192];

void capture_log() {
  g_logfd = static_cast<int>(syscall(SYS_memfd_create, "crashframes-log", 1 /*MFD_CLOEXEC*/));
  if (g_logfd < 0) return;
  dup2(g_logfd, 1000);
}

const char* read_log() {
  if (g_logfd < 0) return "";
  lseek(g_logfd, 0, SEEK_SET);
  ssize_t n = read(g_logfd, g_logbuf, sizeof g_logbuf - 1);
  if (n < 0) n = 0;
  g_logbuf[n] = 0;
  ftruncate(g_logfd, 0);
  lseek(g_logfd, 0, SEEK_SET);
  return g_logbuf;
}

bool map_pages(uint64_t addr, int npages) {
  void* r = mmap(reinterpret_cast<void*>(addr), static_cast<size_t>(npages) * 4096,
                 PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  return r != MAP_FAILED;
}

constexpr uint64_t kP1 = vm::kGuestLo + 0x1000;   // mapped frame page
constexpr uint64_t kP2 = vm::kGuestLo + 0x2000;   // mapped frame page
constexpr uint64_t kUnmapped = vm::kGuestLo + 0x3000;
constexpr uint64_t kCode = vm::kGuestLo + 0x10000;  // LDAPR instruction page
constexpr uint64_t kData = vm::kGuestLo + 0x20000;  // LDAPR operand page

void put_frame(uint64_t at, uint64_t next, uint64_t ret) {
  uint64_t f[2] = {next, ret};
  memcpy(reinterpret_cast<void*>(at), f, sizeof f);
}

}  // namespace

// ---- stubs for what kernel/signals.cpp needs (the test links it directly) ----
namespace idroid {
char g_exe_path[1024] = "crashframes_test";
namespace loader {
SharedCache g_cache{};
bool in_codekeep_image(uint64_t) { return false; }
}  // namespace loader
namespace vm {
bool write_code(uint64_t, const void*, size_t) { return false; }
bool write_held(uint64_t) { return false; }
void note_ro_cache_write(uint64_t, uint64_t) {}
bool is_free(uint64_t, uint64_t) { return true; }
}  // namespace vm
namespace proc {
int32_t self_pid() { return 1; }
}  // namespace proc
namespace trap {
void dispatch(ucontext_t*, bool) {}
[[noreturn]] void guest_crashed(int) { _exit(3); }
}  // namespace trap
namespace kevent {
void dump_recent() {}
}  // namespace kevent
namespace memobj {
bool on_write_fault(uint64_t) { return false; }
}  // namespace memobj
bool isa_patch_site(uint64_t, uint32_t) { return false; }
void isa_patch_count(uint64_t, uint32_t, bool) {}
IsaPatchClass isa_patch_classify(uint32_t) { return IsaPatchClass::kOther; }
uint32_t isa_patch_orig(uint64_t) { return 0; }
void isa_patch_stats_log(IsaPatchLogFn) {}
}  // namespace idroid
// (idroid_signal_entry comes from kernel/entry.S now; it used to be stubbed here.)
extern "C" void idroid_signal_dispatch(int, siginfo_t*, void*);

int main() {
  install_hooks();
  capture_log();
  probe_readv();
  // Reserve the whole guest range PROT_NONE, like vm::reserve_all().
  void* r = mmap(reinterpret_cast<void*>(vm::kGuestLo), vm::kGuestHi - vm::kGuestLo, PROT_NONE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  ok(r != MAP_FAILED, "reserve guest range");
  if (r == MAP_FAILED) {
    printf("%d passed, %d failed\n", g_passed, g_failed);
    return 1;
  }
  ok(map_pages(kP1, 1) && map_pages(kP2, 1) && map_pages(kCode, 1) && map_pages(kData, 1),
     "map test pages");

  // ---- log_guest_frames: the crash-report walk ----
  put_frame(kP1, kP2, 0x180000100);
  put_frame(kP2, 0, 0x180000200);
  if (g_readv_ok) {
    log_guest_frames(kP1);
    {
      const char* log = read_log();
      ok(strstr(log, "frame  0") && strstr(log, "frame  1"), "frame walk: valid 2-frame chain");
    }
    // The regression: the next frame is an unmapped page inside the guest
    // range. The old code faulted on the bare read; the fixed code stops.
    put_frame(kP1, kUnmapped, 0x180000100);
    log_guest_frames(kP1);
    {
      const char* log = read_log();
      ok(strstr(log, "frame  0") && !strstr(log, "frame  1"),
         "frame walk: stops at an unmapped frame (no fault)");
    }
  } else {
    ++g_skipped;
    printf("SKIP: frame-walk read cases (no process_vm_readv here; run on device)\n");
    // Still exercise the walk: with no readv it must return, not fault.
    log_guest_frames(kP1);
    ok(!strstr(read_log(), "frame"), "frame walk: no readv, returns without faulting");
  }
  // fp itself unmapped, zero, or misaligned: nothing to walk, no fault.
  log_guest_frames(kUnmapped);
  ok(!strstr(read_log(), "frame"), "frame walk: fp on an unmapped page");
  log_guest_frames(0);
  ok(!strstr(read_log(), "frame"), "frame walk: fp zero");
  log_guest_frames(kP1 + 3);
  ok(!strstr(read_log(), "frame"), "frame walk: fp misaligned");

  // ---- isa_compat LDAPR: the SIGILL-handler load ----
  isa_compat::init();
  if (!g_readv_ok) {
    ++g_skipped;
    printf("SKIP: LDAPR cases (no process_vm_readv here; run on device)\n");
  } else {
    // ldapr x0, [x1] (64-bit).
    uint32_t insn = 0xF8BFC020;
    memcpy(reinterpret_cast<void*>(kCode), &insn, sizeof insn);
    uint64_t want = 0x1122334455667788ull;
    memcpy(reinterpret_cast<void*>(kData), &want, sizeof want);
    ucontext_t uc{};
    uc.uc_mcontext.pc = kCode;
    uc.uc_mcontext.regs[1] = kData;
    uc.uc_mcontext.regs[0] = 0;
    bool handled = isa_compat::emulate(&uc);
    if (!handled && uc.uc_mcontext.pc == kCode) {
      // The host has LRCPC, so there is no RCpc gap to emulate: the LDAPR
      // path cannot be exercised here. (Diagnose: print the feature bits.)
      unsigned long hwcap = getauxval(AT_HWCAP);
      printf("SKIP: LDAPR cases (emulate declined; hwcap=%lx LRCPC=%d insn=%#x)\n", hwcap,
             !!(hwcap & HWCAP_LRCPC), *reinterpret_cast<uint32_t*>(kCode));
      ++g_skipped;
    } else {
      ok(handled && uc.uc_mcontext.regs[0] == want && uc.uc_mcontext.pc == kCode + 4,
         "ldapr: mapped operand loads the value");
      // Unmapped operand: declines, no fault (the probe already refused
      // it; the guarded load is the net for the probe/load race).
      uc.uc_mcontext.pc = kCode;
      uc.uc_mcontext.regs[1] = kUnmapped;
      uc.uc_mcontext.regs[0] = 0xdead;
      ok(!isa_compat::emulate(&uc) && uc.uc_mcontext.pc == kCode,
         "ldapr: unmapped operand declines without faulting");
      // Unaligned operand: declines, no fault.
      uc.uc_mcontext.pc = kCode;
      uc.uc_mcontext.regs[1] = kData + 3;
      ok(!isa_compat::emulate(&uc) && uc.uc_mcontext.pc == kCode,
         "ldapr: unaligned operand declines without faulting");
    }
  }

  // ---- isa_compat::emulate_insn with FJCVTZS (V30) ----
  // The stale-icache retry calls emulate_insn with the pre-patch word
  // while the live word at the PC is already the patched stub (a B).
  // jscvt must still convert correctly AND accumulate the FPSR
  // exception bits (the PF3 emulator only writes NZCV).
  {
    // fjcvtzs w1, d0; d0 = 1.5 -> 1, inexact.
    uint32_t fjcv = 0x1E7E0001;
    uint32_t stub = 0x14000000;  // b . (the patched stub branch)
    memcpy(reinterpret_cast<void*>(kCode), &stub, sizeof stub);
    ucontext_t uc{};
    uc.uc_mcontext.pc = kCode;
    uc.uc_mcontext.regs[1] = 0xdead;
    // fpsimd context at the start of __reserved.
    auto* fp = reinterpret_cast<fpsimd_context*>(uc.uc_mcontext.__reserved);
    fp->head.magic = FPSIMD_MAGIC;
    fp->head.size = sizeof(fpsimd_context);
    fp->fpsr = 0;
    fp->fpcr = 0;
    // d0 = 1.5
    uint64_t bits = 0x3FF8000000000000ull;
    memcpy(&fp->vregs[0], &bits, sizeof bits);
    bool handled = isa_compat::emulate_insn(&uc, fjcv);
    ok(handled && uc.uc_mcontext.regs[1] == 1 && uc.uc_mcontext.pc == kCode + 4,
       "emulate_insn fjcvtzs: converts with the pre-patch word, live word is a stub");
    ok(handled && fp->fpsr == (1u << 4),
       "emulate_insn fjcvtzs: FPSR accumulates Inexact (V30)");
    ok(handled && (uc.uc_mcontext.pstate & 0x40000000u) == 0,
       "emulate_insn fjcvtzs: NZCV Z=0 (inexact)");
    // Exact value: d0 = 2.0 -> 2, no exception, Z=1.
    bits = 0x4000000000000000ull;  // 2.0
    memcpy(&fp->vregs[0], &bits, sizeof bits);
    fp->fpsr = 0;
    uc.uc_mcontext.pc = kCode;
    uc.uc_mcontext.regs[1] = 0xdead;
    uc.uc_mcontext.pstate = 0;
    handled = isa_compat::emulate_insn(&uc, fjcv);
    ok(handled && uc.uc_mcontext.regs[1] == 2 && fp->fpsr == 0 &&
           (uc.uc_mcontext.pstate & 0x40000000u) != 0,
       "emulate_insn fjcvtzs: exact value, no FPSR bits, Z=1");
    // emulate() with the live stub word declines (it is not fjcvtzs),
    // proving the retry needs emulate_insn, not emulate.
    uc.uc_mcontext.pc = kCode;
    ok(!isa_compat::emulate(&uc),
       "emulate with the live stub word declines (needs emulate_insn)");
  }

  // ---- V2: isa_mem_load/isa_mem_store in the SIGILL handler ----
  // LDRAA/LDRAB and LDAPUR/STLUR go through isa_mem_load/store, which used
  // a bare memcpy guarded only by range_in_guest (bounds, not mapping):
  // an unmapped operand page inside the guest range faulted inside the
  // SIGILL handler and killed the process with no crash lines. The fix
  // reads/writes through copyin/copyout, so the access returns false and
  // the guest gets a reported illegal instruction instead. Each case runs
  // in a forked child: a decline _exit(3)s via the stubbed
  // trap::guest_crashed, a host fault _exit(1)s via child_on_fault, and
  // success _exit(0)s after the child's checks (exit 2 = the emulation
  // ran but produced the wrong result).
  {
    // ldraa x0, [x1] = 0xF8200420, stlur x0, [x1] = 0xD9000020
    // (assembler-verified with -march=armv8.4-a).
    auto dispatch = [](uint32_t insn, uint64_t x0, uint64_t x1) {
      ucontext_t uc{};
      uc.uc_mcontext.pc = kCode;
      uc.uc_mcontext.regs[0] = x0;
      uc.uc_mcontext.regs[1] = x1;
      siginfo_t si{};
      si.si_signo = SIGILL;
      si.si_code = ILL_ILLOPC;
      memcpy(reinterpret_cast<void*>(kCode), &insn, sizeof insn);
      idroid_signal_dispatch(SIGILL, &si, &uc);
      return uc;  // reached only when the emulation succeeded
    };
    int rc = run_in_child([&] {
      uint64_t want = 0x1122334455667788ull;
      memcpy(reinterpret_cast<void*>(kData), &want, sizeof want);
      ucontext_t uc = dispatch(0xF8200420, 0, kData);
      if (uc.uc_mcontext.regs[0] != want || uc.uc_mcontext.pc != kCode + 4) _exit(2);
    });
    ok(rc == 0, "sigill ldraa: mapped operand loads the value");
    rc = run_in_child([&] {
      dispatch(0xF8200420, 0, kUnmapped);
      _exit(2);  // reached only if the emulation wrongly succeeded
    });
    ok(rc == 3, "sigill ldraa: unmapped operand declines, no host fault");
    rc = run_in_child([&] {
      uint64_t want = 0xAABBCCDDEEFF0011ull;
      uint64_t zero = 0;
      memcpy(reinterpret_cast<void*>(kData), &zero, sizeof zero);
      ucontext_t uc = dispatch(0xD9000020, want, kData);
      uint64_t got = 0;
      memcpy(&got, reinterpret_cast<void*>(kData), sizeof got);
      if (got != want || uc.uc_mcontext.pc != kCode + 4) _exit(2);
    });
    ok(rc == 0, "sigill stlur: mapped operand stores the value");
    rc = run_in_child([&] {
      dispatch(0xD9000020, 0x1234, kUnmapped);
      _exit(2);  // reached only if the emulation wrongly succeeded
    });
    ok(rc == 3, "sigill stlur: unmapped operand declines, no host fault");
  }

  printf("%d passed, %d failed, %d skipped\n", g_passed, g_failed, g_skipped);
  return g_failed ? 1 : 0;
}
