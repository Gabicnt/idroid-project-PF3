// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the SIGSYS trap counters (gargalo #2): drives trap::dispatch
// with fake ucontexts (built for Android, run here under
// qemu-aarch64-static). It proves the per-number counting, the
// via_signal/fast split and the summary output; it says nothing about the
// real trap rate — that only comes from the boot log on the POCO F3.
//   scripts/test-trapcount-local.sh
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ucontext.h>

#include "../../kernel/log.h"
#include "../../kernel/signals.h"
#include "../../kernel/trap.h"

namespace idroid {
// Stubs for the parts of the kernel the test does not link.
bool g_probes_on = false;
void probe_tick() {}
ThreadHost* current_thread() { return nullptr; }
namespace proc {
void on_exit(int) {}
int linux_signal_to_darwin(int sig) { return sig; }
}  // namespace proc
}  // namespace idroid

namespace idroid::trap {
Sys bsd(Ctx&, int, const uint64_t*) { return Sys::ok(42); }
uint64_t mach(Ctx&, int, const uint64_t*) { return 77; }
}  // namespace idroid::trap

using namespace idroid::trap;

namespace {
int failures = 0;

void check(const char* what, bool ok) {
  printf("%-44s %s\n", what, ok ? "ok" : "FAIL");
  failures += !ok;
}

ucontext_t make_uc(uint64_t num, uint64_t x0 = 0) {
  ucontext_t uc{};
  uc.uc_mcontext.regs[16] = num;
  uc.uc_mcontext.regs[0] = x0;
  uc.uc_mcontext.pc = 0x180000000ull;
  return uc;
}
}  // namespace

int main() {
  // logf() writes to fd 1000 (kLogFd); without log_init() the summary below
  // would go nowhere.
  idroid::log_init();
  // via_signal arrivals: BSD 1, BSD 4 x2, Mach -25, platform, indirect BSD 6,
  // out-of-range BSD 9000, out-of-range Mach -500.
  ucontext_t uc = make_uc(1);
  dispatch(&uc, true);
  uc = make_uc(4);
  dispatch(&uc, true);
  uc = make_uc(4);
  dispatch(&uc, true);
  uc = make_uc(static_cast<uint64_t>(-25));
  dispatch(&uc, true);
  uc = make_uc(0x80000000ull);
  uc.uc_mcontext.regs[3] = 2;
  dispatch(&uc, true);
  uc = make_uc(0, 6);
  dispatch(&uc, true);
  uc = make_uc(9000);
  dispatch(&uc, true);
  uc = make_uc(static_cast<uint64_t>(-500));
  dispatch(&uc, true);
  // One fast-svc arrival: counts as fast, not as a trap.
  uc = make_uc(1);
  dispatch(&uc, false);

  check("trap total == 8", trap_total() == 8);
  check("fast total == 1", fast_total() == 1);
  check("bsd[1] == 1", trap_count_bsd(1) == 1);
  check("bsd[4] == 2", trap_count_bsd(4) == 2);
  check("bsd[6] == 1 (indirect)", trap_count_bsd(6) == 1);
  check("mach[25] == 1", trap_count_mach(25) == 1);
  check("platform == 1", trap_count_platform() == 1);
  check("other == 2", trap_count_other() == 2);
  check("bsd[9999] == 0 (out of range)", trap_count_bsd(9999) == 0);
  check("mach[999] == 0 (out of range)", trap_count_mach(999) == 0);

  printf("--- summary (must list 8 traps, top: write x2) ---\n");
  fflush(stdout);  // logf writes to fd 1000 unbuffered; keep the order readable
  log_syscall_counts();
  printf("--- end summary ---\n");
  printf(failures ? "FAILURES: %d\n" : "all ok\n", failures);
  return failures ? 1 : 0;
}
