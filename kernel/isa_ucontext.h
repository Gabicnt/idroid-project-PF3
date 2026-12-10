// SPDX-License-Identifier: GPL-3.0-or-later

// Glue between a Linux aarch64 ucontext_t and IsaRegs (isa_emulate.h), for
// the SIGILL fallback (kernel/signals.cpp) and the JIT test
// (tests/host/isa_jit_test.cpp). The FP state lives in the fpsimd context
// (magic 0x46508001) at the start of uc_mcontext.__reserved. Its layout
// (asm/sigcontext.h) is head (magic u32, size u32), fpsr u32, fpcr u32, then
// vregs[32] of 128 bits at offset 16 — d[n] is the low 64 bits of v[n].
// (fpsr/fpcr are 32-bit, not 64-bit: vregs start at 16, and the context size
// is 528, which is how the offset was verified — d0..d3 read back at
// +16/+32/+48/+64 from a faulting fjcvtzs under qemu.) The emulator only
// reads d-registers, so the write-back covers x/sp/pc and the NZCV field of
// pstate (bits 31:28, written only by fjcvtzs). Both glibc and Bionic expose
// the same UAPI sigcontext layout, so this header serves both.

#ifndef IDROID_ISA_UCONTEXT_H
#define IDROID_ISA_UCONTEXT_H

#include <cstdint>
#include <cstring>
#include <signal.h>
#include <ucontext.h>

#include "isa_emulate.h"

namespace idroid {

inline void isa_regs_from_ucontext(const ucontext_t* uc, IsaRegs* regs) {
  const auto& m = uc->uc_mcontext;
  for (int i = 0; i < 31; ++i) regs->x[i] = m.regs[i];
  regs->sp = m.sp;
  regs->pc = m.pc;
  regs->nzcv = static_cast<uint32_t>(m.pstate & 0xF0000000ULL);
  for (int i = 0; i < 32; ++i) regs->d[i] = 0;
  // Walk the context list in __reserved: (magic u32, size u32, payload...).
  const uint8_t* p = m.__reserved;
  const uint8_t* end = p + sizeof m.__reserved;
  while (p + 8 <= end) {
    uint32_t magic = 0, size = 0;
    memcpy(&magic, p, 4);
    memcpy(&size, p + 4, 4);
    if (size < 8 || p + size > end) break;
    if (magic == 0x46508001 && size >= 16 + 32 * 16) {  // FPSIMD_MAGIC
      for (int i = 0; i < 32; ++i) memcpy(&regs->d[i], p + 16 + i * 16, 8);
      break;
    }
    p += size;
  }
}

inline void isa_regs_to_ucontext(const IsaRegs* regs, ucontext_t* uc) {
  auto& m = uc->uc_mcontext;
  for (int i = 0; i < 31; ++i) m.regs[i] = regs->x[i];
  m.sp = regs->sp;
  m.pc = regs->pc;
  // NZCV is the only PSTATE field an emulated instruction writes (fjcvtzs);
  // the other bits are preserved exactly.
  m.pstate = (m.pstate & ~0xF0000000ULL) | (regs->nzcv & 0xF0000000U);
}

}  // namespace idroid

#endif  // IDROID_ISA_UCONTEXT_H
