// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of patch-on-first-trap (Passo 4/issue #5, kernel/isa_patch.cpp):
// classification, 1:1 translations, stub emission (checked word by word,
// including the fjcvtzs stub against the Go generator's goldens), and the
// patch table + arena + counters on a real RWX mapping (no execution —
// this runs on x86_64; execution is covered by tests/host/isa_jit_test.cpp
// under qemu cortex-a76).
//
//   scripts/test-isa-patch.sh   (builds with the host C++ compiler, runs here)

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdarg>
#include <thread>
#include <sys/mman.h>

#include "isa_patch.h"

namespace {

using idroid::IsaPatchClass;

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
}

// `b <to>` decoded from `from`: the branch target, or 0 when the word is
// not a B.
uint64_t branch_target(uint64_t from, uint32_t w) {
  if ((w & 0xFC000000) != 0x14000000) return 0;
  int32_t off = (int32_t)(w & 0x3FFFFFF);
  if (off & 0x2000000) off -= 0x4000000;
  return from + (uint64_t)((int64_t)off * 4);
}

void check_classify() {
  struct Case {
    uint32_t w;
    IsaPatchClass cls;
    const char* name;
  };
  Case cases[] = {
      {0xDAC10020, IsaPatchClass::kPac, "pacia"},
      {0xDAC147E0, IsaPatchClass::kPac, "xpacd"},
      {0x9AC23020, IsaPatchClass::kPacga, "pacga"},
      {0xD71F0801, IsaPatchClass::kBrAuth, "braa"},
      {0xD65F0BFF, IsaPatchClass::kBrAuth, "retaa"},
      {0xF8200420, IsaPatchClass::kLdraa, "ldraa 1:1"},
      {0xF8700420, IsaPatchClass::kLdraaStub, "ldraa stub"},
      {0xF8BFC020, IsaPatchClass::kLdapr, "ldapr"},
      {0xD9400020, IsaPatchClass::kLdapur, "ldapur"},
      {0xD9408020, IsaPatchClass::kLdapur, "ldapur imm"},
      {0x59400020, IsaPatchClass::kLdapur, "ldapurh"},
      {0xD9000020, IsaPatchClass::kStlur, "stlur"},
      {0x19003020, IsaPatchClass::kStlur, "stlurb"},
      {0x1E7E0009, IsaPatchClass::kFjcvtzs, "fjcvtzs"},
      {0xD503201F, IsaPatchClass::kOther, "nop"},
      {0xD4001001, IsaPatchClass::kOther, "svc"},
      {0xDAC14800, IsaPatchClass::kOther, "pac sub-op 18"},
      {0xD67F0800, IsaPatchClass::kOther, "br-auth opc 3"},
      {0x19800000, IsaPatchClass::kOther, "ldapur unallocated"},
      {0xF9400020, IsaPatchClass::kOther, "ldr"},
  };
  for (auto& c : cases) {
    char buf[96];
    snprintf(buf, sizeof buf, "classify %#08x -> %s", c.w, c.name);
    ok(idroid::isa_patch_classify(c.w) == c.cls, buf);
  }
}

void check_one_to_one() {
  struct Case {
    uint32_t in, want;
    bool yes;
    const char* name;
  };
  Case cases[] = {
      {0xDAC10020, 0xD503201F, true, "pacia -> nop"},
      {0x9AC2303F, 0xD503201F, true, "pacga x31 -> nop"},
      {0x9AC23020, 0, false, "pacga -> stub, not 1:1"},
      {0xD71F0801, 0xD61F0000, true, "braa -> br"},
      {0xD73F0801, 0xD63F0000, true, "blraa -> blr"},
      {0xD65F0BFF, 0xD65F03C0, true, "retaa -> ret"},
      {0xF8200420, 0xF9400020, true, "ldraa -> ldr"},
      {0xF8700420, 0, false, "ldraa #-2048 -> stub"},
      {0xF8BFC020, 0xC8DFFC20, true, "ldapr -> ldar"},
      {0xB8BFC020, 0x88DFFC20, true, "ldapr w -> ldar"},
      {0xD9400020, 0xC8DFFC20, true, "ldapur -> ldar"},
      {0xD9000020, 0xC89FFC20, true, "stlur -> stlr"},
      {0xD9408020, 0, false, "ldapur #8 -> stub"},
      {0x1E7E0009, 0, false, "fjcvtzs -> stub"},
      {0xD503201F, 0, false, "nop -> not emulated"},
  };
  for (auto& c : cases) {
    uint32_t out = 0xDEADBEEF;
    bool got = idroid::isa_patch_one_to_one(c.in, &out);
    char buf[96];
    snprintf(buf, sizeof buf, "one_to_one %#08x -> %s", c.in, c.name);
    ok(got == c.yes && (!c.yes || out == c.want), buf);
  }
}

// Check an emitted stub word by word, including that its final branch
// lands on site+4.
void check_stub(uint32_t insn, uint64_t site, uint64_t stub, const uint32_t* want,
                int nwant, const char* name) {
  uint32_t got[64];
  int n = idroid::isa_patch_emit_stub(insn, site, stub, got, 64, false);
  char buf[128];
  snprintf(buf, sizeof buf, "emit_stub %s: %d words", name, nwant);
  bool match = n == nwant;
  for (int i = 0; match && i < nwant; ++i) match = got[i] == want[i];
  ok(match, buf);
  if (n != nwant) return;
  snprintf(buf, sizeof buf, "emit_stub %s: final branch -> site+4", name);
  ok(branch_target(stub + (uint64_t)(nwant - 1) * 4, got[nwant - 1]) == site + 4, buf);
}

