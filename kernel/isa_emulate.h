// SPDX-License-Identifier: GPL-3.0-or-later

// SIGILL fallback for the ARMv8.3 PAuth/JSCVT (and v8.4 LDAPUR/STLUR)
// instructions the Kryo 585 cannot execute (Passo 4). The static rewrite
// (tools/fwprep/isa_rewrite.go) covers the shared cache; this covers what it
// cannot: code outside the cache, above all JavaScriptCore's JIT, which emits
// PAC in real time. The signal handler (kernel/signals.cpp, SIGILL case)
// calls isa_emulate_sigill() with the faulting instruction and the thread's
// registers; on success the handler resumes after the emulated instruction.
//
// This file is deliberately free of ikernel dependencies so the host test
// suite (tests/host/isa_emulate_test.cpp) can compile it on x86_64: the
// only inputs are the instruction word, the registers, and two memory
// callbacks the caller supplies. The semantics match isa_rewrite.go exactly:
// PAC/AUT/XPAC are NOPs (keys off), PACGA is the exact two-instruction
// form `eor wd, wn, wm; lsl xd, xd, #32` (low 32 bits zeroed, Rm=31 reads
// SP), LDRAA/LDRAB load the plain pointer, fjcvtzs is the bit-exact JS
// ToInt32 of tools/fwprep/fjcv_stub.go.

#ifndef IDROID_ISA_EMULATE_H
#define IDROID_ISA_EMULATE_H

#include <cstdint>

namespace idroid {

// Guest register state for one emulated instruction.
struct IsaRegs {
  uint64_t x[31];  // x0-x30
  uint64_t sp;
  uint64_t pc;    // faulting pc; the emulator advances it, or branches
  uint64_t d[32]; // d0-d31 (low half of v0-v31); read-only: no emulated
                  // instruction writes an FP register
  // PSTATE NZCV (bits 31:28 only: N, Z, C, V). Only fjcvtzs writes it: the
  // hardware sets 0::z::00, Z iff the conversion is exact (ARM ARM
  // C7.2.119). Every other emulated instruction leaves it unchanged.
  uint32_t nzcv;
};

// Memory access for the load/store instructions (LDRAA/LDRAB, LDAPR,
// LDAPUR/STLUR). Return false when the address cannot be accessed; the
// emulator then declines and the caller takes the default SIGILL path.
// size is 1, 2, 4 or 8 bytes; the value is the low size bytes.
struct IsaMem {
  bool (*load)(uint64_t addr, unsigned size, uint64_t* out);  // size 1, 2, 4 or 8
  bool (*store)(uint64_t addr, unsigned size, uint64_t value);
};

// Emulate one faulting instruction. Returns false when it is not one of the
// emulated classes. On true, regs holds the result state (pc advanced past
// the instruction, or set to the branch target) and the caller resumes there.
bool isa_emulate_sigill(uint32_t insn, IsaRegs* regs, const IsaMem* mem);

// fjcvtzs as a pure function of the double's bits: the JS ToInt32 the stub
// in tools/fwprep/fjcv_stub.go computes. Exposed for the host test battery.
uint32_t isa_fjcvtzs_bits(uint64_t bits);

// Whether the hardware fjcvtzs sets Z for this input: the conversion is
// exact iff the input is an integer in [-2^31, 2^31-1], except -0.0 (the
// hardware reports it inexact). Measured on qemu -cpu max and confirmed
// against ARM ARM C7.2.119 (PSTATE.NZCV = 0::z::00).
bool isa_fjcvtzs_exact(uint64_t bits);

}  // namespace idroid

#endif  // IDROID_ISA_EMULATE_H
