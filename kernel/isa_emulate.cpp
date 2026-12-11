// SPDX-License-Identifier: GPL-3.0-or-later

// See isa_emulate.h. The decoder mirrors tools/fwprep/isa_rewrite.go's
// patterns (same masks, same classes) so the static rewrite and this
// fallback can never disagree about what an instruction means; the two are
// checked against each other by tests/host/isa_emulate_test.cpp.

#include "isa_emulate.h"

namespace idroid {

namespace {

// x[n], with n == 31 reading the stack pointer: the rule for a register
// used as an address (a branch target, a load/store base).
uint64_t reg_sp(const IsaRegs* r, unsigned n) { return n == 31 ? r->sp : r->x[n]; }

// x[n], with n == 31 reading zero: the rule for a register used as a value
// (a PACGA Rn source, a store source). A data-processing source never reads
// SP — except PACGA's Rm, which does (see the PACGA case below).
uint64_t reg_zr(const IsaRegs* r, unsigned n) { return n == 31 ? 0 : r->x[n]; }

}  // namespace

uint32_t isa_fjcvtzs_bits(uint64_t bits) {
  uint64_t exp = (bits >> 52) & 0x7FF;
  if (exp == 0x7FF || exp == 0) return 0;  // NaN/Inf, subnormal (incl. -0.0)
  int64_t e = static_cast<int64_t>(exp) - 1023;
  if (e < 0 || e >= 84) return 0;  // |x| < 1, or a multiple of 2^32
  uint64_t m = (bits & 0xFFFFFFFFFFFFFULL) | (1ULL << 52);
  uint64_t low;
  if (e <= 52)
    low = (m >> (52 - e)) & 0xFFFFFFFFULL;
  else
    low = (m << (e - 52)) & 0xFFFFFFFFULL;  // shifts < 32: no 64-bit overflow
  if (bits >> 63) low = (0ULL - low) & 0xFFFFFFFFULL;
  return static_cast<uint32_t>(low);
}

bool isa_fjcvtzs_exact(uint64_t bits) {
  uint64_t exp = (bits >> 52) & 0x7FF;
  if (exp == 0x7FF) return false;  // NaN/Inf: inexact, value 0
  if (exp == 0) return bits == 0;  // +0.0 exact; -0.0 and subnormals not
  int64_t e = static_cast<int64_t>(exp) - 1023;
  if (e < 0 || e >= 32) return false;  // |x| < 1 (x != 0), or |x| >= 2^32
  if (e == 31) return bits == 0xC1E0000000000000ULL;  // only -2^31 is exact
  // 0 <= e <= 30: exact iff the low (52-e) bits of the significand are zero.
  uint64_t m = (bits & 0xFFFFFFFFFFFFFULL) | (1ULL << 52);
  return (m & ((1ULL << (52 - e)) - 1)) == 0;
}

bool isa_emulate_sigill(uint32_t insn, IsaRegs* r, const IsaMem* mem) {
  // PAC/AUT/XPAC, data-processing 1 source (sub-op in bits 14:10; the mask
  // leaves bit 14 free so XPACI/XPACD match too). With the keys off the
  // pointer in Xd is returned unchanged: NOP, whatever Rd and Rn are.
  if ((insn & 0xFFFF8000) == 0xDAC10000) {
    if (((insn >> 10) & 0x1F) <= 17) {
      r->pc += 4;
      return true;
    }
    return false;  // sub-op 18-31 is unallocated
  }
  // PACGA, exact form (ARM ARM C6.2.305): `eor wd, wn, wm; lsl xd, xd,
  // #32` — the PAC of the low 32 bits lands in bits 63:32 and the low 32
  // bits are zeroed. Rd is bits 4:0, Rn 9:5, Rm 20:16. Rn=31 reads XZR
  // (the assembler rejects `sp` as Rn); Rm=31 reads SP — verified on
  // qemu -cpu max (result changes with SP; low 32 bits of a real PACGA
  // result are zero). A write to Rd 31 is discarded. The keyed PAC value
  // itself is not reproducible (keys off in the ikernel), so the
  // deterministic low-32 EOR is the guest-visible value: a stable mix of
  // the two 32-bit inputs, never verified against the hardware PAC.
  if ((insn & 0xFFE0FC00) == 0x9AC03000) {
    unsigned rd = insn & 0x1F, rn = (insn >> 5) & 0x1F, rm = (insn >> 16) & 0x1F;
    if (rd != 31) {
      uint32_t a = (uint32_t)reg_zr(r, rn);
      uint32_t b = (uint32_t)reg_sp(r, rm);
      r->x[rd] = (uint64_t)(a ^ b) << 32;
    }
    r->pc += 4;
    return true;
  }
  // BRAA/BLRAA/RETAA (+B, +Z): drop the authentication, keep the branch.
  // opc is bits 22:21: 0 br, 1 blr, 2 ret (target LR), 3 is ERET-like.
  if ((insn & 0xFE9FF800) == 0xD61F0800) {
    unsigned rn = (insn >> 5) & 0x1F;
    switch ((insn >> 21) & 0x3) {
      case 0:
        r->pc = reg_sp(r, rn);
        return true;
      case 1:
        r->x[30] = r->pc + 4;
        r->pc = reg_sp(r, rn);
        return true;
      case 2:
        r->pc = r->x[30];
        return true;
      default:
        return false;
    }
  }
  // LDRAA/LDRAB: signed 10-bit immediate in bit 22 and bits 20:12, scaled
  // by 8; pre-index/writeback is bit 11. With the keys off the loaded value
  // is the plain pointer: a 64-bit load. Canonical LDRAA (V41): an SP
  // base that is not 16-byte aligned faults on hardware, so decline it
  // here too, and load-then-writeback when Rt == Rn (writeback wins) —
  // the same rule the patcher uses for its 1:1 rewrite and LDRAA stub.
  if ((insn & 0xFF200400) == 0xF8200400) {
    unsigned rt = insn & 0x1F, rn = (insn >> 5) & 0x1F;
    if (rn == 31 && (r->sp & 15)) return false;
    int32_t imm10 = static_cast<int32_t>(((insn >> 22) & 0x1) << 9) | static_cast<int32_t>((insn >> 12) & 0x1FF);
    if (imm10 & 0x200) imm10 -= 0x400;
    uint64_t addr = reg_sp(r, rn) + static_cast<uint64_t>(static_cast<int64_t>(imm10) * 8);
    uint64_t value = 0;
    if (!mem || !mem->load || !mem->load(addr, 8, &value)) return false;
    if (rt != 31) r->x[rt] = value;
    if (insn & 0x800) {  // pre-index: write the address back
      if (rn == 31)
        r->sp = addr;
      else
        r->x[rn] = addr;
    }
    r->pc += 4;
    return true;
  }
  // LDAPR -> LDAR (64- and 32-bit). Present on the Kryo 585, so this should
  // never fault there; emulated anyway for hosts without RCpc. An unaligned
  // address faults on hardware (V41), so decline it here as well.
  if ((insn & 0xFFFFFC00) == 0xF8BFC000 || (insn & 0xFFFFFC00) == 0xB8BFC000) {
    unsigned rt = insn & 0x1F, rn = (insn >> 5) & 0x1F;
    unsigned size = (insn & 0x40000000) ? 8 : 4;
    uint64_t addr = reg_sp(r, rn);
    if (addr & (size - 1)) return false;
    uint64_t value = 0;
    if (!mem || !mem->load || !mem->load(addr, size, &value)) return false;
    if (rt != 31) r->x[rt] = size == 8 ? value : value & 0xFFFFFFFFULL;
    r->pc += 4;
    return true;
  }
  // LDAPUR/STLUR: the whole family (bits 29:24=011001, bits 11:10=00).
  // size is bits 31:30 (0=B, 1=H, 2=W, 3=X), opc is bits 23:22
  // (00 store, 01 load, 10 load SW, 11 load SB/SH), imm9 is bits 20:12,
  // signed, unscaled (-256..255); the address is Rn + imm9, Rn=31 reads
  // SP. Loads: opc 01 zero-extends, opc 10/11 sign-extend; a W load
  // zero-extends to 64 bits. Stores write the low size bytes of Rt.
  // Unallocated opc/size combinations fault on real hardware too:
  // not emulated.
  if ((insn & 0x3F200C00) == 0x19000000) {
    unsigned rt = insn & 0x1F, rn = (insn >> 5) & 0x1F;
    unsigned size = (insn >> 30) & 0x3, opc = (insn >> 22) & 0x3;
    if (opc == 2 && size != 2) return false;
    if (opc == 3 && size >= 2) return false;
    int64_t imm9 = (insn >> 12) & 0x1FF;
    if (imm9 & 0x100) imm9 -= 0x200;
    uint64_t addr = reg_sp(r, rn) + imm9;
    static const unsigned kBytes[4] = {1, 2, 4, 8};
    unsigned bytes = kBytes[size];
    if (opc == 0) {  // store
      if (!mem || !mem->store || !mem->store(addr, bytes, reg_zr(r, rt))) return false;
    } else {
      uint64_t value = 0;
      if (!mem || !mem->load || !mem->load(addr, bytes, &value)) return false;
      if (rt != 31) {
        if (opc == 2) {  // load SW: sign-extend 32 bits
          r->x[rt] = (uint64_t)(int64_t)(int32_t)value;
        } else if (opc == 3) {  // load SB/SH: sign-extend 8/16 bits
          r->x[rt] = size == 0 ? (uint64_t)(int64_t)(int8_t)(uint8_t)value
                               : (uint64_t)(int64_t)(int16_t)(uint16_t)value;
        } else if (size == 2) {  // load W: zero-extend 32 bits
          r->x[rt] = value & 0xFFFFFFFFULL;
        } else {
          r->x[rt] = value;
        }
      }
    }
    r->pc += 4;
    return true;
  }
  // FJCVTZS: bit-exact JS ToInt32 (see isa_fjcvtzs_bits). A write to W31
  // (WZR) is discarded; any other Wd write zero-extends, as a W write does.
  // The hardware also sets PSTATE.NZCV to 0::z::00 (Z iff exact); the stub
  // in tools/fwprep/fjcv_stub.go does the same, so the two paths agree.
  if ((insn & 0xFFFFFC00) == 0x1E7E0000) {
    unsigned rd = insn & 0x1F, rn = (insn >> 5) & 0x1F;
    uint64_t dbits = r->d[rn];
    uint32_t value = isa_fjcvtzs_bits(dbits);
    if (rd != 31) r->x[rd] = value;
    r->nzcv = isa_fjcvtzs_exact(dbits) ? 0x40000000 : 0;
    r->pc += 4;
    return true;
  }
  return false;
}

}  // namespace idroid