void check_emit_stubs() {
  // site 0x10000, stub 0x10100.
  {
    uint32_t want[] = {0x4A020020, 0xD3607C00, 0x17FFFFBF};
    check_stub(0x9AC23020, 0x10000, 0x10100, want, 3, "pacga x0,x1,x2");
  }
  {
    uint32_t want[] = {0x910003E0, 0x4A010000, 0xD3607C00, 0x17FFFFBE};
    check_stub(0x9ADF3020, 0x10000, 0x10100, want, 4, "pacga x0,x1,sp");
  }
  {
    uint32_t want[] = {0xF81F0FF0, 0x91002030, 0xC8DFFE00, 0xF84107F0, 0x17FFFFBD};
    check_stub(0xD9408020, 0x10000, 0x10100, want, 5, "ldapur x0,[x1,#8]");
  }
  {
    uint32_t want[] = {0xF81F0FF0, 0x91001030, 0x48DFFE00,
                       0x13003C00, 0xF84107F0, 0x17FFFFBC};
    check_stub(0x59C04020, 0x10000, 0x10100, want, 6, "ldapursh w0,[x1,#4]");
  }
  {
    uint32_t want[] = {0xF81F0FF0, 0x91000C30, 0x089FFE00, 0xF84107F0, 0x17FFFFBD};
    check_stub(0x19003020, 0x10000, 0x10100, want, 5, "stlurb w0,[x1,#3]");
  }
  {
    uint32_t want[] = {0x48DFFC20, 0x17FFFFC0};
    check_stub(0x59400020, 0x10000, 0x10100, want, 2, "ldapurh w0,[x1]");
  }
  {
    uint32_t want[] = {0xF81F0FF0, 0x910023F0, 0xC8DFFE00, 0xF84107F0, 0x17FFFFBD};
    check_stub(0xD94083E0, 0x10000, 0x10100, want, 5, "ldapur x0,[sp,#8]");
  }
  {
    uint32_t want[] = {0xF81F0FF0, 0xC8DFFC30, 0xF84107F0, 0x17FFFFBE};
    check_stub(0xD940003F, 0x10000, 0x10100, want, 4, "ldapur x0,[x1] to XZR");
  }
  {
    uint32_t want[] = {0xF81F0FF0, 0xD1200030, 0xF9400200, 0xF84107F0, 0x17FFFFBD};
    check_stub(0xF8700420, 0x10000, 0x10100, want, 5, "ldraa x0,[x1,#-2048]");
  }
  {
    uint32_t want[] = {0xF81F0FF0, 0xD13FFC30, 0xD1000610,
                       0xF9400200, 0xF84107F0, 0x17FFFFBC};
    check_stub(0xF8600420, 0x10000, 0x10100, want, 6, "ldraa x0,[x1,#-4096]");
  }
  {
    uint32_t want[] = {0xF81F0FF0, 0x91040030, 0xF9400200,
                       0xAA1003E1, 0xF84107F0, 0x17FFFFBC};
    check_stub(0xF8220C20, 0x10000, 0x10100, want, 6, "ldraa x0,[x1,#256]!");
  }
  // Out of B range: no stub.
  uint32_t out[64];
  ok(idroid::isa_patch_emit_stub(0x9AC23020, 0x1000, 0x1000 + (200 << 20), out, 64, false) == 0,
     "emit_stub: stub out of B range -> 0");
  ok(idroid::isa_patch_emit_stub(0xDAC10020, 0x10000, 0x10100, out, 64, false) == 0,
     "emit_stub: 1:1 form -> 0");
}

// The fjcvtzs stub, word by word, against the Go generator's goldens
// (tools/fwprep/fjcv_stub.go, ret=0x1000, stub=0x2000).
void check_fjcv_golden(unsigned rd, unsigned rn, const uint32_t* want, const char* name) {
  uint32_t got[96];
  int n = idroid::isa_emit_fjcv_stub(rd, rn, 0x1000, 0x2000, got, false);
  char buf[96];
  snprintf(buf, sizeof buf, "fjcv stub %s: 85 words", name);
  bool match = n == 85;
  for (int i = 0; match && i < 85; ++i) match = got[i] == want[i];
  ok(match, buf);
  if (match) {
    snprintf(buf, sizeof buf, "fjcv stub %s: final branch -> ret", name);
    ok(branch_target(0x2000 + 57 * 4, got[57]) == 0x1000, buf);
  }
}

// The fast-entry stub: the same slow body shifted by 4 words, with the
// 4-word JSC fast entry first. Verified against the Go golden
// (fjcvStubFastGolden, rd=18, rn=19) and the assembler encodings.
void check_fjcv_fast_golden() {
  uint32_t got[96];
  int n = idroid::isa_emit_fjcv_stub(18, 19, 0x1000, 0x2000, got, true);
  ok(n == 89, "fjcv fast stub: 89 words");
  ok(got[0] == 0x9E780272 && got[1] == 0xEB32C25F && got[2] == 0x54000041,
     "fjcv fast stub: fcvtzs + cmp + b.ne");
  ok(branch_target(0x2000 + 3 * 4, got[3]) == 0x1000,
     "fjcv fast stub: entry branch -> ret");
  ok(branch_target(0x2000 + 61 * 4, got[61]) == 0x1000,
     "fjcv fast stub: slow final branch -> ret");
  // Slow body is the plain golden shifted by 4 (spot-check the prologue
  // and the NZCV delivery).
  ok(got[4] == 0xA9BF47F0 && got[5] == 0xA9BF3BEF && got[6] == 0x9E660270,
     "fjcv fast stub: slow body follows the entry");
  ok(got[55] == 0xD51B420E, "fjcv fast stub: msr nzcv still there");
  ok(idroid::isa_emit_fjcv_stub(0, 0, 0x1000, 0x1000 + (200 << 20), got, true) == 0,
     "fjcv fast stub: ret out of B range -> 0");
}

