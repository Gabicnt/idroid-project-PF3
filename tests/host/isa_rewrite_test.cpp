// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the ARMv8.3 -> ARMv8.2 instruction rewrite (Fase 2, ISA team).
// Feeds known ARM64 encodings into the rewriter and checks the output word.
//
//   scripts/test-isa-rewrite.sh   (builds with the host C++ compiler, runs here)
//
// Runs on the host (x86_64): no phone, no NDK, no firmware needed. The ISA
// team defines the cases; this file holds the vectors that are already known
// from fw/isa_census.py's table and the Fase 1 report's section 4.2.
//
// Every input word was produced by the real assembler
// (aarch64-linux-gnu-as -march=armv8.3-a, GNU as 2.42) and every expected
// output word was checked against the same assembler's output for the target
// mnemonic (see the comments). The rewriter under test is the reference in
// isa_rewrite_ref.h until the ISA team's production rewriter lands in
// tools/fwprep; the vectors are the contract either way.
//
// Exit code: 0 when every case passes, 1 otherwise. Prints one line per
// case (ok/FAILED) and a summary.

#include <cstdint>
#include <cstdio>

#include "isa_rewrite_ref.h"

namespace {

using idroid::IsaRewrite;
using idroid::isa_rewrite_word;

int g_passed = 0;
int g_failed = 0;

const char* status_name(IsaRewrite s) {
  switch (s) {
    case IsaRewrite::kUnchanged: return "unchanged";
    case IsaRewrite::kRewritten: return "rewritten";
    case IsaRewrite::kNeedsStub: return "needs-stub";
  }
  return "?";
}

// One case: `in` must rewrite to `want` with status `want_status`.
// want is ignored for kNeedsStub (there is no single output word).
void check(const char* name, uint32_t in, IsaRewrite want_status,
           uint32_t want) {
  uint32_t out = 0xDEADBEEF;
  IsaRewrite got = isa_rewrite_word(in, &out);
  bool ok = got == want_status &&
            (want_status != IsaRewrite::kRewritten || out == want);
  if (ok) {
    ++g_passed;
    printf("ok      %-28s %08x -> %s", name, in, status_name(got));
    if (got == IsaRewrite::kRewritten) printf(" %08x", out);
    printf("\n");
  } else {
    ++g_failed;
    printf("FAILED  %-28s %08x -> %s", name, in, status_name(got));
    if (got == IsaRewrite::kRewritten) printf(" %08x", out);
    printf(" (want %s", status_name(want_status));
    if (want_status == IsaRewrite::kRewritten) printf(" %08x", want);
    printf(")\n");
  }
}

void check_census_gap() {
  // The census table's pac/aut/xpac mask (0xFFFFC000 / 0xDAC10000) does NOT
  // match xpaci/xpacd: they have bit 14 set. If the production rewriter is
  // built from the census table alone, every XPAC reaches the CPU
  // unrewritten and the Kryo 585 faults with SIGILL (XPAC is UNDEFINED on
  // ARMv8.2). This case pins the gap so it cannot be missed silently: the
  // rewriter must still rewrite XPAC to NOP.
  const uint32_t xpaci = 0xDAC143F8;  // xpaci x24
  const uint32_t xpacd = 0xDAC147F9;  // xpacd x25
  bool census_misses =
      (xpaci & 0xFFFFC000) != 0xDAC10000 && (xpacd & 0xFFFFC000) != 0xDAC10000;
  if (!census_misses) {
    ++g_failed;
    printf("FAILED  census misses xpac        (census mask unexpectedly matches)\n");
    return;
  }
  ++g_passed;
  printf("ok      census misses xpac        (gap confirmed; rewriter must still handle it)\n");
  check("xpaci x24", xpaci, IsaRewrite::kRewritten, 0xD503201F);
  check("xpacd x25", xpacd, IsaRewrite::kRewritten, 0xD503201F);
}

}  // namespace

