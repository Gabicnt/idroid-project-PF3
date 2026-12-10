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
// (fjcv_stub_test.go); only word 35 (the return branch) depends on the
// addresses and is recomputed here for the real buffer.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <cstdlib>
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#include "isa_emulate.h"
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

void on_sigill(int sig, siginfo_t* si, void* ctx) {
  (void)sig;
  (void)si;
  auto* uc = static_cast<ucontext_t*>(ctx);
  uint32_t insn = 0;
  memcpy(&insn, reinterpret_cast<void*>(uc->uc_mcontext.pc), 4);
  IsaRegs regs;
  idroid::isa_regs_from_ucontext(uc, &regs);
  static const IsaMem mem{jit_mem_load, jit_mem_store};
  if (getenv("ISA_JIT_DEBUG"))
    fprintf(stderr, "SIGILL at %llx insn %08x (emulated=%ld)\n",
            (unsigned long long)uc->uc_mcontext.pc, insn, g_emulated);
  if (!idroid::isa_emulate_sigill(insn, &regs, &mem)) {
    signal(SIGILL, SIG_DFL);
    raise(SIGILL);
    _exit(1);
  }
  ++g_emulated;
  idroid::isa_regs_to_ucontext(&regs, uc);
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
// fjcvtzs w18, d19 (scratches x16, x17, x15, x14); word 47 is recomputed for the
// real addresses. Layout: site at word 0 (`b stub`), return code at word 1,
// stub at word 64.
const uint32_t kStubGolden[56] = {
    0xA9BF47F0, 0xA9BF3BEF, 0x9E660270, 0xD374FA11, 0xF11FFE3F, 0x54000560,
    0xB4000551, 0xD10FFE31, 0xF100023F, 0x540004EB, 0xF101523F, 0x540004AA,
    0xD340CE0F, 0xEA10021F, 0x9A9F57F0, 0xB24C01EF, 0xF100D23F, 0x5400022C,
    0xF100823F, 0x5400042A, 0xCB1103F1, 0x9100D231, 0xD280002E, 0x9AD121CE,
    0xD10005CE, 0xEA0E01FF, 0x9A9F17EE, 0x9AD125EF, 0xF100563F, 0x54000121,
    0xF24079FF, 0x9A9F01CE, 0x8A1001CE, 0x14000005, 0xD280000E, 0xD100D231,
    0x9AD121EF, 0x14000001, 0xB4000090, 0x2A0F03F2, 0x4B1203F2, 0x14000002,
    0x2A0F03F2, 0xD36285CE, 0xD51B420E, 0xA8C13BEF, 0xA8C147F0, 0x17FFFBD2,
    0xF100021F, 0x9A9F17EE, 0x52800012, 0x17FFFFF8, 0xD280000E, 0xCB1103F1,
    0x9100D231, 0x17FFFFE4,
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
  uint32_t stub_words[56];
  memcpy(stub_words, kStubGolden, sizeof stub_words);
  stub_words[47] = branch(stub + 47 * 4, ret);
  emit(stub_words, 56, 64);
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
  g_code = static_cast<uint8_t*>(mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (g_code == MAP_FAILED) {
    perror("mmap");
    return 1;
  }
  test_pac_jit();
  test_fjcvtzs_jit();
  test_ldraa_jit();
  test_branch_auth_jit();
  test_ldapur_jit();
  test_fjcv_stub_jit();
  printf("isa_jit_test: %d passed, %d failed (SIGILL emulations: %ld)\n", g_passed, g_failed,
         g_emulated);
  if (!getenv("ISA_JIT_NOFAULT") && g_emulated == 0) {
    printf("FAILED  no SIGILL was emulated: run under qemu -cpu cortex-a76\n");
    return 1;
  }
  return g_failed == 0 ? 0 : 1;
}