// NZCV gating: the fast entry is only safe where no guest code consumes
// NZCV after the site (audit: 583/1186 sites have a consumer next).
void check_fjcv_gate() {
  using idroid::isa_patch_fjcv_fast_ok;
  uint32_t csel = 0x1A9F17E9;   // csinc w9, w20, wzr, ne (the JSC idiom)
  uint32_t csel0 = 0x1A9F1022;  // csel w2, w1, wzr, ne (op2 == 00)
  uint32_t ccmp = 0x7A510000;   // ccmp w17, #0, #0, ne (from the audit)
  uint32_t bcond = 0x54000001;  // b.ne
  uint32_t setter = 0xF100023F; // cmp w1, #0
  uint32_t other = 0xF9400001;  // ldr x1, [x0]
  uint32_t ret = 0xD65F03C0;    // ret
  ok(!isa_patch_fjcv_fast_ok(&csel, 1), "gate: csinc next -> no fast entry");
  ok(!isa_patch_fjcv_fast_ok(&csel0, 1), "gate: csel next -> no fast entry");
  ok(!isa_patch_fjcv_fast_ok(&ccmp, 1), "gate: ccmp next -> no fast entry");
  ok(!isa_patch_fjcv_fast_ok(&bcond, 1), "gate: b.cond next -> no fast entry");
  ok(isa_patch_fjcv_fast_ok(&setter, 1), "gate: setter next -> fast entry ok");
  ok(isa_patch_fjcv_fast_ok(&ret, 1), "gate: ret next -> fast entry ok");
  uint32_t seq1[] = {other, csel};
  ok(!isa_patch_fjcv_fast_ok(seq1, 2), "gate: consumer at +2 -> no fast entry");
  uint32_t seq2[] = {other, setter};
  ok(isa_patch_fjcv_fast_ok(seq2, 2), "gate: setter at +2 -> fast entry ok");
  uint32_t seq3[] = {other, other, other, other};
  ok(!isa_patch_fjcv_fast_ok(seq3, 4), "gate: neither in window -> no fast entry");
  ok(!isa_patch_fjcv_fast_ok(nullptr, 0), "gate: no words -> no fast entry");
  // The classifier itself, spot checks.
  ok(idroid::isa_patch_nzcv_consumer(csel), "gate: csinc is a consumer");
  ok(idroid::isa_patch_nzcv_consumer(csel0), "gate: csel is a consumer");
  ok(idroid::isa_patch_nzcv_consumer(0x1A000000), "gate: adc is a consumer");
  ok(idroid::isa_patch_nzcv_consumer(0xD53B4200), "gate: mrs nzcv is a consumer");
  ok(!idroid::isa_patch_nzcv_consumer(other), "gate: ldr is not a consumer");
  ok(idroid::isa_patch_nzcv_setter(setter), "gate: cmp is a setter");
  ok(idroid::isa_patch_nzcv_setter(0xD51B4200), "gate: msr nzcv is a setter");
  ok(!idroid::isa_patch_nzcv_setter(other), "gate: ldr is not a setter");
  // V31 (a): FCCMP/FCCMPE and FCSEL read NZCV through their condition.
  // Words are assembler-verified (see the comment in
  // isa_patch_nzcv_consumer).
  uint32_t fccmp_d = 0x1E610400;   // fccmp d0, d1, #0, eq
  uint32_t fccmpe_s = 0x1E210410;  // fccmpe s0, s1, #0, eq
  uint32_t fccmp_h = 0x1EE10400;   // fccmp h0, h1, #0, eq
  uint32_t fcsel_d = 0x1E620C20;   // fcsel d0, d1, d2, eq
  uint32_t fcsel_s = 0x1E220C20;   // fcsel s0, s1, s2, eq
  uint32_t fcsel_h = 0x1EE20C20;   // fcsel h0, h1, h2, eq
  ok(idroid::isa_patch_nzcv_consumer(fccmp_d), "gate: fccmp d is a consumer");
  ok(idroid::isa_patch_nzcv_consumer(fccmpe_s), "gate: fccmpe s is a consumer");
  ok(idroid::isa_patch_nzcv_consumer(fccmp_h), "gate: fccmp h is a consumer");
  ok(idroid::isa_patch_nzcv_consumer(fcsel_d), "gate: fcsel d is a consumer");
  ok(idroid::isa_patch_nzcv_consumer(fcsel_s), "gate: fcsel s is a consumer");
  ok(idroid::isa_patch_nzcv_consumer(fcsel_h), "gate: fcsel h is a consumer");
  ok(!isa_patch_fjcv_fast_ok(&fccmp_d, 1), "gate: fccmp next -> no fast entry");
  ok(!isa_patch_fjcv_fast_ok(&fcsel_d, 1), "gate: fcsel next -> no fast entry");
  uint32_t seq_f[] = {other, fccmp_d};
  ok(!isa_patch_fjcv_fast_ok(seq_f, 2), "gate: fccmp at +2 -> no fast entry");
  // The same top byte must NOT veto plain FP ops: FMOV/FADD/FCMP share
  // bits 28:21 with FCCMP/FCSEL but have bits 11:10 == 00 or 10.
  uint32_t fmov = 0x1E604020;  // fmov d0, d1
  uint32_t fadd = 0x1E622820;  // fadd d0, d1, d2
  uint32_t fcmp = 0x1E612000;  // fcmp d0, d1
  ok(!idroid::isa_patch_nzcv_consumer(fmov), "gate: fmov is not a consumer");
  ok(!idroid::isa_patch_nzcv_consumer(fadd), "gate: fadd is not a consumer");
  ok(!idroid::isa_patch_nzcv_consumer(fcmp), "gate: fcmp is not a consumer");
  uint32_t seq_fp[] = {fadd, setter};
  ok(isa_patch_fjcv_fast_ok(seq_fp, 2), "gate: fadd then setter -> fast entry ok");
  // V31 (b): CBZ/CBNZ/TBZ/TBNZ are neither consumers nor setters nor
  // end-of-flow: a setter after them does not kill the flags on the taken
  // path, so the gate must refuse the fast entry.
  uint32_t cbz = 0xB40000C0;   // cbz x0, +24
  uint32_t cbnz = 0xB50000A0;  // cbnz x0, +20
  uint32_t tbz = 0x36180080;   // tbz w0, #3, +16
  uint32_t tbnz = 0x37180060;  // tbnz w0, #3, +12
  uint32_t cbzw = 0x34000040;  // cbz w0, +8
  ok(!isa_patch_fjcv_fast_ok(&cbz, 1), "gate: cbz next -> no fast entry");
  ok(!isa_patch_fjcv_fast_ok(&cbnz, 1), "gate: cbnz next -> no fast entry");
  ok(!isa_patch_fjcv_fast_ok(&tbz, 1), "gate: tbz next -> no fast entry");
  ok(!isa_patch_fjcv_fast_ok(&tbnz, 1), "gate: tbnz next -> no fast entry");
  ok(!isa_patch_fjcv_fast_ok(&cbzw, 1), "gate: cbz w next -> no fast entry");
  uint32_t seq_cbz[] = {cbz, setter};
  ok(!isa_patch_fjcv_fast_ok(seq_cbz, 2), "gate: cbz then setter -> no fast entry");
  uint32_t seq_cbz2[] = {other, cbnz, setter};
  ok(!isa_patch_fjcv_fast_ok(seq_cbz2, 3), "gate: cbnz at +2 then setter -> no fast entry");
  uint32_t seq_cbz3[] = {setter, cbz};
  ok(isa_patch_fjcv_fast_ok(seq_cbz3, 2), "gate: setter before cbz -> fast entry ok");
}

