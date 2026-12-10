// SPDX-License-Identifier: GPL-3.0-or-later

// JIT execution test of the SIGILL fallback (Passo 4) and the fjcvtzs stub
// (Passo 3). Builds ARM64 code at run time into an RWX buffer — the way
// JavaScriptCore's JIT emits PAC — and executes it on a CPU without
// PAuth/JSCVT (run under qemu-aarch64-static -cpu cortex-a76, the stand-in
// for the Kryo 585). Every faulting instruction must be emulated by the
// handler below (the same glue as kernel/signals.cpp: isa_regs_from_ucontext
// + isa_emulate_sigill + isa_regs_to_ucontext) and execution must continue
// with the correct result.
//
//   scripts/test-isa-jit.sh   (cross-builds, runs under qemu cortex-a76)
//
// Also run under qemu -cpu max as a control (ISA_JIT_NOFAULT=1): the
// hardware executes the instructions directly and the results must be
// identical, with no emulation — except pacga, which is expected to differ:
// the real PACGA is keyed (always enabled) and produces a real PAC, while
// the emulator deliberately produces the deterministic (low32 eor) << 32
// value (the static rewrite leaves PACGA in place for the fallback).
// authenticate instructions (autia, ldraa, blraa, retaa) still fault when
// the pointer was never signed — qemu raises SIGILL on PAC auth failure —
// and the handler emulates those too, so the control run exercises the
// fallback on both CPUs. (In the NDK-built binary under max, pacia behaves
// as keys-off — the sign is a NOP — while autia faults on the unsigned
// pointer; a qemu/Bionic key-setup quirk, not something the Kryo, which has
// no PAuth at all, can hit.)
//
// The fjcvtzs stub words are the golden words of tools/fwprep/fjcv_stub.go
// (fjcv_stub_test.go); only word 57 (the return branch) depends on the
// addresses and is recomputed here for the real buffer.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <cstdlib>
#include <initializer_list>
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#include "isa_emulate.h"
#include "isa_patch.h"
#include "isa_ucontext.h"