int main() {
  constexpr uint32_t kNop = 0xD503201F;

  // --- PAC/AUT/XPAC (dp1): 1:1 -> nop. Words from `as -march=armv8.3-a`.
  check("pacia x0, x1", 0xDAC10020, IsaRewrite::kRewritten, kNop);
  check("pacib x2, x3", 0xDAC10462, IsaRewrite::kRewritten, kNop);
  check("pacda x4, x5", 0xDAC108A4, IsaRewrite::kRewritten, kNop);
  check("pacdb x6, x7", 0xDAC10CE6, IsaRewrite::kRewritten, kNop);
  check("autia x8, x9", 0xDAC11128, IsaRewrite::kRewritten, kNop);
  check("autib x10, x11", 0xDAC1156A, IsaRewrite::kRewritten, kNop);
  check("autda x12, x13", 0xDAC119AC, IsaRewrite::kRewritten, kNop);
  check("autdb x14, x15", 0xDAC11DEE, IsaRewrite::kRewritten, kNop);
  check("paciza x16", 0xDAC123F0, IsaRewrite::kRewritten, kNop);
  check("pacizb x17", 0xDAC127F1, IsaRewrite::kRewritten, kNop);
  check("pacdza x18", 0xDAC12BF2, IsaRewrite::kRewritten, kNop);
  check("pacdzb x19", 0xDAC12FF3, IsaRewrite::kRewritten, kNop);
  check("autiza x20", 0xDAC133F4, IsaRewrite::kRewritten, kNop);
  check("autizb x21", 0xDAC137F5, IsaRewrite::kRewritten, kNop);
  check("autdza x22", 0xDAC13BF6, IsaRewrite::kRewritten, kNop);
  check("autdzb x23", 0xDAC13FF7, IsaRewrite::kRewritten, kNop);
  check_census_gap();

  // --- PACGA: 1:1 -> eor (same Rd/Rn/Rm). Verified: eor x0,x1,x2 = 0xCA020020,
  // eor x7,x8,x9 = 0xCA090107, both from the assembler.
  check("pacga x0, x1, x2", 0x9AC23020, IsaRewrite::kRewritten, 0xCA020020);
  check("pacga x7, x8, x9", 0x9AC93107, IsaRewrite::kRewritten, 0xCA090107);

  // --- BRAA/BLRAA/RETAA (+Z): 1:1 -> br/blr/ret (same target register).
  // Verified: br x3 = 0xD61F0060, blr x5 = 0xD63F00A0, ret (Rn=31) = 0xD65F03E0.
  check("braa x3, x4", 0xD71F0864, IsaRewrite::kRewritten, 0xD61F0060);
  check("blraa x5, x6", 0xD73F08A6, IsaRewrite::kRewritten, 0xD63F00A0);
  check("retaa", 0xD65F0BFF, IsaRewrite::kRewritten, 0xD65F03E0);
  check("braaz x8", 0xD61F091F, IsaRewrite::kRewritten, 0xD61F0100);
  check("blraaz x9", 0xD63F093F, IsaRewrite::kRewritten, 0xD63F0120);

  // --- LDRAA/LDRAB: ldr if the offset fits (non-negative, <= 32760).
  // Verified: ldr x10,[x11,#8] = 0xF940056A, ldr x14,[x15,#4088] = 0xF947FDEE.
  check("ldraa x10, [x11, #8]", 0xF820156A, IsaRewrite::kRewritten, 0xF940056A);
  check("ldraa x14, [x15, #4088]", 0xF83FF5EE, IsaRewrite::kRewritten, 0xF947FDEE);
  check("ldrab x0, [x1, #8]", 0xF8A01420, IsaRewrite::kRewritten, 0xF9400420);
  check("ldraa x0, [x1, #0]", 0xF8200420, IsaRewrite::kRewritten, 0xF9400020);
  // A negative offset cannot be an LDR unsigned offset: needs a stub.
  check("ldrab x12, [x13, #-16]", 0xF8FFE5AC, IsaRewrite::kNeedsStub, 0);
  check("ldraa x16, [x17, #-4096]", 0xF8600630, IsaRewrite::kNeedsStub, 0);

  // --- FJCVTZS: multi-instruction, bit-exact JavaScript ToInt32. Stub only.
  check("fjcvtzs w18, d19", 0x1E7E0272, IsaRewrite::kNeedsStub, 0);

  // --- Hint PAC (paciasp/autiasp/...): already NOP on ARMv8.0. Unchanged.
  check("paciasp", 0xD503233F, IsaRewrite::kUnchanged, 0);
  check("autiasp", 0xD50323BF, IsaRewrite::kUnchanged, 0);
  check("pacibsp", 0xD503237F, IsaRewrite::kUnchanged, 0);
  check("autibsp", 0xD50323FF, IsaRewrite::kUnchanged, 0);

  // --- MRS tpidrro_el0: already rewritten by fwprep to mov xd, x18
  // (tools/fwprep/cache.go: rewriteTpidrro; movFromX18 = 0xAA1203E0).
  check("mrs x20, tpidrro_el0", 0xD53BD074, IsaRewrite::kRewritten, 0xAA1203F4);
  check("mrs x0, tpidrro_el0", 0xD53BD060, IsaRewrite::kRewritten, 0xAA1203E0);

  // --- Present on the Kryo 585 (SD870): unchanged.
  check("ldapr x21, [x22]", 0xF8BFC2D5, IsaRewrite::kUnchanged, 0);
  check("cas x0, x1, [x2]", 0xC8A07C41, IsaRewrite::kUnchanged, 0);
  check("ldadd x0, x1, [x2]", 0xF8200041, IsaRewrite::kUnchanged, 0);

  // --- Control: ordinary instructions pass through untouched.
  check("add x0, x1, x2", 0x8B020020, IsaRewrite::kUnchanged, 0);
  check("svc #0x80", 0xD4001001, IsaRewrite::kUnchanged, 0);  // seccomp trap
  check("nop", 0xD503201F, IsaRewrite::kUnchanged, 0);
  check("br x3", 0xD61F0060, IsaRewrite::kUnchanged, 0);
  check("ldr x10, [x11, #8]", 0xF940056A, IsaRewrite::kUnchanged, 0);

  printf("isa_rewrite_test: %d passed, %d failed\n", g_passed, g_failed);
  return g_failed == 0 ? 0 : 1;
}
