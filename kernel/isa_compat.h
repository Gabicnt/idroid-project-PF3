// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <sys/ucontext.h>

namespace idroid::isa_compat {

void init();
bool emulate(ucontext_t* uc);

// Same as emulate(), but for a caller-supplied instruction word instead
// of the live word at the faulting PC: the SIGILL handler's stale-icache
// retry (kernel/signals.cpp), where the CPU executed the pre-patch word
// while the live word is already the patched native replacement. Needed
// for FJCVTZS in particular: the upstream jscvt accumulates the FPSR
// exception bits like the hardware, while the PF3 emulator only writes
// NZCV (V30) — a fjcvtzs retry must go through jscvt to keep FPSR right.
bool emulate_insn(ucontext_t* uc, uint32_t insn);

}  // namespace idroid::isa_compat