namespace {

using idroid::IsaMem;
using idroid::IsaRegs;

long g_emulated = 0;

bool jit_mem_load(uint64_t addr, unsigned size, uint64_t* out) {
  uint64_t v = 0;
  memcpy(&v, reinterpret_cast<void*>(addr), size);
  *out = v;
  return true;
}
bool jit_mem_store(uint64_t addr, unsigned size, uint64_t value) {
  memcpy(reinterpret_cast<void*>(addr), &value, size);
  return true;
}

void on_crash(int sig, siginfo_t* si, void* ctx) {
  auto* uc = static_cast<ucontext_t*>(ctx);
  uint64_t pc = uc->uc_mcontext.pc;
  fprintf(stderr, "CRASH signal %d at pc %llx addr %llx\n", sig,
          (unsigned long long)pc, (unsigned long long)si->si_addr);
  fprintf(stderr, "  x0=%llx x1=%llx x2=%llx x3=%llx\n",
          (unsigned long long)uc->uc_mcontext.regs[0],
          (unsigned long long)uc->uc_mcontext.regs[1],
          (unsigned long long)uc->uc_mcontext.regs[2],
          (unsigned long long)uc->uc_mcontext.regs[3]);
  fprintf(stderr, "  x4=%llx x5=%llx x16=%llx sp=%llx\n",
          (unsigned long long)uc->uc_mcontext.regs[4],
          (unsigned long long)uc->uc_mcontext.regs[5],
          (unsigned long long)uc->uc_mcontext.regs[16],
          (unsigned long long)uc->uc_mcontext.sp);
  uint32_t words[8];
  memcpy(words, reinterpret_cast<void*>(pc & ~0x1FULL), sizeof words);
  for (int i = 0; i < 8; ++i)
    fprintf(stderr, "  code[%d] %08x%s\n", i, words[i],
            ((pc & ~0x1FULL) + (uint64_t)i * 4 == pc) ? "  <-- pc" : "");
  signal(sig, SIG_DFL);
  raise(sig);
  _exit(1);
}

void on_sigill(int sig, siginfo_t* si, void* ctx) {
  (void)sig;
  (void)si;
  auto* uc = static_cast<ucontext_t*>(ctx);
  uint64_t pc = uc->uc_mcontext.pc;
  uint32_t insn = 0;
  memcpy(&insn, reinterpret_cast<void*>(pc), 4);
  IsaRegs regs;
  idroid::isa_regs_from_ucontext(uc, &regs);
  static const IsaMem mem{jit_mem_load, jit_mem_store};
  if (getenv("ISA_JIT_DEBUG"))
    fprintf(stderr, "SIGILL at %llx insn %08x (emulated=%ld)\n",
            (unsigned long long)uc->uc_mcontext.pc, insn, g_emulated);
  if (!idroid::isa_emulate_sigill(insn, &regs, &mem)) {
    idroid::isa_patch_count(pc, insn, false);
    signal(SIGILL, SIG_DFL);
    raise(SIGILL);
    _exit(1);
  }
  ++g_emulated;
  idroid::isa_patch_count(pc, insn, true);
  idroid::isa_regs_to_ucontext(&regs, uc);
  // Patch-on-first-trap, as kernel/signals.cpp does: the next run takes
  // the patch (1:1 rewrite or stub) instead of faulting again.
  idroid::isa_patch_site(pc, insn);
}

int g_passed = 0;
int g_failed = 0;
void ok(bool cond, const char* name) {
  if (cond) {
    ++g_passed;
    printf("ok      %s\n", name);
  } else {
    ++g_failed;
    printf("FAILED  %s\n", name);
  }
  fflush(stdout);
}

uint32_t branch(uint64_t from, uint64_t to) {
  return 0x14000000 | static_cast<uint32_t>(((to - from) >> 2) & 0x3FFFFFF);
}

// One RWX page of JIT code; code words are written by the cases below.
uint8_t* g_code = nullptr;

void emit(uint32_t* words, size_t n, size_t off_words = 0) {
  // The patcher leaves a patched page RX; a JIT flips its pages writable
  // before writing new code, so do the same here.
  mprotect(g_code, 4096, PROT_READ | PROT_WRITE | PROT_EXEC);
  memcpy(g_code + off_words * 4, words, n * 4);
  __builtin___clear_cache(reinterpret_cast<char*>(g_code),
                         reinterpret_cast<char*>(g_code) + 4096);
}

using JitFn = void (*)(void*);

struct PacArgs {
  uint64_t in_ptr, in_mod, out;
};

void test_pac_jit() {
  fprintf(stderr, "-- test_pac_jit (emulated=%ld)\n", g_emulated);
  // pacia/autia/xpaci in JIT code. x0 = &args. (pacga gets its own
  // function below: it writes x1, so it cannot share this one.)
  uint32_t code_pac[] = {
      0xF9400001,  // ldr x1, [x0]
      0xF9400402,  // ldr x2, [x0, #8]
      0xDAC10021,  // pacia x1, x2
      0xDAC11021,  // autia x1, x2
      0xDAC143E1,  // xpaci x1
      0xF9000801,  // str x1, [x0, #16]
      0xD65F03C0,  // ret
  };
  emit(code_pac, sizeof code_pac / 4);
  PacArgs a{0x0000AAAAAAAAAAA0ULL, 0x0000123456789ABCULL, 0};
  reinterpret_cast<JitFn>(g_code)(&a);
  ok(a.out == a.in_ptr, "jit pacia/autia/xpaci: pointer unchanged");

  uint32_t code_ga[] = {
      0xF9400001,  // ldr x1, [x0]
      0xF9400402,  // ldr x2, [x0, #8]
      0x9AC23021,  // pacga x1, x1, x2
      0xF9000801,  // str x1, [x0, #16]
      0xD65F03C0,  // ret
  };
  emit(code_ga, sizeof code_ga / 4);
  PacArgs b{0x1111111111111111ULL, 0x2222222222222222ULL, 0};
  reinterpret_cast<JitFn>(g_code)(&b);
  ok(b.out == 0x3333333300000000ULL, "jit pacga: exact form (low32 eor) << 32");
}

struct FjcvArgs {
  double in;
  int32_t out;
};

void test_fjcvtzs_jit() {
  fprintf(stderr, "-- test_fjcvtzs_jit (emulated=%ld)\n", g_emulated);
  uint32_t code[] = {
      0xFD400000,  // ldr d0, [x0]
      0x1E7E0001,  // fjcvtzs w1, d0
      0xB9000801,  // str w1, [x0, #8]
      0xD65F03C0,  // ret
  };
  emit(code, sizeof code / 4);
  auto run = [](double x) {
    FjcvArgs a{x, 0x77777777};
    reinterpret_cast<JitFn>(g_code)(&a);
    return a.out;
  };
  ok(run(1.5) == 1, "jit fjcvtzs: 1.5 -> 1");
  ok(run(-1.5) == -1, "jit fjcvtzs: -1.5 -> -1");
  ok(run(NAN) == 0, "jit fjcvtzs: NaN -> 0");
  ok(run(INFINITY) == 0, "jit fjcvtzs: +Inf -> 0");
  ok(run(4294967297.0) == 1, "jit fjcvtzs: 2^32+1 -> 1");
  ok(run(-2147483649.0) == 2147483647, "jit fjcvtzs: -2^31-1 -> 2^31-1");
  ok(run(2147483648.0) == -2147483648, "jit fjcvtzs: 2^31 -> -2^31");
  ok(run(0.5) == 0, "jit fjcvtzs: 0.5 -> 0");
  ok(run(-0.0) == 0, "jit fjcvtzs: -0.0 -> 0");
  // Fast-path boundary vectors (fast-paths.md §2.1): the site above is
  // followed by a str and a ret, so the gate allows the fast entry — after
  // the first run every value below goes through the 4-word fast entry
  // (in-range) or the slow body (out of range), never the emulator.
  auto from_bits = [](uint64_t bits) {
    double d;
    memcpy(&d, &bits, 8);
    return d;
  };
  ok(run(2147483647.0) == 2147483647, "jit fjcvtzs fast: 2^31-1 -> 2^31-1");
  ok(run(-2147483648.0) == -2147483648, "jit fjcvtzs fast: -2^31 -> -2^31");
  ok(run(4294967296.0) == 0, "jit fjcvtzs fast: 2^32 -> 0");
  ok(run(-INFINITY) == 0, "jit fjcvtzs fast: -Inf -> 0");
  ok(run(from_bits(0x7FF8000000000001ULL)) == 0, "jit fjcvtzs fast: NaN payload -> 0");
  ok(run(from_bits(0x0000000000000001ULL)) == 0, "jit fjcvtzs fast: min subnormal -> 0");
  ok(run(2147483647.5) == 2147483647, "jit fjcvtzs fast: 2147483647.5 -> 2147483647");
  ok(run(-2147483647.5) == -2147483647, "jit fjcvtzs fast: -2147483647.5 -> -2147483647");
}

// The NZCV gate, end to end: fjcvtzs followed by a CSEL (the JSC idiom
// from the audit, 582 sites) must get the PLAIN stub (correct NZCV), or
// the CSEL would pick wrong for fractional inputs. The CSEL here takes
// the converted value when the conversion was NOT exact (Z=0) and 0
// when it was exact (Z=1).
void test_fjcv_gate_jit() {
  fprintf(stderr, "-- test_fjcv_gate_jit (emulated=%ld)\n", g_emulated);
  uint32_t code[] = {
      0xFD400000,  // ldr d0, [x0]
      0x1E7E0001,  // fjcvtzs w1, d0
      0x1A9F1022,  // csel w2, w1, wzr, ne
      0xB9000802,  // str w2, [x0, #8]
      0xD65F03C0,  // ret
  };
  emit(code, sizeof code / 4);
  auto run = [](double x) {
    FjcvArgs a{x, 0x77777777};
    reinterpret_cast<JitFn>(g_code)(&a);
    return a.out;
  };
  // 1.5: not exact (Z=0) -> csel takes w1 = 1.
  ok(run(1.5) == 1, "jit fjcv gate: 1.5 inexact -> csel takes converted 1");
  // 2.0: exact (Z=1) -> csel takes wzr = 0.
  ok(run(2.0) == 0, "jit fjcv gate: 2.0 exact -> csel takes 0");
  // -1.5: not exact -> -1. 0.0: exact -> 0.
  ok(run(-1.5) == -1, "jit fjcv gate: -1.5 inexact -> csel takes converted -1");
  ok(run(0.0) == 0, "jit fjcv gate: 0.0 exact -> csel takes 0");
  // Run again: the site must still give the same answers (the plain stub
  // sets NZCV correctly on every execution, fast entry or not).
  ok(run(1.5) == 1, "jit fjcv gate: 1.5 again -> 1");
  ok(run(2.0) == 0, "jit fjcv gate: 2.0 again -> 0");
}

// The FPSR the stub accumulates (melhor-dos-dois §2b), end to end: the
// site is followed by a CSEL, so the NZCV gate forces the PLAIN stub —
// the fast entry's hardware FCVTZS would set the FPSR bits itself and
// mask a bug in the slow body. FPSR is captured by the JIT code itself
// (mrs fpsr right after the conversion), so nothing between the stub and
// the read can touch it. Each vector runs twice: the first run patches
// the site (emulated, no FPSR), the second runs the stub and is measured.
struct FjcvFpsrArgs {
  double in;        // 0
  int32_t out;      // 8
  int32_t out_csel; // 12
  uint32_t fpsr;    // 16
};

void test_fjcvtzs_fpsr_jit() {
  fprintf(stderr, "-- test_fjcvtzs_fpsr_jit (emulated=%ld)\n", g_emulated);
  // A fresh site (offset 64 words in): the gate test's site is at the
  // page start and already patched.
  uint32_t code[] = {
      0xFD400000,  // ldr d0, [x0]
      0x1E7E0001,  // fjcvtzs w1, d0
      0x1A9F1022,  // csel w2, w1, wzr, ne (NZCV consumer -> plain stub)
      0xB9000801,  // str w1, [x0, #8]
      0xB9000C02,  // str w2, [x0, #12]
      0xD53B4421,  // mrs x1, fpsr
      0xB9001001,  // str w1, [x0, #16]
      0xD65F03C0,  // ret
  };
  emit(code, sizeof code / 4, 64);
  auto jit = reinterpret_cast<JitFn>(g_code + 64 * 4);
  auto run = [&](uint64_t bits, bool fz) {
    FjcvFpsrArgs a{};
    memcpy(&a.in, &bits, 8);
    uint64_t fpcr = 0;
    asm volatile("mrs %0, fpcr" : "=r"(fpcr));
    if (fz) asm volatile("msr fpcr, %0" : : "r"(fpcr | (1ull << 24)));
    asm volatile("msr fpsr, xzr");
    jit(&a);  // first run: emulates (or stub) and patches the site
    asm volatile("msr fpsr, xzr");
    jit(&a);  // second run: the plain stub; FPSR is measured here
    if (fz) asm volatile("msr fpcr, %0" : : "r"(fpcr));
    return a;
  };
  struct Vec {
    uint64_t bits;
    int32_t want;
    int exact;    // Z: 1 iff exact
    uint32_t fpsr;  // (fpsr & 0x9f): Invalid 0x01, Inexact 0x10, InputDenormal 0x80
    bool fz;
    const char* name;
  };
  for (const Vec& v : {
           Vec{0x4045000000000000ULL, 42, 1, 0x00, false, "42.0 exact"},
           Vec{0xC045C00000000000ULL, -43, 0, 0x10, false, "-43.5 inexact"},
           Vec{0x8000000000000000ULL, 0, 0, 0x00, false, "-0.0"},
           Vec{0x41F0000000300000ULL, 3, 0, 0x01, false, "wraps past 2^32"},
           Vec{0x7FF8000000000000ULL, 0, 0, 0x01, false, "NaN"},
           Vec{0x41E0000000000000ULL, INT32_MIN, 0, 0x01, false, "+2^31 (e==31 Invalid)"},
           Vec{0xC1E0000000000000ULL, INT32_MIN, 1, 0x00, false, "-2^31 exact"},
           Vec{0x0000000000000001ULL, 0, 0, 0x10, false, "min subnormal"},
           Vec{0x0000000000000001ULL, 0, 0, 0x80, true, "min subnormal, FPCR.FZ"},
           Vec{0x0000000000000000ULL, 0, 1, 0x00, false, "+0.0 exact"},
       }) {
    FjcvFpsrArgs a = run(v.bits, v.fz);
    char name[128];
    snprintf(name, sizeof name, "jit fjcvtzs fpsr: %s value", v.name);
    ok(a.out == v.want, name);
    snprintf(name, sizeof name, "jit fjcvtzs fpsr: %s fpsr %#x", v.name, v.fpsr);
    ok((a.fpsr & 0x9f) == v.fpsr, name);
    snprintf(name, sizeof name, "jit fjcvtzs fpsr: %s csel (NZCV)", v.name);
    ok(a.out_csel == (v.exact ? 0 : v.want), name);
  }
}

struct LdArgs {
  uint64_t* cell;
  uint64_t out;
};

void test_ldraa_jit() {
  fprintf(stderr, "-- test_ldraa_jit (emulated=%ld)\n", g_emulated);
  uint32_t code[] = {
      0xF9400001,  // ldr x1, [x0]
      0xF8201422,  // ldraa x2, [x1, #8]
      0xF9000402,  // str x2, [x0, #8]
      0xD65F03C0,  // ret
  };
  emit(code, sizeof code / 4);
  uint64_t cell[2] = {0x1111111111111111ULL, 0xDEADBEEFCAFEBABEULL};
  LdArgs a{cell, 0};
  reinterpret_cast<JitFn>(g_code)(&a);
  ok(a.out == 0xDEADBEEFCAFEBABEULL, "jit ldraa: loads the plain pointer");
}

void test_patch_jit() {
  fprintf(stderr, "-- test_patch_jit (emulated=%ld)\n", g_emulated);
  // Three faulting sites in one function, called 10 times. Each site must
  // fault exactly once (patched on the first trap) and the results must be
  // identical every time. This is the patch-on-first-trap contract from
  // research/jit-sigill-plano.md, exercised under real execution.
  struct PatchArgs {
    uint64_t in_ptr;   // 0
    uint64_t in_mod;   // 8
    uint64_t base;     // 16
    uint64_t out_ga;   // 24
    uint64_t out_ld;   // 32
    double in_d;       // 40
    int32_t out_fj;    // 48
    // alignas(8): the ldapur site loads 8 bytes from base+8 with LDAR,
    // which faults on a misaligned address (like real ldapur). Without
    // this, buf lands at 52 (uint8_t needs no padding) and base+8 is
    // 4-byte aligned — the emulator's memcpy hides it, the stub faults.
    alignas(8) uint8_t buf[16];  // 56
  };
  PatchArgs a{};
  a.in_ptr = 0x1111111111111111ULL;
  a.in_mod = 0x2222222222222222ULL;
  a.base = reinterpret_cast<uint64_t>(&a.buf);
  memcpy(&a.buf[8], "\x11\x00\xFF\xEE\xDD\xCC\xBB\xAA", 8);
  a.in_d = 1.5;

  uint32_t code[] = {
      0xF9400001,  // ldr x1, [x0]
      0xF9400402,  // ldr x2, [x0, #8]
      0x9AC23021,  // pacga x1, x1, x2    (site 1)
      0xF9000C01,  // str x1, [x0, #24]
      0xF9400803,  // ldr x3, [x0, #16]
      0xD9408064,  // ldapur x4, [x3, #8] (site 2)
      0xF9001004,  // str x4, [x0, #32]
      0xFD401405,  // ldr d5, [x0, #40]
      0x1E7E00A6,  // fjcvtzs w6, d5      (site 3)
      0xB9003006,  // str w6, [x0, #48]
      0xD65F03C0,  // ret
  };
  emit(code, sizeof code / 4);

  auto run = [](void* arg) { reinterpret_cast<JitFn>(g_code)(arg); };
  long before = g_emulated;
  for (int i = 0; i < 10; ++i) {
    a.out_ga = 0;
    a.out_ld = 0;
    a.out_fj = 0;
    run(reinterpret_cast<void*>(&a));
    ok(a.out_ga == 0x3333333300000000ULL, "patch_jit: pacga exact");
    ok(a.out_ld == 0xAABBCCDDEEFF0011ULL, "patch_jit: ldapur value");
    ok(a.out_fj == 1, "patch_jit: fjcvtzs value");
  }
  // 3 sites, 10 runs: exactly 3 emulations (one per site, first run only).
  ok(g_emulated - before == 3, "patch_jit: exactly 3 emulations in 10 runs");
  // All three sites are now branches (stub form): pacga, ldapur-imm and
  // fjcvtzs all patch to a B, never to a 1:1 rewrite.
  auto* code_words = reinterpret_cast<uint32_t*>(g_code);
  for (size_t w : {2, 5, 8}) {
    uint32_t word = code_words[w];
    ok((word & 0x7C000000) == 0x14000000, "patch_jit: site patched to B");
  }
}

void test_branch_auth_jit() {
  fprintf(stderr, "-- test_branch_auth_jit (emulated=%ld)\n", g_emulated);
  // blraa to a target that returns via retaa; the target sets x0 = 7.
  // The blraa overwrites LR, so the entry saves the C caller's return
  // address on the stack first (without that, the final `ret` jumps to
  // the blraa's return address — itself — and spins forever).
  //   0: str x30, [sp, #-16]!
  //   1: blraa x0, x1
  //   2: ldr x30, [sp], #16
  //   3: ret
  //   4: mov x0, #7
  //   5: retaa
  uint32_t code[] = {
      0xF81F0FFE,  // str x30, [sp, #-16]!
      0xD73F0801,  // blraa x0, x1
      0xF84107FE,  // ldr x30, [sp], #16
      0xD65F03C0,  // ret
      0xD28000E0,  // mov x0, #7
      0xD65F0BFF,  // retaa
  };
  emit(code, sizeof code / 4);
  uint64_t target = reinterpret_cast<uint64_t>(g_code) + 16;
  uint64_t got = 0;
  // Call with x0 = target, x1 = modifier (the JIT function's own x0/x1).
  // Use a tiny wrapper: the JIT function expects (target, modifier) in x0,x1.
  using Fn2 = uint64_t (*)(uint64_t, uint64_t);
  got = reinterpret_cast<Fn2>(g_code)(target, 0x1234);
  ok(got == 7, "jit blraa + retaa: call and return through auth branches");
}

struct LdapurArgs {
  uint64_t base;   // points to buf[16]
  uint32_t out_h;  // ldapurh result
  uint32_t out_b;  // ldapurb result
  uint64_t out_x;  // ldapur result
  uint32_t out_b2; // stlurb/ldapurb round-trip result
  uint64_t out_sw; // ldapursw result (sign-extended)
  uint8_t buf[16];
};

void test_ldapur_jit() {
  fprintf(stderr, "-- test_ldapur_jit (emulated=%ld)\n", g_emulated);
  // Words assembled with the NDK (-march=armv8.4-a+rcpc) and verified by
  // objdump; every LDAPUR/STLUR here faults on cortex-a76 and is emulated.
  uint32_t code[] = {
      0xF9400001,  // ldr x1, [x0]
      0x59402022,  // ldapurh w2, [x1, #2]
      0xB9000802,  // str w2, [x0, #8]
      0x19401023,  // ldapurb w3, [x1, #1]
      0xB9000C03,  // str w3, [x0, #12]
      0xD9408024,  // ldapur x4, [x1, #8]
      0xF9000804,  // str x4, [x0, #16]
      0x19005022,  // stlurb w2, [x1, #5]
      0x19405025,  // ldapurb w5, [x1, #5]
      0xB9001805,  // str w5, [x0, #24]
      0x9980C026,  // ldapursw x6, [x1, #12]
      0xF9001006,  // str x6, [x0, #32]
      0xD65F03C0,  // ret
  };
  emit(code, sizeof code / 4);
  LdapurArgs a{};
  a.base = reinterpret_cast<uint64_t>(a.buf);
  uint64_t v = 0x1122334455667788ULL;
  memcpy(a.buf, &v, 8);
  v = 0x80000000AABBCCDDULL;
  memcpy(a.buf + 8, &v, 8);
  reinterpret_cast<JitFn>(g_code)(&a);
  ok(a.out_h == 0x5566, "jit ldapurh: halfword at buf+2");
  ok(a.out_b == 0x77, "jit ldapurb: byte at buf+1");
  ok(a.out_x == 0x80000000AABBCCDDULL, "jit ldapur: 8 bytes at buf+8");
  ok(a.out_b2 == 0x66, "jit stlurb + ldapurb: round-trip low byte of w2");
  ok(a.out_sw == 0xFFFFFFFF80000000ULL, "jit ldapursw: word at buf+12, sign-extended");
}

// The fjcvtzs stub, exactly as tools/fwprep/fjcv_stub.go emits it for
// fjcvtzs w18, d19 (scratches x16, x17, x15, x14); word 57 is recomputed for the
// real addresses. Layout: site at word 0 (`b stub`), return code at word 1,
// stub at word 64.
const uint32_t kStubGolden[85] = {
    0xA9BF47F0, 0xA9BF3BEF, 0x9E660270, 0xD374FA11, 0xF11FFE3F, 0x54000800,
    0xB4000831, 0xD10FFE31, 0xF100023F, 0x540008EB, 0xF101523F, 0x5400074A,
    0xD340CE0F, 0xEA10021F, 0x9A9F57F0, 0xB24C01EF, 0xF100D23F, 0x540002EC,
    0xF100823F, 0x5400056A, 0xCB1103F1, 0x9100D231, 0xD280002E, 0x9AD121CE,
    0xD10005CE, 0xEA0E01FF, 0x9A9F17EE, 0x9AD125EF, 0xF100563F, 0x540006A1,
    0xF24079FF, 0x9A9F01CE, 0x8A1001CE, 0xD2800031, 0x54000161, 0xB4000150,
    0xD2800211, 0xB400010E, 0xD2800011, 0x14000006, 0xD280000E, 0xD100D231,
    0x9AD121EF, 0xD2800031, 0x14000001, 0xB4000090, 0x2A0F03F2, 0x4B1203F2,
    0x14000002, 0x2A0F03F2, 0xD36285CE, 0xD51B420E, 0xD53B442E, 0xAA1101CE,
    0xD51B442E, 0xA8C13BEF, 0xA8C147F0, 0x17FFFBC8, 0xF100021F, 0x9A9F17EE,
    0x52800012, 0x17FFFFF5, 0xD280000E, 0xCB1103F1, 0x9100D231, 0x14000001,
    0x9AD125EF, 0xD2800031, 0x17FFFFE9, 0xD2800031, 0x17FFFFF4, 0xD340CE0F,
    0xB4FFFE4F, 0xD53B440F, 0xD35861EF, 0xEA0F01FF, 0xD2801011, 0xD280020F,
    0x9A8F1231, 0x17FFFFEB, 0xD2800211, 0x17FFFFE9, 0xD2800211, 0xCB0E1231,
    0x17FFFFD9,
};

struct StubArgs {
  double in;
  int32_t out;
  uint64_t nzcv_before, nzcv_after;
  uint64_t x16_after, x17_after, x15_after;
  uint64_t s16, s17, s15;
  uint64_t x14_after, s14;
};

void test_fjcv_stub_jit() {
  fprintf(stderr, "-- test_fjcv_stub_jit (emulated=%ld)\n", g_emulated);
  uint64_t base = reinterpret_cast<uint64_t>(g_code);
  uint64_t site = base, stub = base + 64 * 4, ret = base + 4;
  uint32_t stub_words[85];
  memcpy(stub_words, kStubGolden, sizeof stub_words);
  stub_words[57] = branch(stub + 57 * 4, ret);
  emit(stub_words, 85, 64);
  // Site: `b stub`; return path: store w18, save NZCV and the scratches.
  uint32_t code[] = {
      branch(site, stub),  // 0: b stub
      0xB9000812,          // 1: str w18, [x0, #8]   (out)
      0xD53B4206,          // 2: mrs x6, nzcv
      0xF9000C06,          // 3: str x6, [x0, #24]  (nzcv_after)
      0xF9001010,          // 4: str x16, [x0, #32]
      0xF9001411,          // 5: str x17, [x0, #40]
      0xF900180F,          // 6: str x15, [x0, #48]
      0xF900280E,          // 7: str x14, [x0, #80]  (x14_after)
      0xD65F03C0,          // 8: ret
  };
  emit(code, sizeof code / sizeof code[0], 0);  // words 0..8
  // The entry (words 8..): load d19, the sentinels, set a known NZCV, then
  // branch to the site at word 0. The JIT function starts at word 8.
  //  12: cmp x0, #0 sets NZCV to N=0 Z=0 C=1 V=0 (x0 is a valid pointer).
  uint32_t entry_words[] = {
      0xFD400013,  // 9:  ldr d19, [x0]
      0xF9401C10,  // 10: ldr x16, [x0, #56]
      0xF9402011,  // 11: ldr x17, [x0, #64]
      0xF940240F,  // 12: ldr x15, [x0, #72]
      0xF9402C0E,  // 13: ldr x14, [x0, #88]
      0xF100001F,  // 14: cmp x0, #0
      0xD53B4205,  // 15: mrs x5, nzcv
      0xF9000805,  // 16: str x5, [x0, #16] (nzcv_before)
      branch(base + 17 * 4, site),  // 17: b site
  };
  emit(entry_words, sizeof entry_words / 4, 9);

  auto run = [&](double x) {
    StubArgs a{};
    a.in = x;
    a.s16 = 0x1111111111111111ULL;
    a.s17 = 0x2222222222222222ULL;
    a.s15 = 0x3333333333333333ULL;
    a.s14 = 0x4444444444444444ULL;
    reinterpret_cast<JitFn>(g_code + 9 * 4)(&a);
    return a;
  };
  // NZCV: the entry sets it to 0x20000000 (cmp x0, #0: C=1); the stub must
  // deliver 0::z::00 like the hardware (Z iff the conversion is exact).
  auto check = [&](double x, int32_t want_out, uint64_t want_nzcv, const char* what) {
    StubArgs a = run(x);
    char buf[160];
    snprintf(buf, sizeof buf, "jit fjcvtzs stub: %s -> %d", what, want_out);
    ok(a.out == want_out, buf);
    snprintf(buf, sizeof buf, "jit fjcvtzs stub: %s NZCV == %#llx", what,
             (unsigned long long)want_nzcv);
    ok(a.nzcv_after == want_nzcv, buf);
    return a;
  };
  StubArgs a = check(1.5, 1, 0, "1.5");
  ok(a.x16_after == 0x1111111111111111ULL && a.x17_after == 0x2222222222222222ULL &&
         a.x15_after == 0x3333333333333333ULL && a.x14_after == 0x4444444444444444ULL,
     "jit fjcvtzs stub: scratch registers preserved");
  check(2.0, 2, 0x40000000, "2.0");
  check(0.0, 0, 0x40000000, "+0.0");
  check(-0.0, 0, 0, "-0.0");
  check(NAN, 0, 0, "NaN");
  check(INFINITY, 0, 0, "+Inf");
  check(2147483647.0, 2147483647, 0x40000000, "2^31-1");
  check(-2147483648.0, -2147483648, 0x40000000, "-2^31");
  check(2147483648.0, -2147483648, 0, "2^31");
  check(4294967297.0, 1, 0, "2^32+1");
  check(-2147483649.0, 2147483647, 0, "-2^31-1");
  check(9007199254740992.0, 0, 0, "2^53");
}

}  // namespace

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  struct sigaction sa{};
  sa.sa_sigaction = on_sigill;
  sa.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigemptyset(&sa.sa_mask);
  if (sigaction(SIGILL, &sa, nullptr) != 0) {
    perror("sigaction");
    return 1;
  }
  // Crash dump for a fault inside a patched stub: print the faulting pc
  // and the words around it instead of dying silently.
  struct sigaction crash{};
  crash.sa_sigaction = on_crash;
  crash.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigemptyset(&crash.sa_mask);
  sigaction(SIGBUS, &crash, nullptr);
  sigaction(SIGSEGV, &crash, nullptr);
  g_code = static_cast<uint8_t*>(mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (g_code == MAP_FAILED) {
    perror("mmap");
    return 1;
  }
  test_pac_jit();
  test_fjcvtzs_jit();
  test_fjcv_gate_jit();
  test_fjcvtzs_fpsr_jit();
  test_ldraa_jit();
  test_branch_auth_jit();
  test_ldapur_jit();
  test_fjcv_stub_jit();
  // The patch contract (1 trap per site) only exists where the sites
  // fault; under -cpu max they run natively, so the test is meaningless
  // there (it would fail on pacga's hardware key and on zero patches).
  if (!getenv("ISA_JIT_NOFAULT")) test_patch_jit();
  printf("isa_jit_test: %d passed, %d failed (SIGILL emulations: %ld)\n", g_passed, g_failed,
         g_emulated);
  if (!getenv("ISA_JIT_NOFAULT") && g_emulated == 0) {
    printf("FAILED  no SIGILL was emulated: run under qemu -cpu cortex-a76\n");
    return 1;
  }
  return g_failed == 0 ? 0 : 1;
}
