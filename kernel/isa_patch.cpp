// SPDX-License-Identifier: GPL-3.0-or-later

// See isa_patch.h. The masks and the LDRAA immediate math mirror
// tools/fwprep/isa_rewrite.go exactly; the stub word encodings were
// verified with the NDK assembler (see the comments at each emitter).

#include "isa_patch.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "guestmem.h"
#include "log.h"

namespace idroid {

namespace {

// `b <to>` from `from` (both byte addresses). 0 when out of range.
uint32_t branch(uint64_t from, uint64_t to) {
  int64_t off = (int64_t)(to - from) >> 2;
  if (off < -(1 << 25) || off >= (1 << 25)) return 0;
  return 0x14000000 | (uint32_t)(off & 0x3FFFFFF);
}

// Pick a scratch register for a stub from {x16, x17, x15, x14, x13, x12,
// x11, x10, x9}, skipping the two registers the stub must not clobber.
// x18 is never used: it is the guest's thread pointer.
unsigned pick_scratch(unsigned avoid1, unsigned avoid2) {
  static const unsigned kCands[] = {16, 17, 15, 14, 13, 12, 11, 10, 9};
  for (unsigned r : kCands) {
    if (r != avoid1 && r != avoid2) return r;
  }
  return 16;  // unreachable: at most two registers are avoided
}

// LDRAA/LDRAB immediate: bit 22 is the high bit, bits 20:12 the low 9,
// scaled by 8 (signed 10-bit * 8, -4096..4088).
int ldraa_offset(uint32_t w) {
  int32_t imm10 = (int32_t)(((w >> 22) & 0x1) << 9) | (int32_t)((w >> 12) & 0x1FF);
  if (imm10 & 0x200) imm10 -= 0x400;
  return (int)imm10 * 8;
}

// Whether an LDRAA/LDRAB word has a 1:1 form, and what it is. Mirrors
// tools/fwprep/isa_rewrite.go.
bool ldraa_one_to_one(uint32_t w, uint32_t* out) {
  unsigned rt = w & 0x1F, rn = (w >> 5) & 0x1F;
  int offset = ldraa_offset(w);
  if (w & 0x800) {  // pre-index: LDR pre-index takes simm9 -256..255
    if (offset >= -256 && offset <= 255) {
      *out = 0xF8400C00 | (uint32_t(offset & 0x1FF) << 12) | (rn << 5) | rt;
      return true;
    }
    return false;
  }
  if (offset >= 0 && offset <= 32760 && offset % 8 == 0) {
    *out = 0xF9400000 | (uint32_t(offset / 8) << 10) | (rn << 5) | rt;
    return true;
  }
  if (offset >= -256 && offset <= 255) {
    *out = 0xF8400000 | (uint32_t(offset & 0x1FF) << 12) | (rn << 5) | rt;
    return true;
  }
  return false;
}

// LDAPUR/STLUR validity: opc 2 (SW) needs size W, opc 3 (SB/SH) needs
// size B/H. Mirrors tools/fwprep/isa_rewrite.go.
bool ldapur_valid(unsigned opc, unsigned size) {
  if (opc == 2) return size == 2;
  if (opc == 3) return size <= 1;
  return true;
}

}  // namespace

IsaPatchClass isa_patch_classify(uint32_t w) {
  if ((w & 0xFFFF8000) == 0xDAC10000 && ((w >> 10) & 0x1F) <= 17) {
    return IsaPatchClass::kPac;
  }
  if ((w & 0xFFE0FC00) == 0x9AC03000) return IsaPatchClass::kPacga;
  if ((w & 0xFE9FF800) == 0xD61F0800) {
    if (((w >> 21) & 0x3) == 3) return IsaPatchClass::kOther;  // ERET-like
    return IsaPatchClass::kBrAuth;
  }
  if ((w & 0xFF200400) == 0xF8200400) {
    uint32_t tmp;
    return ldraa_one_to_one(w, &tmp) ? IsaPatchClass::kLdraa
                                     : IsaPatchClass::kLdraaStub;
  }
  if ((w & 0xFFFFFC00) == 0xF8BFC000 || (w & 0xFFFFFC00) == 0xB8BFC000) {
    return IsaPatchClass::kLdapr;
  }
  if ((w & 0x3F200C00) == 0x19000000) {
    unsigned size = (w >> 30) & 0x3, opc = (w >> 22) & 0x3;
    if (!ldapur_valid(opc, size)) return IsaPatchClass::kOther;
    return opc == 0 ? IsaPatchClass::kStlur : IsaPatchClass::kLdapur;
  }
  if ((w & 0xFFFFFC00) == 0x1E7E0000) return IsaPatchClass::kFjcvtzs;
  return IsaPatchClass::kOther;
}

bool isa_patch_one_to_one(uint32_t w, uint32_t* out) {
  // PAC/AUT/XPAC -> NOP (keys off).
  if ((w & 0xFFFF8000) == 0xDAC10000 && ((w >> 10) & 0x1F) <= 17) {
    *out = 0xD503201F;
    return true;
  }
  // PACGA with Rd=XZR: the result is discarded -> NOP.
  if ((w & 0xFFE0FC00) == 0x9AC03000 && (w & 0x1F) == 31) {
    *out = 0xD503201F;
    return true;
  }
  // BRAA/BLRAA/RETAA -> BR/BLR/RET. opc is bits 22:21.
  if ((w & 0xFE9FF800) == 0xD61F0800) {
    unsigned rn = (w >> 5) & 0x1F;
    switch ((w >> 21) & 0x3) {
      case 0:
        *out = 0xD61F0000 | (rn << 5);
        return true;
      case 1:
        *out = 0xD63F0000 | (rn << 5);
        return true;
      case 2:
        *out = 0xD65F03C0;
        return true;
      default:
        return false;  // opc 3 is ERET-like
    }
  }
  // LDRAA/LDRAB in its 1:1 form.
  if ((w & 0xFF200400) == 0xF8200400) return ldraa_one_to_one(w, out);
  // LDAPR -> LDAR (64- and 32-bit).
  if ((w & 0xFFFFFC00) == 0xF8BFC000 || (w & 0xFFFFFC00) == 0xB8BFC000) {
    unsigned rn = (w >> 5) & 0x1F, rt = w & 0x1F;
    *out = (w & 0x40000000) ? (0xC8DFFC00 | (rn << 5) | rt)
                            : (0x88DFFC00 | (rn << 5) | rt);
    return true;
  }
  // LDAPUR/STLUR imm=0 plain W/X -> LDAR/STLR.
  if ((w & 0x3F200C00) == 0x19000000) {
    unsigned size = (w >> 30) & 0x3, opc = (w >> 22) & 0x3;
    if (!ldapur_valid(opc, size)) return false;
    int32_t imm9 = (int32_t)((w >> 12) & 0x1FF);
    if (imm9 & 0x100) imm9 -= 0x200;
    if (imm9 == 0 && opc <= 1 && size >= 2) {
      unsigned rn = (w >> 5) & 0x1F, rt = w & 0x1F;
      if (opc == 1) {
        *out = size == 3 ? (0xC8DFFC00 | (rn << 5) | rt)
                         : (0x88DFFC00 | (rn << 5) | rt);
      } else {
        *out = size == 3 ? (0xC89FFC00 | (rn << 5) | rt)
                         : (0x889FFC00 | (rn << 5) | rt);
      }
      return true;
    }
    return false;
  }
  return false;
}

namespace {

// ADD/SUB immediate (12-bit, no shift): add rd, rn, #imm / sub rd, rn, #imm.
// The caller guarantees 0 <= imm <= 4095.
uint32_t add_imm(unsigned rd, unsigned rn, unsigned imm) {
  return 0x91000000 | (imm << 10) | (rn << 5) | rd;
}
uint32_t sub_imm(unsigned rd, unsigned rn, unsigned imm) {
  return 0xD1000000 | (imm << 10) | (rn << 5) | rd;
}

// Emit `add s, rn, #off` (or the sub form for a negative off) into out,
// returning the word count. off is in [-4096, 4088] for LDRAA; the single
// out-of-range magnitude is -4096, which needs two SUBs (4095 + 1).
int emit_add_off(uint32_t* out, unsigned s, unsigned rn, int off) {
  if (off >= 0) {
    out[0] = add_imm(s, rn, (unsigned)off);
    return 1;
  }
  unsigned mag = (unsigned)(-off);
  if (mag <= 4095) {
    out[0] = sub_imm(s, rn, mag);
    return 1;
  }
  out[0] = sub_imm(s, rn, 4095);
  out[1] = sub_imm(s, s, mag - 4095);
  return 2;
}

// The LDAPUR/STLUR load/store for (opc, size), from base register `base`
// into/out of `rt`. Returns the word count (1, or 2 for a signed load,
// which needs LDARB/LDARH + SXTB/SXTH or LDAR + SXTW — there are no
// signed load-acquire instructions). Verified with the NDK assembler.
int emit_ldapur_access(uint32_t* out, unsigned opc, unsigned size, unsigned rt,
                       unsigned base) {
  static const uint32_t kLdar[4] = {0x08DFFC00, 0x48DFFC00, 0x88DFFC00, 0xC8DFFC00};
  static const uint32_t kStlr[4] = {0x089FFC00, 0x489FFC00, 0x889FFC00, 0xC89FFC00};
  if (opc == 0) {  // store
    out[0] = kStlr[size] | (base << 5) | rt;
    return 1;
  }
  if (opc == 2) {  // load SW: LDAR W + SXTW X
    out[0] = 0x88DFFC00 | (base << 5) | rt;
    out[1] = 0x93407C00 | (rt << 5) | rt;  // sxtw xt, wt
    return 2;
  }
  if (opc == 3) {  // load SB/SH: LDARB/LDARH + SXTB/SXTH
    out[0] = kLdar[size] | (base << 5) | rt;
    out[1] = size == 0 ? (0x13001C00 | (rt << 5) | rt)   // sxtb wt, wt
                       : (0x13003C00 | (rt << 5) | rt);  // sxth wt, wt
    return 2;
  }
  out[0] = kLdar[size] | (base << 5) | rt;  // unsigned load
  return 1;
}

// Emit the PACGA stub: `eor wd, wn, wm; lsl xd, xd, #32; b ret` — or,
// when Rm is SP, `mov xd, sp; eor wd, xd, wn; lsl xd, xd, #32; b ret`.
// Returns the word count, or 0 when the return branch is out of range.
int emit_pacga_stub(uint32_t w, uint64_t site, uint64_t stub, uint32_t* out) {
  unsigned rd = w & 0x1F, rn = (w >> 5) & 0x1F, rm = (w >> 16) & 0x1F;
  int n = 0;
  if (rm == 31) {
    out[n++] = 0x91000000 | (31 << 5) | rd;             // mov xd, sp
    out[n++] = 0x4A000000 | (rn << 16) | (rd << 5) | rd;  // eor wd, xd, wn
  } else {
    out[n++] = 0x4A000000 | (rm << 16) | (rn << 5) | rd;  // eor wd, wn, wm
  }
  out[n++] = 0xD3607C00 | (rd << 5) | rd;  // lsl xd, xd, #32
  uint32_t b = branch(stub + (uint64_t)n * 4, site + 4);
  if (b == 0) return 0;
  out[n++] = b;
  return n;
}

// Emit the LDAPUR/STLUR stub. Uniform shape, safe for any base (including
// SP) and any Rt: save a scratch on the stack, form the address in it,
// access through it, restore it, return. A scratch is needed to form the
// address (imm != 0) or to hold a discarded load result (a load to XZR
// still performs the access, for its fault behavior, but must not clobber
// a live register). With imm == 0 and a real destination, no scratch is
// needed at all. Returns the word count, or 0 when the return branch is
// out of range.
int emit_ldapur_stub(uint32_t w, uint64_t site, uint64_t stub, uint32_t* out) {
  unsigned rt = w & 0x1F, rn = (w >> 5) & 0x1F;
  unsigned size = (w >> 30) & 0x3, opc = (w >> 22) & 0x3;
  int32_t imm9 = (int32_t)((w >> 12) & 0x1FF);
  if (imm9 & 0x100) imm9 -= 0x200;
  bool is_load = (opc != 0);
  bool need_scratch = (imm9 != 0) || (is_load && rt == 31);
  int n = 0;
  unsigned base = rn;
  unsigned s = 0;
  if (need_scratch) {
    s = pick_scratch(rt, rn);
    out[n++] = 0xF81F0FE0 | s;  // str s, [sp, #-16]!
    if (imm9 != 0) {
      n += emit_add_off(out + n, s, rn, (int)imm9);
      base = s;
    }
  }
  unsigned dst = (is_load && rt == 31) ? s : rt;
  n += emit_ldapur_access(out + n, opc, size, dst, base);
  if (need_scratch) out[n++] = 0xF84107E0 | s;  // ldr s, [sp], #16
  uint32_t b = branch(stub + (uint64_t)n * 4, site + 4);
  if (b == 0) return 0;
  out[n++] = b;
  return n;
}

// Emit the LDRAA/LDRAB stub: form the address in a saved scratch, load
// the plain pointer, write the base back for pre-index, restore, return.
// Returns the word count, or 0 when the return branch is out of range.
int emit_ldraa_stub(uint32_t w, uint64_t site, uint64_t stub, uint32_t* out) {
  unsigned rt = w & 0x1F, rn = (w >> 5) & 0x1F;
  int offset = ldraa_offset(w);
  bool pre = (w & 0x800) != 0;
  unsigned s = pick_scratch(rt, rn);
  int n = 0;
  out[n++] = 0xF81F0FE0 | s;  // str s, [sp, #-16]!
  n += emit_add_off(out + n, s, rn, offset);
  out[n++] = 0xF9400000 | (s << 5) | rt;  // ldr rt, [s]
  if (pre) out[n++] = 0xAA0003E0 | (s << 16) | rn;  // mov xn, s
  out[n++] = 0xF84107E0 | s;  // ldr s, [sp], #16
  uint32_t b = branch(stub + (uint64_t)n * 4, site + 4);
  if (b == 0) return 0;
  out[n++] = b;
  return n;
}

}  // namespace

int isa_patch_emit_stub(uint32_t w, uint64_t site, uint64_t stub, uint32_t* out,
                        int max_words, bool fjcv_fast) {
  if (out == nullptr || max_words < 8) return 0;
  IsaPatchClass cls = isa_patch_classify(w);
  switch (cls) {
    case IsaPatchClass::kPacga:
      return emit_pacga_stub(w, site, stub, out);
    case IsaPatchClass::kLdapur:
    case IsaPatchClass::kStlur:
      return emit_ldapur_stub(w, site, stub, out);
    case IsaPatchClass::kLdraaStub:
      return emit_ldraa_stub(w, site, stub, out);
    case IsaPatchClass::kFjcvtzs:
      return isa_emit_fjcv_stub(w & 0x1F, (w >> 5) & 0x1F, site + 4, stub, out, fjcv_fast);
    default:
      return 0;  // 1:1 form, or not emulated
  }
}

// ---- NZCV gating for the fjcvtzs fast entry ----
// Same masks as fw/fjcv_nzcv_audit.py (the audit and the patcher must agree
// on what consumes NZCV, or the gate is meaningless).

bool isa_patch_nzcv_consumer(uint32_t w) {
  if ((w & 0xFF000010) == 0x54000000) return true;  // B.cond
  // CSEL/CSINC/CSINV/CSNEG: bits 28:21 = 11010100. (Do NOT also require
  // bits 11:10 == 01: that only matches CSINC/CSNEG; CSEL/CSINV have
  // op2 == 00 — the assembler proves csel w2, w1, wzr, ne = 0x1A9F1022.)
  if (((w >> 21) & 0xFF) == 0xD4) return true;  // CSEL family
  if (((w >> 21) & 0xFF) == 0xD0) return true;      // ADC/SBC/ADCS/SBCS (read C)
  if (((w >> 21) & 0xFF) == 0xD2) return true;      // CCMP/CCMN
  // FCCMP/FCCMPE and FCSEL (V31): they read NZCV through their condition,
  // but bits 28:21 are 0xF1 (S) / 0xF3 (D) / 0xF7 (H), not 0xD4/0xD0/0xD2.
  // Bits 28:21 alone also match FMOV/FADD/FCMP/... (the whole scalar FP
  // group), so the op2 field (bits 11:10) is what singles them out: 01 is
  // the conditional compare, 11 the conditional select — no other
  // instruction in this bucket has either (verified with the assembler:
  // fccmp d0, d1, #0, eq = 0x1E610400, fccmpe s0, s1, #0, eq = 0x1E210410,
  // fccmp h0, h1, #0, eq = 0x1EE10400, fcsel d0, d1, d2, eq = 0x1E620C20,
  // while fmov/fadd/fcmp/fcvt all have bits 11:10 == 00 or 10).
  unsigned fp = (w >> 21) & 0xFF;
  if ((fp == 0xF1 || fp == 0xF3 || fp == 0xF7) &&
      (((w >> 10) & 0x3) == 0x1 || ((w >> 10) & 0x3) == 0x3))
    return true;
  if ((w & 0xFFFFFFE0) == 0xD53B4200) return true;   // MRS NZCV
  return false;
}

bool isa_patch_nzcv_setter(uint32_t w) {
  if ((w & 0xFFFFFFE0) == 0xD51B4200) return true;   // MSR NZCV
  if ((w & 0xFFFFFC00) == 0x1E7E0000) return true;   // fjcvtzs (sets NZCV)
  // ADDS/SUBS/CMP/CMN, immediate or shifted register: S is bit 29, and
  // bits 28:24 are 10001 (immediate) or 01011 (shifted register).
  unsigned grp = (w >> 24) & 0x1F;
  if ((grp == 0x11 || grp == 0x0B) && (w & 0x20000000)) return true;
  // ANDS/TST, immediate (top byte F2/72) or shifted register (EA/6A).
  unsigned top = (w >> 24) & 0xFF;
  if (top == 0xF2 || top == 0x72 || top == 0xEA || top == 0x6A) return true;
  return false;
}

bool isa_patch_fjcv_fast_ok(const uint32_t* after, int nwords) {
  if (after == nullptr || nwords <= 0) return false;
  for (int i = 0; i < nwords; ++i) {
    uint32_t w = after[i];
    if (isa_patch_nzcv_consumer(w)) return false;
    if (isa_patch_nzcv_setter(w)) return true;
    // CBZ/CBNZ/TBZ/TBNZ (V31): conditional branches that do not read NZCV
    // — but the fall-through is not the only path, so a setter after them
    // does not kill the flags on the taken path, and a consumer at the
    // branch target would read the fast entry's wrong flags. Unknown:
    // no fast entry (the plain stub is always correct).
    if ((w & 0x7E000000) == 0x34000000) return false;  // CBZ/CBNZ
    if ((w & 0x7E000000) == 0x36000000) return false;  // TBZ/TBNZ
    // Unconditional control transfer: straight-line flow ends here, the
    // flags are not consumed on this path. B/BL share bits 30:26, so the
    // mask must include bit 31 to tell them apart.
    if ((w & 0xFC000000) == 0x14000000) return true;  // B
    if ((w & 0xFC000000) == 0x94000000) return true;  // BL
    if ((w & 0xFFFFFC1F) == 0xD65F0000) return true;  // RET
  }
  return false;  // window ended with neither: conservative, no fast entry
}

namespace {

// ---- fjcvtzs stub generator (a port of tools/fwprep/fjcv_stub.go) ----

enum FjcvLabel { L_ZERO = 0, L_SHL, L_SIGN, L_PUT, L_DONE, L_SHIFT, L_DOLSR, L_BIGE, L_SLOWBODY, L_ZERO_INV, L_ZERO_SUB, L_ZERO_INEX, L_BIGLSR, L_SETEXC };

struct FjcvBuilder {
  uint32_t words[96];
  int n = 0;
  int labels[14];
  struct Fixup {
    int at, label, kind;  // kind 0: `b` (26-bit); kind 1: `b.cond`/`cbz` (19-bit)
  } fixups[32];
  int nfixups = 0;
  void emit(uint32_t w) { words[n++] = w; }
  void mark(int l) { labels[l] = n; }
  void branch(int l) {
    fixups[nfixups++] = {n, l, 0};
    words[n++] = 0x14000000;
  }
  void branch_cond(uint32_t cond, int l) {
    fixups[nfixups++] = {n, l, 1};
    words[n++] = 0x54000000 | cond;
  }
  void cbz(uint32_t rt, int l) {
    fixups[nfixups++] = {n, l, 1};
    words[n++] = 0xB4000000 | rt;
  }
  bool build() {
    for (int i = 0; i < nfixups; ++i) {
      int to = labels[fixups[i].label];
      if (to < 0) return false;
      int off = to - fixups[i].at;
      if (fixups[i].kind == 0) {
        if (off < -(1 << 25) || off >= (1 << 25)) return false;
        words[fixups[i].at] |= (uint32_t)off & 0x3FFFFFF;
      } else {
        if (off < -(1 << 18) || off >= (1 << 18)) return false;
        words[fixups[i].at] |= ((uint32_t)off & 0x7FFFF) << 5;
      }
    }
    return true;
  }
};

}  // namespace

int isa_emit_fjcv_stub(unsigned rd, unsigned rn, uint64_t ret_addr, uint64_t stub_addr,
                       uint32_t* out, bool fast_entry) {
  if (out == nullptr) return 0;
  unsigned scr[4];
  int nscr = 0;
  static const unsigned kCands[] = {16, 17, 15, 14, 13, 12, 11, 10, 9};
  for (unsigned r : kCands) {
    if (r != rd && nscr < 4) scr[nscr++] = r;
  }
  unsigned a = scr[0], b = scr[1], c = scr[2], d = scr[3];
  uint32_t rd32 = rd;
  FjcvBuilder w;
  for (int i = 0; i < 14; ++i) w.labels[i] = -1;
  if (fast_entry) {
    // JSC fast entry (a port of fjcvFastEntry in tools/fwprep/fjcv_stub.go):
    // fcvtzs Xd, Dn; cmp Xd, Wd, sxtw; b.ne LslowBody; b retAddr. The MOV
    // is elided (the int64 temporary is Xd itself). The b.ne target is
    // the slow body, marked below; the b retAddr is computed from the
    // entry's position, like the slow body's final branch.
    w.emit(0x9E780000 | (rn << 5) | rd32);               // fcvtzs Xd, Dn
    w.emit(0xEB20C000 | (rd32 << 16) | (rd32 << 5) | 31);  // cmp Xd, Wd, sxtw
    w.branch_cond(0x1, L_SLOWBODY);                        // b.ne LslowBody
    uint32_t br = branch(stub_addr + 3 * 4, ret_addr);
    if (br == 0) return 0;
    w.emit(br);                                            // b retAddr
  }
  w.mark(L_SLOWBODY);
  w.emit(0xA9BF0000 | (b << 10) | (31 << 5) | a);              // stp a, b, [sp, #-16]!
  w.emit(0xA9BF0000 | (d << 10) | (31 << 5) | c);              // stp c, d, [sp, #-16]!
  w.emit(0x9E660000 | (rn << 5) | a);                          // fmov a, Dn
  w.emit(0xD3400000 | (52 << 16) | (62 << 10) | (a << 5) | b);  // ubfx b, a, #52, #11
  w.emit(0xF1000000 | (0x7FF << 10) | (b << 5) | 31);           // cmp b, #0x7FF
  w.branch_cond(0x0, L_ZERO_INV);                              // b.eq LzeroInv (NaN/Inf: Invalid)
  w.cbz(b, L_ZERO_SUB);                                        // cbz b, LzeroSub (subnormal/zero)
  w.emit(0xD1000000 | (1023 << 10) | (b << 5) | b);             // sub b, b, #1023
  w.emit(0xF1000000 | (b << 5) | 31);                          // cmp b, #0
  w.branch_cond(0xB, L_ZERO_INEX);                             // b.lt LzeroInex (|x| < 1: Inexact)
  w.emit(0xF1000000 | (84 << 10) | (b << 5) | 31);              // cmp b, #84
  w.branch_cond(0xA, L_ZERO_INV);                              // b.ge LzeroInv (multiple of 2^32: Invalid)
  w.emit(0xD3400000 | (51 << 10) | (a << 5) | c);               // ubfx c, a, #0, #52
  w.emit(0xEA00001F | (a << 16) | (a << 5));                    // tst a, a
  w.emit(0x9A9F57E0 | a);                                       // cset a, mi
  w.emit(0xB2000000 | (1 << 22) | (12 << 16) | (c << 5) | c);   // orr c, c, #2^52
  w.emit(0xF1000000 | (52 << 10) | (b << 5) | 31);              // cmp b, #52
  w.branch_cond(0xC, L_SHL);                                   // b.gt Lshl
  w.emit(0xF1000000 | (32 << 10) | (b << 5) | 31);              // cmp b, #32
  w.branch_cond(0xA, L_BIGE);                                  // b.ge LbigE
  w.mark(L_SHIFT);
  w.emit(0xCB0003E0 | (b << 16) | b);                           // neg b, b
  w.emit(0x91000000 | (52 << 10) | (b << 5) | b);               // add b, b, #52
  w.emit(0xD2800020 | d);                                      // mov d, #1
  w.emit(0x9AC02000 | (b << 16) | (d << 5) | d);                // lsl d, d, b
  w.emit(0xD1000000 | (1 << 10) | (d << 5) | d);                // sub d, d, #1
  w.emit(0xEA00001F | (d << 16) | (c << 5));                    // tst c, d
  w.emit(0x9A9F17E0 | d);                                       // cset d, eq
  w.mark(L_DOLSR);
  w.emit(0x9AC02400 | (b << 16) | (c << 5) | c);                // lsr c, c, b
  w.emit(0xF1000000 | (21 << 10) | (b << 5) | 31);              // cmp b, #21
  w.branch_cond(0x1, L_SETEXC);                                // b.ne LsetExc (e != 31)
  w.emit(0xF2407800 | (c << 5) | 31);                           // tst c, #0x7fffffff
  w.emit(0x9A800000 | (31 << 16) | (d << 5) | d);               // csel d, d, xzr, eq
  w.emit(0x8A000000 | (a << 16) | (d << 5) | d);                // and d, d, a
  // FPSR for e == 31 (magnitude is in [2^31, 2^32), so the value is out
  // of int32 range iff the magnitude is above 2^31, or is 2^31 with a
  // positive sign): Invalid in either case, else Inexact iff inexact,
  // else nothing. The tst flags survive the csel/and (neither sets
  // flags), so b.ne below still tests magnitude == 2^31.
  w.emit(0xD2800020 | b);                                      // mov b, #1 (Invalid)
  w.branch_cond(0x1, L_SIGN);                                  // b.ne Lsign (magnitude > 2^31)
  w.cbz(a, L_SIGN);                                            // cbz a, Lsign (positive: Invalid)
  w.emit(0xD2800200 | b);                                      // mov b, #0x10 (Inexact)
  w.cbz(d, L_SIGN);                                            // cbz d, Lsign (inexact)
  w.emit(0xD2800000 | b);                                      // mov b, #0 (exact)
  w.branch(L_SIGN);
  w.mark(L_SHL);
  w.emit(0xD2800000 | d);                                      // mov d, #0
  w.emit(0xD1000000 | (52 << 10) | (b << 5) | b);               // sub b, b, #52
  w.emit(0x9AC02000 | (b << 16) | (c << 5) | c);                // lsl c, c, b
  w.emit(0xD2800020 | b);                                      // mov b, #1 (Invalid)
  w.branch(L_SIGN);
  w.mark(L_SIGN);
  w.cbz(a, L_PUT);                                              // cbz a, Lput
  w.emit(0x2A0003E0 | (c << 16) | rd32);                        // mov Wd, Wc
  w.emit(0x4B0003E0 | (rd32 << 16) | rd32);                     // neg Wd, Wd
  w.branch(L_DONE);
  w.mark(L_PUT);
  w.emit(0x2A0003E0 | (c << 16) | rd32);                        // mov Wd, Wc
  w.mark(L_DONE);
  w.emit(0xD3400000 | (34 << 16) | (33 << 10) | (d << 5) | d);  // lsl d, d, #30
  w.emit(0xD51B4200 | d);                                      // msr nzcv, d
  // Accumulate the FPSR exception bits (b, set by each path; 0 when the
  // conversion is exact). d is dead after the msr nzcv.
  w.emit(0xD53B4420 | d);                                      // mrs d, fpsr
  w.emit(0xAA000000 | (b << 16) | (d << 5) | d);                // orr d, d, b
  w.emit(0xD51B4420 | d);                                      // msr fpsr, d
  w.emit(0xA8C10000 | (d << 10) | (31 << 5) | c);               // ldp c, d, [sp], #16
  w.emit(0xA8C10000 | (b << 10) | (31 << 5) | a);               // ldp a, b, [sp], #16
  uint64_t ret = stub_addr + (uint64_t)w.n * 4;
  uint32_t br = branch(ret, ret_addr);
  if (br == 0) return 0;
  w.emit(br);  // b retAddr
  w.mark(L_ZERO);
  w.emit(0xF1000000 | (a << 5) | 31);                           // cmp a, #0
  w.emit(0x9A9F17E0 | d);                                       // cset d, eq
  w.emit(0x52800000 | rd32);                                    // mov Wd, #0
  w.branch(L_DONE);
  w.mark(L_BIGE);
  w.emit(0xD2800000 | d);                                      // mov d, #0
  w.emit(0xCB0003E0 | (b << 16) | b);                           // neg b, b
  w.emit(0x91000000 | (52 << 10) | (b << 5) | b);               // add b, b, #52
  w.branch(L_BIGLSR);
  w.mark(L_BIGLSR);
  w.emit(0x9AC02400 | (b << 16) | (c << 5) | c);                // lsr c, c, b
  w.emit(0xD2800020 | b);                                      // mov b, #1 (Invalid)
  w.branch(L_SIGN);
  // FPSR exception entries for the early branches (b is the exception
  // at Ldone; each entry sets it, then falls into Lzero, where d is
  // the exact flag and Wd is 0).
  w.mark(L_ZERO_INV);
  w.emit(0xD2800020 | b);                                      // mov b, #1 (Invalid)
  w.branch(L_ZERO);
  w.mark(L_ZERO_SUB);
  w.emit(0xD3400000 | (0 << 16) | (51 << 10) | (a << 5) | c);   // ubfx c, a, #0, #52
  w.cbz(c, L_ZERO);                                            // cbz c, Lzero (±0.0: b is 0 already)
  // Subnormal: InputDenormal if FPCR.FZ flushes it, else Inexact.
  w.emit(0xD53B4400 | c);                                      // mrs c, fpcr
  w.emit(0xD3400000 | (24 << 16) | (24 << 10) | (c << 5) | c);  // ubfx c, c, #24, #1 (FZ)
  w.emit(0xEA00001F | (c << 16) | (c << 5));                    // tst c, c
  w.emit(0xD2801000 | b);                                      // mov b, #0x80 (InputDenormal)
  w.emit(0xD2800200 | c);                                      // mov c, #0x10 (Inexact)
  w.emit(0x9A800000 | (c << 16) | (1 << 12) | (b << 5) | b);    // csel b, b, c, ne
  w.branch(L_ZERO);
  w.mark(L_ZERO_INEX);
  w.emit(0xD2800200 | b);                                      // mov b, #0x10 (Inexact)
  w.branch(L_ZERO);
  // LsetExc (e != 31, Lshift path): b = Inexact iff inexact, else 0.
  // d is the exact flag (0/1): b = 0x10 - (d << 4).
  w.mark(L_SETEXC);
  w.emit(0xD2800200 | b);                                      // mov b, #0x10
  w.emit(0xCB000000 | (d << 16) | (4 << 10) | (b << 5) | b);    // sub b, b, d, lsl #4
  w.branch(L_SIGN);
  if (!w.build()) return 0;
  if (w.n != (fast_entry ? 89 : 85)) return 0;  // layout drift
  memcpy(out, w.words, (size_t)w.n * 4);
  return w.n;
}

namespace {

// ---- patch table: one slot per patched site, pre-allocated ----

struct PatchEntry {
  std::atomic<uint64_t> pc{0};     // 0 = empty; a slot is bound to its pc for life
  std::atomic<uint32_t> state{0};  // 0 unpatched, 1 original published (patch in
                                   // flight), 2 patched, 3 claiming
  uint32_t orig = 0;               // word the site had when it was patched
  uint32_t patched = 0;            // word written at the site (B or 1:1)
  uint64_t stub = 0;               // arena address of the stub (0 for 1:1)
  uint8_t cls = 0;
};

// 65536 entries (was 8192 in V42, 1024 before that): the table is NOT
// what filled up on the pf3.8.3 boot — the probe window did. Measured
// with the exact hash + probe below, on realistic address patterns
// (uniform random, per-function clusters, a main-exe + cache + JIT mix):
// the 16-slot window fails with only ~2200-4600 distinct sites in the
// table (27-56% load), while the table itself still has thousands of
// free slots. The boot log proved it: 18 "table full" lines from 18
// different processes, all with the table well under 8192 entries.
// Two compounding causes:
//   - The table is per-process but INHERITED: every guest process is a
//     host fork of the supervisor (which runs launchd in place), so
//     every daemon starts life with launchd's entries already in its
//     table, and exec_image never cleared them — a process that execs
//     (xpcproxy -> service is two images) keeps the previous image's
//     sites forever. isa_patch_reset() below fixes that half: an exec
//     is a fresh code address space, so the table starts empty again.
//   - Linear probing clusters: with a 16-slot cap, any run of 16
//     occupied slots rejects every new site hashing into it, long
//     before the table is full. The probe below is now unbounded (it
//     scans to the first empty slot, or the whole table when truly
//     full), so a site is only left unpatched when the table really
//     holds 65536 distinct sites — >14x the measured window-failure
//     point, and far above any plausible per-image demand (a few
//     thousand sites: launchd's inherited entries plus the image's own
//     faulting sites plus JIT churn since exec).
// 65536 entries is 8x the old table for 8x the headroom at ~2 MiB of
// pre-allocated BSS (32 bytes per entry; untouched pages stay shared
// zero pages across fork, only the slots a process actually uses are
// faulted in).
constexpr int kPatchTableBits = 16;
constexpr int kPatchTableSize = 1 << kPatchTableBits;
PatchEntry g_patch_table[kPatchTableSize];

// Counters for the next boot's dump (isa_patch_stats_log): how many
// slots are really used, the longest probe seen, and how many times the
// table was truly full. The pf3.8.3 boot had none of these, so the only
// evidence was the "table full" line — which could not tell a full
// table from a full probe window.
std::atomic<uint64_t> g_patch_used{0};
std::atomic<uint32_t> g_probe_max{0};
std::atomic<uint64_t> g_probe_failures{0};

// Set the first time the table is truly full, so the boot log says so
// once per process (each forked guest process has its own copy: 18
// lines in the pf3.8.3 log meant 18 processes hit the window, not one
// process logging 18 times). Cleared by isa_patch_reset().
std::atomic<bool> g_patch_full_logged{false};

uint32_t patch_hash(uint64_t pc) {
  uint64_t h = (pc >> 2) * 0x9E3779B97F4A7C15ULL;
  return (uint32_t)(h >> (64 - kPatchTableBits)) & (kPatchTableSize - 1);
}

// The probe length of the last patch_find, for the max-probe counter.
void note_probe(int len) {
  uint32_t prev = g_probe_max.load(std::memory_order_relaxed);
  while ((uint32_t)len > prev &&
         !g_probe_max.compare_exchange_weak(prev, (uint32_t)len, std::memory_order_relaxed)) {
  }
}

// Find the slot for pc, claiming it when create is set. nullptr only
// when the table is truly full (every slot occupied): the probe scans
// to the first empty slot, with no window cap — a cap fails on
// clustering long before the table fills (see the table comment).
PatchEntry* patch_find(uint64_t pc, bool create) {
  uint32_t idx = patch_hash(pc);
  for (int i = 0; i < kPatchTableSize; ++i) {
    PatchEntry* e = &g_patch_table[(idx + i) & (kPatchTableSize - 1)];
    uint64_t epc = e->pc.load(std::memory_order_acquire);
    if (epc == pc) {
      note_probe(i + 1);
      return e;
    }
    if (epc == 0) {
      if (!create) {
        note_probe(i + 1);
        return nullptr;
      }
      uint64_t expect = 0;
      if (e->pc.compare_exchange_strong(expect, pc, std::memory_order_acq_rel)) {
        g_patch_used.fetch_add(1, std::memory_order_relaxed);
        note_probe(i + 1);
        return e;
      }
      if (e->pc.load(std::memory_order_acquire) == pc) {
        note_probe(i + 1);
        return e;
      }
    }
  }
  // The table is truly full: say so once per process, so a boot that
  // stops patching new sites is visible instead of silently slow.
  // (V42's line said the same thing, but it fired on a full 16-slot
  // probe window with the table half empty.)
  g_probe_failures.fetch_add(1, std::memory_order_relaxed);
  if (!g_patch_full_logged.exchange(true, std::memory_order_relaxed))
    logf("ikernel: isa patch table full (%d entries): site %#llx stays unpatched",
         kPatchTableSize, static_cast<unsigned long long>(pc));
  return nullptr;
}

// ---- stub arenas: 1 MiB RWX mappings near the JIT heap ----

struct PatchArena {
  std::atomic<uint64_t> base{0};
  std::atomic<uint64_t> used{0};
};

constexpr uint64_t kArenaSize = 1 << 20;
constexpr int kMaxArenas = 8;
PatchArena g_arenas[kMaxArenas];

// Bump-allocate `bytes` in an arena whose base is already published.
// 0 when the arena is full.
uint64_t arena_alloc_in(PatchArena* a, uint64_t bytes) {
  for (;;) {
    uint64_t off = a->used.load(std::memory_order_relaxed);
    if (off + bytes > kArenaSize) return 0;
    if (a->used.compare_exchange_weak(off, off + bytes, std::memory_order_relaxed)) {
      return a->base.load(std::memory_order_relaxed) + off;
    }
  }
}

// Allocate `bytes` in an arena within +-120 MiB of site_pc (the B range
// is +-128 MiB; the 8 MiB margin leaves room for the stub's own return
// branch). 0 when no arena can serve the site.
uint64_t arena_alloc(uint64_t site_pc, uint64_t bytes) {
  for (int i = 0; i < kMaxArenas; ++i) {
    uint64_t base = g_arenas[i].base.load(std::memory_order_acquire);
    if (base == 0) continue;
    int64_t d = (int64_t)site_pc - (int64_t)base;
    if (d < -(120 << 20) || d >= (120 << 20)) continue;
    uint64_t at = arena_alloc_in(&g_arenas[i], bytes);
    if (at != 0) return at;
  }
  // No arena in range (or all full): map a new one near the site.
  static const int64_t kOffsets[] = {-(64 << 20), (64 << 20), -(16 << 20),
                                     (16 << 20), -(120 << 20), (120 << 20)};
  uint64_t page = site_pc & ~0xFFFULL;
  for (int64_t off : kOffsets) {
    uint64_t hint = (uint64_t)((int64_t)page + off);
    void* p = mmap(reinterpret_cast<void*>(hint), kArenaSize,
                   PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) continue;
    uint64_t base = (uint64_t)p;
    for (int i = 0; i < kMaxArenas; ++i) {
      uint64_t expect = 0;
      if (g_arenas[i].base.compare_exchange_strong(expect, base,
                                                   std::memory_order_acq_rel)) {
        return arena_alloc_in(&g_arenas[i], bytes);
      }
    }
    munmap(p, kArenaSize);  // no slot free
    return 0;
  }
  // Last resort: anywhere, if it happens to be in range.
  void* p = mmap(nullptr, kArenaSize, PROT_READ | PROT_WRITE | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p != MAP_FAILED) {
    uint64_t base = (uint64_t)p;
    int64_t d = (int64_t)site_pc - (int64_t)base;
    if (d >= -(120 << 20) && d < (120 << 20)) {
      for (int i = 0; i < kMaxArenas; ++i) {
        uint64_t expect = 0;
        if (g_arenas[i].base.compare_exchange_strong(expect, base,
                                                     std::memory_order_acq_rel)) {
          return arena_alloc_in(&g_arenas[i], bytes);
        }
      }
    }
    munmap(p, kArenaSize);
  }
  return 0;
}

// ---- V1: the page a patch writes to, and who else is writing it ----

// One /proc/self/maps line, for host_page_prot below. thread_local so the
// signal-handler path (patch_write_word) spends no altstack on it — the
// same shape as memobj.cpp's visit_maps, which already reads the maps
// from the SIGSEGV handler (open/read are async-signal-safe).
thread_local char g_maps_chunk[4096];
thread_local char g_maps_line[256];

// The host protection of the VMA containing addr (PROT_READ|PROT_EXEC
// when there is none). Only the address range and the permission letters
// are parsed; the rest of the line is skipped. The lines are sorted by
// address, so the first one past addr decides.
int host_page_prot(uint64_t addr) {
  int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return PROT_READ | PROT_EXEC;
  int prot = PROT_READ | PROT_EXEC;
  size_t ll = 0;
  bool done = false;
  ssize_t got;
  auto parse_line = [&]() {
    g_maps_line[ll] = 0;
    ll = 0;
    unsigned long long lo = 0, hi = 0;
    char perms[8] = {};
    if (sscanf(g_maps_line, "%llx-%llx %7s", &lo, &hi, perms) < 3) return;
    if (hi <= addr) return;
    if (lo <= addr) {
      prot = (perms[0] == 'r' ? PROT_READ : 0) | (perms[1] == 'w' ? PROT_WRITE : 0) |
             (perms[2] == 'x' ? PROT_EXEC : 0);
    }
    done = true;  // first mapping past addr: addr is in it or in a gap
  };
  while (!done && (got = read(fd, g_maps_chunk, sizeof g_maps_chunk)) > 0) {
    for (ssize_t i = 0; i < got && !done; ++i) {
      if (g_maps_chunk[i] != '\n') {
        if (ll < sizeof g_maps_line - 1) g_maps_line[ll++] = g_maps_chunk[i];
        continue;
      }
      parse_line();
    }
  }
  if (!done && ll > 0) parse_line();
  close(fd);
  return prot;
}

// One try-lock per page hash: two threads patching different sites on the
// same page must not interleave mprotect(RWX) -> store -> mprotect(RX);
// the loser's store would fault on the page the winner already restored
// (the V1 host SIGSEGV that killed the boot twice). Best-effort: a patch
// skipped under contention is retried on the next fault at that site (the
// site keeps trapping until patched). A single try, never a spin, so the
// signal handler can never block on it; re-entry on the same thread just
// skips the patch.
constexpr int kPatchPageLocks = 64;
std::atomic<uint32_t> g_patch_page_locks[kPatchPageLocks]{};

bool patch_page_try_lock(uint64_t page) {
  uint32_t idx = patch_hash(page) & (kPatchPageLocks - 1);
  return g_patch_page_locks[idx].exchange(1, std::memory_order_acquire) == 0;
}

void patch_page_unlock(uint64_t page) {
  uint32_t idx = patch_hash(page) & (kPatchPageLocks - 1);
  g_patch_page_locks[idx].store(0, std::memory_order_release);
}

// Write one word at pc: save the page's protection, mprotect RWX, store
// through the guarded copy, restore the saved protection, clear_cache.
// Deliberately NOT vm::write_code: its prepare_write takes memobj's
// spinlock, which a SA_NODEFER handler must never take.
//   - The guarded copy (V1) turns a store that faults — the page restored
//     by another thread's patch, unmapped under us — into a plain false
//     instead of a host SIGSEGV killing the process. The address is a
//     guest code address the caller already range-checked (emulate_sigill),
//     so the bare guarded copy is the right tool here, not copyin/copyout.
//   - The saved protection (V1) matters because the page may be RW/RWX (a
//     JIT page the guest is still writing): restoring RX unconditionally
//     would fault the JIT's next write to it.
bool patch_write_word(uint64_t pc, uint32_t word) {
  uint64_t page = pc & ~0xFFFULL;
  if (!patch_page_try_lock(page)) return false;
  int orig_prot = host_page_prot(page);
  bool ok = false;
  if (mprotect(reinterpret_cast<void*>(page), 0x1000,
               PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
    ok = guestmem::detail::copy_guarded(reinterpret_cast<void*>(pc), &word, 4);
    // Restore the saved protection even when the store failed: the page
    // was RWX only for the store, and a failed restore leaves it RWX,
    // which is still correct, just less protected. Do not fail the patch
    // for it.
    mprotect(reinterpret_cast<void*>(page), 0x1000, orig_prot);
  }
  patch_page_unlock(page);
  if (ok) {
    __builtin___clear_cache(reinterpret_cast<char*>(pc),
                            reinterpret_cast<char*>(pc) + 4);
  }
  return ok;
}

// ---- counters: per class, patched sites, top-N PCs ----

std::atomic<uint64_t> g_total{0};
std::atomic<uint64_t> g_count[static_cast<size_t>(IsaPatchClass::kCount)]{};
std::atomic<uint64_t> g_patched[static_cast<size_t>(IsaPatchClass::kCount)]{};

struct TopEntry {
  std::atomic<uint64_t> pc{0};
  std::atomic<uint64_t> count{0};
  std::atomic<uint32_t> cls{0};
};
TopEntry g_top[32];

void top_note(uint64_t pc, IsaPatchClass cls) {
  for (int i = 0; i < 32; ++i) {
    if (g_top[i].pc.load(std::memory_order_relaxed) == pc) {
      g_top[i].count.fetch_add(1, std::memory_order_relaxed);
      return;
    }
  }
  for (int i = 0; i < 32; ++i) {
    uint64_t expect = 0;
    if (g_top[i].pc.compare_exchange_strong(expect, pc, std::memory_order_relaxed)) {
      g_top[i].cls.store((uint32_t)cls, std::memory_order_relaxed);
      g_top[i].count.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    if (g_top[i].pc.load(std::memory_order_relaxed) == pc) {
      g_top[i].count.fetch_add(1, std::memory_order_relaxed);
      return;
    }
  }
  // Table full: best-effort, the fault is still counted per class.
}

const char* class_name(IsaPatchClass cls) {
  switch (cls) {
    case IsaPatchClass::kPac: return "pac";
    case IsaPatchClass::kPacga: return "pacga";
    case IsaPatchClass::kBrAuth: return "brauth";
    case IsaPatchClass::kLdraa: return "ldraa";
    case IsaPatchClass::kLdraaStub: return "ldraa-stub";
    case IsaPatchClass::kLdapur: return "ldapur";
    case IsaPatchClass::kStlur: return "stlur";
    case IsaPatchClass::kFjcvtzs: return "fjcvtzs";
    case IsaPatchClass::kLdapr: return "ldapr";
    default: return "other";
  }
}

}  // namespace

// An exec replaces the process's code image: the sites the old image
// patched are gone (its pages are unmapped by the new mapping), so the
// table, the log-once flag and the counters start empty again. Called
// from proc::exec_image, next to the other per-image resets
// (iosurface::reset, gpu::reset, loader::reset_and_map_shared_cache).
// The stub arenas are NOT reset: their memory stays mapped and usable
// (new images load at the same fixed addresses, so an old arena is
// still in range of the new image's sites), and unmapping them could
// fault a stray thread of the old image — threads::kill_others() is
// still a no-op stub, so a concurrent in-flight patch during an execve
// is possible. The race is narrow (a patcher that already claimed a
// slot while this loop zeroes it) and its outcome is bounded: the
// entry comes back with pc == 0 and state 1, 2 or 3, and the next claim of
// that slot reopens it when the live word disagrees — one site stays
// unpatched, the same class of failure the JIT-rewrite handling in
// isa_patch_site already tolerates. Without the reset, every exec
// leaves ALL of the previous image's entries (with their stale orig
// words) in the table forever, which is what filled the pf3.8.3 boot's
// tables through inheritance in the first place.
void isa_patch_reset() {
  for (int i = 0; i < kPatchTableSize; ++i) {
    PatchEntry* e = &g_patch_table[i];
    e->pc.store(0, std::memory_order_relaxed);
    e->state.store(0, std::memory_order_relaxed);
    e->orig = 0;
    e->patched = 0;
    e->stub = 0;
    e->cls = 0;
  }
  g_patch_full_logged.store(false, std::memory_order_relaxed);
  g_patch_used.store(0, std::memory_order_relaxed);
  g_probe_max.store(0, std::memory_order_relaxed);
  g_probe_failures.store(0, std::memory_order_relaxed);
  g_total.store(0, std::memory_order_relaxed);
  for (size_t i = 0; i < static_cast<size_t>(IsaPatchClass::kCount); ++i) {
    g_count[i].store(0, std::memory_order_relaxed);
    g_patched[i].store(0, std::memory_order_relaxed);
  }
  for (int i = 0; i < 32; ++i) {
    g_top[i].pc.store(0, std::memory_order_relaxed);
    g_top[i].count.store(0, std::memory_order_relaxed);
    g_top[i].cls.store(0, std::memory_order_relaxed);
  }
}

void isa_patch_count(uint64_t pc, uint32_t insn, bool emulated) {
  (void)emulated;  // unemulated faults count under kOther
  IsaPatchClass cls = isa_patch_classify(insn);
  g_total.fetch_add(1, std::memory_order_relaxed);
  g_count[static_cast<size_t>(cls)].fetch_add(1, std::memory_order_relaxed);
  top_note(pc, cls);
}

bool isa_patch_site(uint64_t pc, uint32_t insn) {
  IsaPatchClass cls = isa_patch_classify(insn);
  if (cls == IsaPatchClass::kOther) return false;
  PatchEntry* e = patch_find(pc, true);
  if (e == nullptr) return false;
  // Already patched? Verify the patch is still the live word: the JIT
  // may have rewritten the site since. A stale fetch just returns true.
  if (e->state.load(std::memory_order_acquire) == 2) {
    uint32_t live = 0;
    // Guarded re-read (V10): the page may have gone away under us; an
    // unreadable live word reopens the site instead of faulting.
    bool read = guestmem::detail::copy_guarded(&live, reinterpret_cast<void*>(pc), 4);
    if (read && live == e->patched) return true;
    e->state.store(0, std::memory_order_release);  // code changed, or unreadable: reopen
  }
  // Claim the site (state 3, "claiming"): only the claimer writes the
  // original word below, so concurrent patchers of the same site can
  // never publish different words for it.
  uint32_t expect_state = 0;
  if (!e->state.compare_exchange_strong(expect_state, 3, std::memory_order_acq_rel)) {
    return false;  // another thread is patching, or just patched it
  }
  // Re-read the live word: patching a translation of stale code would
  // resurrect code the JIT already replaced.
  uint32_t live = 0;
  if (!guestmem::detail::copy_guarded(&live, reinterpret_cast<void*>(pc), 4)) {
    e->state.store(0, std::memory_order_release);
    return false;
  }
  if (live != insn) {
    e->state.store(0, std::memory_order_release);
    return false;
  }
  e->orig = insn;
  e->cls = (uint8_t)cls;
  // Publish the original word (state 1) BEFORE the patched word is
  // stored: a thread faulting on the stale pre-patch word (its icache
  // still holds it) while this patch is in flight reads the live word
  // — already the patched one once the store lands — and retries with
  // the original from isa_patch_orig. Until this fix the original was
  // only visible at state 2, after the store and the icache flush, so
  // the retry declined in the window between the store and the flush
  // and the process died on the SIGILL (idroid-dns / securityd,
  // pf3.8.3 and pf3.8.5, braa x16, x17 at their __auth_stubs). The
  // release store pairs with the reader's acquire load of the state,
  // so the word is visible as soon as state 1 is.
  e->state.store(1, std::memory_order_release);
  bool ok = false;
  uint32_t one = 0;
  if (isa_patch_one_to_one(insn, &one)) {
    ok = patch_write_word(pc, one);
    if (ok) {
      e->patched = one;
      e->stub = 0;
    }
  } else {
    // Stub form: reserve the worst case (96 words) in an arena, emit the
    // stub there, flush it, then patch the site to branch to it. The
    // unused tail of the reservation is wasted, not reused. For fjcvtzs
    // the stub gets the fast entry only when the NZCV gate allows it:
    // scan the words after the site (same page only, up to 4) for an
    // NZCV consumer before any setter — a consumer means the plain stub
    // (correct NZCV); unreadable words mean the plain stub too.
    bool fjcv_fast = false;
    if (cls == IsaPatchClass::kFjcvtzs) {
      uint64_t page_end = (pc & ~0xFFFULL) + 0x1000;
      int avail = (int)((page_end - (pc + 4)) / 4);
      if (avail > 4) avail = 4;
      if (avail > 0) {
        uint32_t after[4];
        // Guarded read (V10): unreadable words mean the plain stub, as
        // the comment above already says.
        if (guestmem::detail::copy_guarded(after, reinterpret_cast<void*>(pc + 4),
                                           (size_t)avail * 4))
          fjcv_fast = isa_patch_fjcv_fast_ok(after, avail);
      }
    }
    uint64_t stub = arena_alloc(pc, 96 * 4);
    if (stub != 0) {
      uint32_t words[96];
      int n = isa_patch_emit_stub(insn, pc, stub, words, 96, fjcv_fast);
      if (n > 0) {
        memcpy(reinterpret_cast<void*>(stub), words, (size_t)n * 4);
        __builtin___clear_cache(reinterpret_cast<char*>(stub),
                               reinterpret_cast<char*>(stub) + n * 4);
        uint32_t b = branch(pc, stub);
        if (b != 0) {
          ok = patch_write_word(pc, b);
          if (ok) {
            e->patched = b;
            e->stub = stub;
          }
        }
      }
    }
  }
  if (ok) {
    e->state.store(2, std::memory_order_release);
    g_patched[static_cast<size_t>(cls)].fetch_add(1, std::memory_order_relaxed);
  } else {
    e->state.store(0, std::memory_order_release);
  }
  return ok;
}

uint32_t isa_patch_orig(uint64_t pc) {
  PatchEntry* e = patch_find(pc, false);
  if (e == nullptr) return 0;
  // State 1 ("original published") or 2 ("patched") both mean the
  // original word is visible: it is written before the release store
  // that makes the state 1, and the acquire load pairs with it. State
  // 3 ("claiming") means the claimer has not verified the live word
  // yet, and state 0 means no patch: no original to return.
  uint32_t state = e->state.load(std::memory_order_acquire);
  if (state != 1 && state != 2) return 0;
  return e->orig;
}

uint64_t isa_patch_total() { return g_total.load(std::memory_order_relaxed); }

void isa_patch_stats_log(IsaPatchLogFn emit) {
  if (emit == nullptr) return;
  emit("ikernel: SIGILL patch stats: total %llu",
       (unsigned long long)g_total.load(std::memory_order_relaxed));
  emit("ikernel: SIGILL patch table used %llu/%d max probe %u full %llu",
       (unsigned long long)g_patch_used.load(std::memory_order_relaxed),
       kPatchTableSize, g_probe_max.load(std::memory_order_relaxed),
       (unsigned long long)g_probe_failures.load(std::memory_order_relaxed));
  for (size_t i = 0; i < static_cast<size_t>(IsaPatchClass::kCount); ++i) {
    uint64_t c = g_count[i].load(std::memory_order_relaxed);
    if (c == 0) continue;
    emit("ikernel: SIGILL %-10s faults %llu patched %llu",
         class_name((IsaPatchClass)i), (unsigned long long)c,
         (unsigned long long)g_patched[i].load(std::memory_order_relaxed));
  }
  // Top faulting PCs, most frequent first (insertion sort over 32 entries).
  uint64_t pcs[32];
  uint64_t counts[32];
  uint32_t clss[32];
  int n = 0;
  for (int i = 0; i < 32; ++i) {
    uint64_t pc = g_top[i].pc.load(std::memory_order_relaxed);
    if (pc == 0) continue;
    pcs[n] = pc;
    counts[n] = g_top[i].count.load(std::memory_order_relaxed);
    clss[n] = g_top[i].cls.load(std::memory_order_relaxed);
    ++n;
  }
  for (int i = 1; i < n; ++i) {
    uint64_t pc = pcs[i], cnt = counts[i];
    uint32_t cl = clss[i];
    int j = i - 1;
    while (j >= 0 && counts[j] < cnt) {
      pcs[j + 1] = pcs[j];
      counts[j + 1] = counts[j];
      clss[j + 1] = clss[j];
      --j;
    }
    pcs[j + 1] = pc;
    counts[j + 1] = cnt;
    clss[j + 1] = cl;
  }
  for (int i = 0; i < n && i < 10; ++i) {
    emit("ikernel: SIGILL top pc %#llx %s %llu", (unsigned long long)pcs[i],
         class_name((IsaPatchClass)clss[i]), (unsigned long long)counts[i]);
  }
}

}  // namespace idroid