void check_fjcv_stubs() {
  static const uint32_t kRd0Rn0[85] = {

      0xA9BF47F0, 0xA9BF3BEF, 0x9E660010, 0xD374FA11, 0xF11FFE3F, 0x54000800,
      0xB4000831, 0xD10FFE31, 0xF100023F, 0x540008EB, 0xF101523F, 0x5400074A,
      0xD340CE0F, 0xEA10021F, 0x9A9F57F0, 0xB24C01EF, 0xF100D23F, 0x540002EC,
      0xF100823F, 0x5400056A, 0xCB1103F1, 0x9100D231, 0xD280002E, 0x9AD121CE,
      0xD10005CE, 0xEA0E01FF, 0x9A9F17EE, 0x9AD125EF, 0xF100563F, 0x540006A1,
      0xF24079FF, 0x9A9F01CE, 0x8A1001CE, 0xD2800031, 0x54000161, 0xB4000150,
      0xD2800211, 0xB400010E, 0xD2800011, 0x14000006, 0xD280000E, 0xD100D231,
      0x9AD121EF, 0xD2800031, 0x14000001, 0xB4000090, 0x2A0F03E0, 0x4B0003E0,
      0x14000002, 0x2A0F03E0, 0xD36285CE, 0xD51B420E, 0xD53B442E, 0xAA1101CE,
      0xD51B442E, 0xA8C13BEF, 0xA8C147F0, 0x17FFFBC7, 0xF100021F, 0x9A9F17EE,
      0x52800000, 0x17FFFFF5, 0xD280000E, 0xCB1103F1, 0x9100D231, 0x14000001,
      0x9AD125EF, 0xD2800031, 0x17FFFFE9, 0xD2800031, 0x17FFFFF4, 0xD340CE0F,
      0xB4FFFE4F, 0xD53B440F, 0xD35861EF, 0xEA0F01FF, 0xD2801011, 0xD280020F,
      0x9A8F1231, 0x17FFFFEB, 0xD2800211, 0x17FFFFE9, 0xD2800211, 0xCB0E1231,
      0x17FFFFD9,
  };
  static const uint32_t kRd5Rn3[85] = {

      0xA9BF47F0, 0xA9BF3BEF, 0x9E660070, 0xD374FA11, 0xF11FFE3F, 0x54000800,
      0xB4000831, 0xD10FFE31, 0xF100023F, 0x540008EB, 0xF101523F, 0x5400074A,
      0xD340CE0F, 0xEA10021F, 0x9A9F57F0, 0xB24C01EF, 0xF100D23F, 0x540002EC,
      0xF100823F, 0x5400056A, 0xCB1103F1, 0x9100D231, 0xD280002E, 0x9AD121CE,
      0xD10005CE, 0xEA0E01FF, 0x9A9F17EE, 0x9AD125EF, 0xF100563F, 0x540006A1,
      0xF24079FF, 0x9A9F01CE, 0x8A1001CE, 0xD2800031, 0x54000161, 0xB4000150,
      0xD2800211, 0xB400010E, 0xD2800011, 0x14000006, 0xD280000E, 0xD100D231,
      0x9AD121EF, 0xD2800031, 0x14000001, 0xB4000090, 0x2A0F03E5, 0x4B0503E5,
      0x14000002, 0x2A0F03E5, 0xD36285CE, 0xD51B420E, 0xD53B442E, 0xAA1101CE,
      0xD51B442E, 0xA8C13BEF, 0xA8C147F0, 0x17FFFBC7, 0xF100021F, 0x9A9F17EE,
      0x52800005, 0x17FFFFF5, 0xD280000E, 0xCB1103F1, 0x9100D231, 0x14000001,
      0x9AD125EF, 0xD2800031, 0x17FFFFE9, 0xD2800031, 0x17FFFFF4, 0xD340CE0F,
      0xB4FFFE4F, 0xD53B440F, 0xD35861EF, 0xEA0F01FF, 0xD2801011, 0xD280020F,
      0x9A8F1231, 0x17FFFFEB, 0xD2800211, 0x17FFFFE9, 0xD2800211, 0xCB0E1231,
      0x17FFFFD9,
  };
  static const uint32_t kRd31Rn7[85] = {

      0xA9BF47F0, 0xA9BF3BEF, 0x9E6600F0, 0xD374FA11, 0xF11FFE3F, 0x54000800,
      0xB4000831, 0xD10FFE31, 0xF100023F, 0x540008EB, 0xF101523F, 0x5400074A,
      0xD340CE0F, 0xEA10021F, 0x9A9F57F0, 0xB24C01EF, 0xF100D23F, 0x540002EC,
      0xF100823F, 0x5400056A, 0xCB1103F1, 0x9100D231, 0xD280002E, 0x9AD121CE,
      0xD10005CE, 0xEA0E01FF, 0x9A9F17EE, 0x9AD125EF, 0xF100563F, 0x540006A1,
      0xF24079FF, 0x9A9F01CE, 0x8A1001CE, 0xD2800031, 0x54000161, 0xB4000150,
      0xD2800211, 0xB400010E, 0xD2800011, 0x14000006, 0xD280000E, 0xD100D231,
      0x9AD121EF, 0xD2800031, 0x14000001, 0xB4000090, 0x2A0F03FF, 0x4B1F03FF,
      0x14000002, 0x2A0F03FF, 0xD36285CE, 0xD51B420E, 0xD53B442E, 0xAA1101CE,
      0xD51B442E, 0xA8C13BEF, 0xA8C147F0, 0x17FFFBC7, 0xF100021F, 0x9A9F17EE,
      0x5280001F, 0x17FFFFF5, 0xD280000E, 0xCB1103F1, 0x9100D231, 0x14000001,
      0x9AD125EF, 0xD2800031, 0x17FFFFE9, 0xD2800031, 0x17FFFFF4, 0xD340CE0F,
      0xB4FFFE4F, 0xD53B440F, 0xD35861EF, 0xEA0F01FF, 0xD2801011, 0xD280020F,
      0x9A8F1231, 0x17FFFFEB, 0xD2800211, 0x17FFFFE9, 0xD2800211, 0xCB0E1231,
      0x17FFFFD9,
  };
  check_fjcv_golden(0, 0, kRd0Rn0, "w0,d0");
  check_fjcv_golden(5, 3, kRd5Rn3, "w5,d3");
  check_fjcv_golden(31, 7, kRd31Rn7, "w31,d7");
  check_fjcv_fast_golden();
  check_fjcv_gate();
  uint32_t out[96];
  ok(idroid::isa_emit_fjcv_stub(0, 0, 0x1000, 0x1000 + (200 << 20), out, false) == 0,
     "fjcv stub: ret out of B range -> 0");
}

