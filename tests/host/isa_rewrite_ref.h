// SPDX-License-Identifier: GPL-3.0-or-later

// Reference implementation of the ARMv8.3 -> ARMv8.2 instruction rewrite, for the
// test harness only (tests/host/isa_rewrite_test.cpp).
//
// The ISA team owns the production rewriter (it will live in tools/fwprep and run
// over the shared cache's executable mappings). This file exists so the harness
// can run on the host before that rewriter exists: it implements exactly the
// 1:1 rewrites the Fase 1 report's section 4.2 table promises, plus the two
// cases that need more than one instruction. When the production rewriter
// lands, the test switches to it and this file goes away; the vectors in
// isa_rewrite_test.cpp are the contract, not this file.
//
// Every input word below was produced by the real assembler
// (aarch64-linux-gnu-as -march=armv8.3-a) and every output word was checked
// against the same assembler's output for the target mnemonic. Masks and
// values are fw/isa_census.py's CLASSES table, except XPAC (see below).
//
//   isa_rewrite_word(in, out): rewrites one 32-bit ARM64 instruction word.
//     kRewritten  - *out holds the replacement word (same address, same size).
//     kNeedsStub  - no 1:1 replacement exists; the rewriter must emit a stub
//                   (fjcvts, or ldraa/ldrab with a negative offset).
//     kUnchanged  - the instruction runs as-is on the Kryo 585 (SD870).

#ifndef IDROID_ISA_REWRITE_REF_H
#define IDROID_ISA_REWRITE_REF_H

#include <cstdint>

namespace idroid {

// What a rewrite of one instruction word produces.
enum class IsaRewrite : uint8_t {
  kUnchanged,  // runs as-is on ARMv8.2 (SD870); leave the word alone
  kRewritten,  // *out is the 1:1 replacement word
  kNeedsStub,  // needs an out-of-line stub + branch patch, not a 1:1 rewrite
};

// Masks/values from fw/isa_census.py (CLASSES), verified against assembled code.
namespace isa_detail {
inline constexpr uint32_t kPacAutMask = 0xFFFFC000;   // pac/aut (dp1)
inline constexpr uint32_t kPacAutVal = 0xDAC10000;
// XPAC is NOT covered by the census mask: xpaci/xpacd have bit 14 set, so
// (word & 0xFFFFC000) == 0xDAC14000 for them. A rewriter built from the
// census table alone would miss every XPAC and the CPU would SIGILL on it.
// The test asserts this gap (isa_rewrite_test.cpp, "census misses xpac").
inline constexpr uint32_t kXpacMask = 0xFFFFC000;
inline constexpr uint32_t kXpacVal = 0xDAC14000;
inline constexpr uint32_t kNop = 0xD503201F;  // hint #0x1f: nop on any ARMv8

inline constexpr uint32_t kPacgaMask = 0xFFE0FC00;
inline constexpr uint32_t kPacgaVal = 0x9AC03000;
inline constexpr uint32_t kEorBase = 0xCA000000;  // eor xd, xn, xm (shift 0)

inline constexpr uint32_t kBranchAMask = 0xFE9FF800;  // br/blr/ret *A* (+Z)
inline constexpr uint32_t kBranchAVal = 0xD61F0800;
inline constexpr uint32_t kBranchBase = 0xD61F0000;  // br; op in bits [22:21]

inline constexpr uint32_t kLdraMask = 0xFF200400;  // ldraa/ldrab
inline constexpr uint32_t kLdraVal = 0xF8200400;
inline constexpr uint32_t kLdrBase = 0xF9400000;  // ldr (unsigned offset)

inline constexpr uint32_t kFjcvtzsMask = 0xFFFFFC00;
inline constexpr uint32_t kFjcvtzsVal = 0x1E7E0000;

inline constexpr uint32_t kMrsTpidrroMask = 0xFFFFFFE0;
inline constexpr uint32_t kMrsTpidrroVal = 0xD53BD060;
inline constexpr uint32_t kMovFromX18 = 0xAA1203E0;  // mov xd, x18; same as
                                                    // tools/fwprep/cache.go
}  // namespace isa_detail

inline IsaRewrite isa_rewrite_word(uint32_t in, uint32_t* out) {
  using namespace isa_detail;
  // PAC/AUT/XPAC (data-processing, 1 source): the keys are off, so a signed
  // pointer is the pointer itself and authentication always passes. NOP.
  if ((in & kPacAutMask) == kPacAutVal || (in & kXpacMask) == kXpacVal) {
    *out = kNop;
    return IsaRewrite::kRewritten;
  }
  // PACGA: with the keys off the "authentication code" is just a mix of the
  // two inputs. XOR is deterministic and consistent within the process,
  // which is all the value is used for (never verified). eor keeps Rd/Rn/Rm.
  if ((in & kPacgaMask) == kPacgaVal) {
    *out = kEorBase | (in & 0x001F03FF);  // Rm [20:16], Rn [9:5], Rd [4:0]
    return IsaRewrite::kRewritten;
  }
  // BRAA/BLRAA/RETAA (+Z): drop the authentication, keep the branch and its
  // target register. The modifier register (Rm, bits [15:10]) is dropped.
  // op is bits [22:21]: 0 br, 1 blr, 2 ret.
  if ((in & kBranchAMask) == kBranchAVal) {
    *out = kBranchBase | (((in >> 21) & 0x3) << 21) | (in & 0x3E0);
    return IsaRewrite::kRewritten;
  }
  // LDRAA/LDRAB: the immediate is a 10-bit signed value scaled by 8, split
  // across bit 22 (high bit) and bits [20:12] (low 9 bits), with bit 21
  // fixed at 1. A non-negative offset fits LDR's unsigned 12-bit scaled
  // offset (0..32760); a negative one cannot, so it needs a stub.
  if ((in & kLdraMask) == kLdraVal) {
    uint32_t imm10 = (((in >> 22) & 0x1) << 9) | ((in >> 12) & 0x1FF);
    int32_t imm = static_cast<int32_t>(imm10) - ((imm10 & 0x200) ? 0x400 : 0);
    if (imm < 0) return IsaRewrite::kNeedsStub;
    *out = kLdrBase | (static_cast<uint32_t>(imm) << 10) | (in & 0x3FF);
    return IsaRewrite::kRewritten;
  }
  // FJCVTZS: JavaScript ToInt32 in hardware (NaN -> 0, JS saturation). No
  // 1:1 replacement; the stub must be bit-exact or JavaScript breaks subtly.
  if ((in & kFjcvtzsMask) == kFjcvtzsVal) return IsaRewrite::kNeedsStub;
  // MRS tpidrro_el0: Linux keeps it 0; fwprep already rewrites it to
  // mov xd, x18 (tools/fwprep/cache.go: rewriteTpidrro). Kept here so the
  // harness checks the same word the same way.
  if ((in & kMrsTpidrroMask) == kMrsTpidrroVal) {
    *out = kMovFromX18 | (in & 0x1F);
    return IsaRewrite::kRewritten;
  }
  return IsaRewrite::kUnchanged;
}

}  // namespace idroid

#endif  // IDROID_ISA_REWRITE_REF_H