void test_emit(const char* fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  printf("stats:  %s\n", buf);
}

void check_patch_site() {
  // Four RWX pages as fake guest code, one site per page: the patcher
  // leaves a patched page RX, so a later direct write to the same page
  // would fault (like the guest, the test must flip the page writable
  // first — see make_writable below). The arena is mapped near the sites
  // (mmap with a hint works on the host too).
  auto make_writable = [](uint64_t pc) {
    mprotect(reinterpret_cast<void*>(pc & ~0xFFFULL), 0x1000,
             PROT_READ | PROT_WRITE | PROT_EXEC);
  };
  uint8_t* code = static_cast<uint8_t*>(
      mmap(nullptr, 32768, PROT_READ | PROT_WRITE | PROT_EXEC,
           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (code == MAP_FAILED) {
    ok(false, "patch_site: mmap code");
    return;
  }
  uint64_t site = reinterpret_cast<uint64_t>(code) + 0x1000;
  // 1:1 patch: pacia -> nop.
  uint32_t pacia = 0xDAC10020;
  memcpy(reinterpret_cast<void*>(site), &pacia, 4);
  ok(idroid::isa_patch_site(site, pacia), "patch_site pacia -> patched");
  uint32_t live = 0;
  memcpy(&live, reinterpret_cast<void*>(site), 4);
  ok(live == 0xD503201F, "patch_site pacia: site is now nop");
  // V1: the patch restores the page's original protection. The test pages
  // are RWX, so a direct write to the site right after patching must
  // still land — the old code restored RX and this write faulted.
  uint32_t nopw = 0xD503201F;
  memcpy(reinterpret_cast<void*>(site), &nopw, 4);
  memcpy(&live, reinterpret_cast<void*>(site), 4);
  ok(live == nopw, "patch_site pacia: page still writable after patch (V1)");
  ok(idroid::isa_patch_site(site, pacia), "patch_site pacia again: already patched");
  memcpy(&live, reinterpret_cast<void*>(site), 4);
  ok(live == 0xD503201F, "patch_site pacia again: word unchanged");
  // Stub patch: pacga -> b <stub>; the stub holds the exact form.
  uint64_t site2 = reinterpret_cast<uint64_t>(code) + 0x2000;
  uint32_t pacga = 0x9AC23020;
  memcpy(reinterpret_cast<void*>(site2), &pacga, 4);
  ok(idroid::isa_patch_site(site2, pacga), "patch_site pacga -> patched");
  memcpy(&live, reinterpret_cast<void*>(site2), 4);
  uint64_t stub = branch_target(site2, live);
  ok(stub != 0, "patch_site pacga: site is now a branch");
  uint32_t words[4];
  memcpy(words, reinterpret_cast<void*>(stub), sizeof words);
  ok(words[0] == 0x4A020020 && words[1] == 0xD3607C00,
     "patch_site pacga: stub is eor + lsl");
  ok(branch_target(stub + 8, words[2]) == site2 + 4,
     "patch_site pacga: stub returns to site+4");
  // Code change under a patch: the JIT rewrites the site with a different
  // faulting instruction (flipping the page writable first, as the JIT
  // does); the next patch follows the new word.
  uint32_t pacia2 = 0xDAC10462;  // pacib x2,x3
  make_writable(site);
  memcpy(reinterpret_cast<void*>(site), &pacia2, 4);
  ok(idroid::isa_patch_site(site, pacia2), "patch_site rewritten site: re-patched");
  memcpy(&live, reinterpret_cast<void*>(site), 4);
  ok(live == 0xD503201F, "patch_site rewritten site: new word patched to nop");
  // Not emulated: no patch.
  uint64_t site3 = reinterpret_cast<uint64_t>(code) + 0x3000;
  uint32_t nop = 0xD503201F;
  memcpy(reinterpret_cast<void*>(site3), &nop, 4);
  ok(!idroid::isa_patch_site(site3, nop), "patch_site nop: not patched");
  // fjcvtzs gating: a CSEL right after the site means the plain stub
  // (correct NZCV); a setter after it means the fast-entry stub. Each on
  // its own page (the earlier sites left their pages RX).
  uint64_t site4 = reinterpret_cast<uint64_t>(code) + 0x4000;
  uint32_t fjcv = 0x1E7E0001;  // fjcvtzs w1, d0
  uint32_t csel = 0x1A9F17E9;  // csel w9, w23, wzr, ne
  memcpy(reinterpret_cast<void*>(site4), &fjcv, 4);
  memcpy(reinterpret_cast<void*>(site4 + 4), &csel, 4);
  ok(idroid::isa_patch_site(site4, fjcv), "patch_site fjcvtzs+csel -> patched");
  memcpy(&live, reinterpret_cast<void*>(site4), 4);
  uint64_t stub4 = branch_target(site4, live);
  ok(stub4 != 0, "patch_site fjcvtzs+csel: site is now a branch");
  uint32_t head[1];
  memcpy(head, reinterpret_cast<void*>(stub4), sizeof head);
  ok(head[0] == 0xA9BF47F0, "patch_site fjcvtzs+csel: plain stub (no fast entry)");
  uint64_t site5 = reinterpret_cast<uint64_t>(code) + 0x5000;
  uint32_t setter = 0xF100023F;  // cmp w1, #0
  memcpy(reinterpret_cast<void*>(site5), &fjcv, 4);
  memcpy(reinterpret_cast<void*>(site5 + 4), &setter, 4);
  ok(idroid::isa_patch_site(site5, fjcv), "patch_site fjcvtzs+cmp -> patched");
  memcpy(&live, reinterpret_cast<void*>(site5), 4);
  uint64_t stub5 = branch_target(site5, live);
  ok(stub5 != 0, "patch_site fjcvtzs+cmp: site is now a branch");
  memcpy(head, reinterpret_cast<void*>(stub5), sizeof head);
  ok(head[0] == 0x9E780001, "patch_site fjcvtzs+cmp: fast entry (fcvtzs x1, d0)");
  // Stale-icache retry (fsck_apfs, 2026-12-11): a BRAA site, patched to
  // BR, remembers its original word so the handler can emulate the
  // pre-patch word the CPU actually executed (the live BR declines).
  uint64_t site6 = reinterpret_cast<uint64_t>(code);
  uint32_t braa = 0xD71F0A11;  // braa x16, x17 (fsck_apfs at 0x100057f80)
  memcpy(reinterpret_cast<void*>(site6), &braa, 4);
  ok(idroid::isa_patch_orig(site6) == 0, "patch_orig unpatched site: 0");
  ok(idroid::isa_patch_site(site6, braa), "patch_site braa -> patched");
  memcpy(&live, reinterpret_cast<void*>(site6), 4);
  ok(live == 0xD61F0200, "patch_site braa: site is now br x16");
  ok(idroid::isa_patch_orig(site6) == braa, "patch_orig patched braa: original word");
  ok(idroid::isa_patch_orig(site) == pacia2,
     "patch_orig rewritten site: latest original word");
  // V31: fjcvtzs followed by an FCCMP takes the plain stub (correct NZCV),
  // and fjcvtzs followed by a CBZ takes the plain stub too (the branch
  // target could consume the fast entry's wrong flags).
  uint64_t site7 = reinterpret_cast<uint64_t>(code) + 0x6000;
  uint32_t fccmp = 0x1E610400;  // fccmp d0, d1, #0, eq
  memcpy(reinterpret_cast<void*>(site7), &fjcv, 4);
  memcpy(reinterpret_cast<void*>(site7 + 4), &fccmp, 4);
  ok(idroid::isa_patch_site(site7, fjcv), "patch_site fjcvtzs+fccmp -> patched");
  memcpy(&live, reinterpret_cast<void*>(site7), 4);
  uint64_t stub7 = branch_target(site7, live);
  ok(stub7 != 0, "patch_site fjcvtzs+fccmp: site is now a branch");
  memcpy(head, reinterpret_cast<void*>(stub7), sizeof head);
  ok(head[0] == 0xA9BF47F0, "patch_site fjcvtzs+fccmp: plain stub (no fast entry)");
  uint64_t site8 = reinterpret_cast<uint64_t>(code) + 0x7000;
  uint32_t cbz = 0xB40000C0;  // cbz x0, +24
  memcpy(reinterpret_cast<void*>(site8), &fjcv, 4);
  memcpy(reinterpret_cast<void*>(site8 + 4), &cbz, 4);
  ok(idroid::isa_patch_site(site8, fjcv), "patch_site fjcvtzs+cbz -> patched");
  memcpy(&live, reinterpret_cast<void*>(site8), 4);
  uint64_t stub8 = branch_target(site8, live);
  ok(stub8 != 0, "patch_site fjcvtzs+cbz: site is now a branch");
  memcpy(head, reinterpret_cast<void*>(stub8), sizeof head);
  ok(head[0] == 0xA9BF47F0, "patch_site fjcvtzs+cbz: plain stub (no fast entry)");
  munmap(code, 32768);
}

void check_patch_site_race() {
  // V1: two threads patching different sites on the same page, over and
  // over. The old code interleaved mprotect(RWX) -> memcpy -> mprotect(RX)
  // and the loser's memcpy faulted on the page the winner already restored
  // to RX — the host SIGSEGV that killed the boot twice. The per-page
  // try-lock serializes the patches and the guarded copy is the net: the
  // process must survive, and both sites end up patched. The rewrite in
  // the loop also leans on the V1 protection restore: the page is RWX
  // (its original protection), so a direct write to it never faults.
  uint8_t* code = static_cast<uint8_t*>(
      mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (code == MAP_FAILED) {
    ok(false, "patch_race: mmap code");
    return;
  }
  uint64_t base = reinterpret_cast<uint64_t>(code);
  uint32_t pacia = 0xDAC10020;
  auto worker = [&](uint64_t site) {
    for (int i = 0; i < 200; ++i) {
      memcpy(reinterpret_cast<void*>(site), &pacia, 4);
      idroid::isa_patch_site(site, pacia);
    }
  };
  std::thread t1(worker, base + 0x100);
  std::thread t2(worker, base + 0x200);
  t1.join();
  t2.join();
  // A final single-threaded pass settles any iteration a try-lock skip
  // left open; both sites must hold the patched word.
  ok(idroid::isa_patch_site(base + 0x100, pacia), "patch_race: site A patched");
  ok(idroid::isa_patch_site(base + 0x200, pacia), "patch_race: site B patched");
  uint32_t live = 0;
  memcpy(&live, reinterpret_cast<void*>(base + 0x100), 4);
  ok(live == 0xD503201F, "patch_race: site A is nop");
  memcpy(&live, reinterpret_cast<void*>(base + 0x200), 4);
  ok(live == 0xD503201F, "patch_race: site B is nop");
  munmap(code, 4096);
}

// ---- patch table scale: the pf3.8.3 boot's failure, reproduced ----

// Mirror of kernel/isa_patch.cpp patch_hash (same constant, same shift
// for a 65536-entry table). Only used here to PICK test addresses whose
// hashes collide; if the kernel hash ever changes, the collision test
// below finds fewer than 64 addresses and fails loudly instead of
// silently weakening.
uint32_t patch_hash_mirror(uint64_t pc) {
  uint64_t h = (pc >> 2) * 0x9E3779B97F4A7C15ULL;
  return (uint32_t)(h >> 48) & 0xFFFF;
}

char g_stats_buf[8192];
void capture_emit(const char* fmt, ...) {
  char line[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  size_t used = strlen(g_stats_buf);
  snprintf(g_stats_buf + used, sizeof g_stats_buf - used, "%s\n", line);
}

uint64_t stats_used() {
  g_stats_buf[0] = 0;
  idroid::isa_patch_stats_log(capture_emit);
  unsigned long long used = 0;
  const char* p = strstr(g_stats_buf, "patch table used ");
  if (p) sscanf(p, "patch table used %llu", &used);
  return used;
}

void check_patch_table_scale() {
  uint32_t pacia = 0xDAC10020;
  // 64 sites whose hashes all land in ONE 16-slot window. The old
  // 16-slot probe could claim at most 16 of them: the 17th site's
  // window was already full, so it stayed unpatched and the boot log
  // said "table full" with the table half empty. All 64 must patch now.
  uint8_t* code = static_cast<uint8_t*>(
      mmap(nullptr, 8 << 20, PROT_READ | PROT_WRITE | PROT_EXEC,
           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (code == MAP_FAILED) {
    ok(false, "table_scale: mmap code");
    return;
  }
  uint64_t base = reinterpret_cast<uint64_t>(code);
  uint32_t w0 = patch_hash_mirror(base) & ~15u;
  uint64_t sites[64];
  int nfound = 0;
  for (uint64_t pc = base; pc < base + (8 << 20) && nfound < 64; pc += 4) {
    uint32_t h = patch_hash_mirror(pc);
    if (h >= w0 && h < w0 + 16) sites[nfound++] = pc;
  }
  char buf[128];
  snprintf(buf, sizeof buf, "table_scale collision: found %d sites in one 16-slot window", nfound);
  ok(nfound == 64, buf);
  bool all = true;
  for (int i = 0; i < nfound; ++i) {
    memcpy(reinterpret_cast<void*>(sites[i]), &pacia, 4);
    if (!idroid::isa_patch_site(sites[i], pacia)) all = false;
  }
  ok(all, "table_scale collision: all 64 sites in one window patched");
  bool words = true;
  for (int i = 0; i < nfound; ++i) {
    uint32_t live = 0;
    memcpy(&live, reinterpret_cast<void*>(sites[i]), 4);
    if (live != 0xD503201F) words = false;
    if (idroid::isa_patch_orig(sites[i]) != pacia) words = false;
  }
  ok(words, "table_scale collision: all 64 sites are nop with orig pacia");
  // 10000 distinct sites: past the old table's window-failure point
  // (~2200-4600 distinct sites, measured with the same hash) and past
  // the old 8192-entry table size itself. All must patch.
  uint8_t* code2 = static_cast<uint8_t*>(
      mmap(nullptr, 1 << 20, PROT_READ | PROT_WRITE | PROT_EXEC,
           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (code2 == MAP_FAILED) {
    ok(false, "table_scale: mmap code2");
    munmap(code, 8 << 20);
    return;
  }
  uint64_t base2 = reinterpret_cast<uint64_t>(code2);
  bool scale = true;
  for (int i = 0; i < 10000; ++i) {
    uint64_t site = base2 + (uint64_t)i * 16;
    memcpy(reinterpret_cast<void*>(site), &pacia, 4);
    if (!idroid::isa_patch_site(site, pacia)) {
      scale = false;
      break;
    }
  }
  ok(scale, "table_scale: 10000 distinct sites patched");
  // Used count: 7 from check_patch_site + 2 from check_patch_site_race
  // + 64 collision + 10000 scale = 10073.
  snprintf(buf, sizeof buf, "table_scale: used %llu (want 10073)",
           (unsigned long long)stats_used());
  ok(stats_used() == 10073, buf);
  munmap(code, 8 << 20);
  munmap(code2, 1 << 20);
}

void check_patch_reset() {
  // The table is cleared by an exec (isa_patch_reset): old sites report
  // no original word, the used count drops to 0, and fresh sites patch
  // again. Runs last: it clears the table the earlier checks filled.
  uint32_t pacia = 0xDAC10020;
  uint8_t* code = static_cast<uint8_t*>(
      mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (code == MAP_FAILED) {
    ok(false, "table_reset: mmap code");
    return;
  }
  uint64_t base = reinterpret_cast<uint64_t>(code);
  uint64_t s1 = base + 0x100, s2 = base + 0x200;
  memcpy(reinterpret_cast<void*>(s1), &pacia, 4);
  memcpy(reinterpret_cast<void*>(s2), &pacia, 4);
  ok(idroid::isa_patch_site(s1, pacia) && idroid::isa_patch_site(s2, pacia),
     "table_reset: two sites patched before reset");
  ok(idroid::isa_patch_orig(s1) == pacia, "table_reset: orig present before reset");
  idroid::isa_patch_reset();
  ok(idroid::isa_patch_orig(s1) == 0 && idroid::isa_patch_orig(s2) == 0,
     "table_reset: orig gone after reset");
  char buf[128];
  snprintf(buf, sizeof buf, "table_reset: used %llu after reset (want 0)",
           (unsigned long long)stats_used());
  ok(stats_used() == 0, buf);
  uint64_t s3 = base + 0x300, s4 = base + 0x400;
  memcpy(reinterpret_cast<void*>(s3), &pacia, 4);
  memcpy(reinterpret_cast<void*>(s4), &pacia, 4);
  ok(idroid::isa_patch_site(s3, pacia) && idroid::isa_patch_site(s4, pacia),
     "table_reset: fresh sites patch after reset");
  ok(idroid::isa_patch_orig(s3) == pacia, "table_reset: orig present after re-patch");
  snprintf(buf, sizeof buf, "table_reset: used %llu after re-patch (want 2)",
           (unsigned long long)stats_used());
  ok(stats_used() == 2, buf);
  munmap(code, 4096);
}

void check_patch_orig_while_patching() {
  // The idroid-dns / securityd SIGILL deaths (pf3.8.3, pf3.8.5): a BRAA
  // site, already patched to BR, faulting again on the stale BRAA in a
  // core's icache. The handler reads the live word (BR, declines),
  // then retries with the pre-patch word from isa_patch_orig — which
  // used to return 0 while the patch was still in flight (state 1):
  // the original word was only published when the patch COMPLETED
  // (state 2), but the live word becomes BR at the store, microseconds
  // earlier (two mprotects + clear_cache still to go). In that window
  // the retry declines silently, isa_compat declines on the live BR,
  // and the process dies on a SIGILL it should have survived — with no
  // log line saying why (the retry-target line only fires when the
  // target check fails, and the "fallback emulated" line is once per
  // class, already spent on a RETAA elsewhere).
  //
  // The invariant: whenever the live word at a site is the patched
  // word, isa_patch_orig must already return the original word. A
  // patcher thread re-patches one BRAA site in a loop while a reader
  // thread spins sampling (live word, isa_patch_orig) pairs: a sample
  // with live == BR and orig == 0 is the crash condition, observed
  // live. The window is microseconds and the reader samples every
  // ~100 ns, so 500 patches give thousands of chances to observe it;
  // zero observations with a large patched-sample count is the fix.
  // Runs after check_patch_table_scale: it resets the table, which
  // would break that check's used-count expectation.
  uint8_t* code = static_cast<uint8_t*>(
      mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (code == MAP_FAILED) {
    ok(false, "patch_orig_while_patching: mmap code");
    return;
  }
  uint64_t site = reinterpret_cast<uint64_t>(code) + 0x100;
  const uint32_t braa = 0xD71F0A11;  // braa x16, x17 (the crash word)
  const uint32_t br = 0xD61F0200;    // br x16 (its 1:1 patch)
  std::atomic<bool> stop{false};
  std::atomic<uint64_t> race_seen{0};
  std::atomic<uint64_t> patched_seen{0};
  std::thread reader([&] {
    while (!stop.load(std::memory_order_relaxed)) {
      uint32_t live = 0;
      memcpy(&live, reinterpret_cast<void*>(site), 4);
      if (live != br) continue;
      uint32_t orig = idroid::isa_patch_orig(site);
      if (orig == 0)
        race_seen.fetch_add(1, std::memory_order_relaxed);
      else
        patched_seen.fetch_add(1, std::memory_order_relaxed);
    }
  });
  // Restore the BRAA before each reset, so the reader never sees a
  // patched live word with orig == 0 from the reset itself (the reset
  // only clears the table; the code word is restored here first).
  for (int i = 0; i < 500; ++i) {
    memcpy(reinterpret_cast<void*>(site), &braa, 4);
    idroid::isa_patch_reset();
    if (!idroid::isa_patch_site(site, braa)) {
      // A try-lock skip under no contention should not happen; keep
      // going — the final single-threaded patch below settles it.
    }
  }
  stop.store(true, std::memory_order_relaxed);
  reader.join();
  // Settle: one last patch so the site ends patched with its orig.
  memcpy(reinterpret_cast<void*>(site), &braa, 4);
  idroid::isa_patch_reset();
  ok(idroid::isa_patch_site(site, braa), "patch_orig_while_patching: site patches");
  ok(idroid::isa_patch_orig(site) == braa,
     "patch_orig_while_patching: orig present after patch");
  char buf[256];
  snprintf(buf, sizeof buf,
           "patch_orig_while_patching: race samples %llu patched samples %llu (want race 0)",
           (unsigned long long)race_seen.load(), (unsigned long long)patched_seen.load());
  ok(race_seen.load() == 0 && patched_seen.load() > 0, buf);
  munmap(code, 4096);
}

void check_counters() {
  uint64_t before = idroid::isa_patch_total();
  idroid::isa_patch_count(0x1000, 0x9AC23020, true);   // pacga
  idroid::isa_patch_count(0x1000, 0x9AC23020, true);   // same pc again
  idroid::isa_patch_count(0x2000, 0x1E7E0009, true);   // fjcvtzs
  idroid::isa_patch_count(0x3000, 0xD503201F, false);  // other, unemulated
  ok(idroid::isa_patch_total() == before + 4, "counters: total +4");
  idroid::isa_patch_stats_log(test_emit);
  ok(true, "counters: stats log runs");
}

}  // namespace

int main() {
  check_classify();
  check_one_to_one();
  check_emit_stubs();
  check_fjcv_stubs();
  check_patch_site();
  check_patch_site_race();
  check_patch_table_scale();
  check_patch_orig_while_patching();  // resets the table: after the used-count check
  check_counters();
  check_patch_reset();  // last: it clears the table
  printf("isa_patch_test: %d passed, %d failed\n", g_passed, g_failed);
  return g_failed == 0 ? 0 : 1;
}
