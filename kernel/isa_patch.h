// SPDX-License-Identifier: GPL-3.0-or-later

// Patch-on-first-trap for the SIGILL fallback (Passo 4 / issue #5, gargalo
// #1). The first time a guest PC faults on an ARMv8.3 PAuth/JSCVT (or v8.4
// LDAPUR/STLUR) instruction the Kryo 585 cannot execute, the handler
// emulates it — and then patches the site, so the second execution runs
// natively: a 1:1 translation written over the site, or `b <stub>` to a
// stub in an arena next to the JIT heap. One trap per site, then ~10-20
// cycles per execution instead of ~2-4 us per trap.
//
// This file is deliberately free of ikernel dependencies (only POSIX
// mprotect/mmap, atomics, and memcpy) so the host test suite can compile
// it on x86_64, like kernel/isa_emulate.h. The caller (kernel/signals.cpp)
// owns the ucontext glue and calls note_ro_cache_write after a patch.
//
// Signal-safety audit (the plan asked for it; this is the result):
//   - vm::write_code is NOT called from the handler. Its prepare_write
//     takes memobj's LocalGuard spinlock whenever CoW mappings exist, and
//     the handler runs under SA_NODEFER — a SIGILL arriving while the
//     faulting thread holds that lock would spin forever. The patcher
//     writes with plain mprotect(RWX) -> memcpy -> mprotect(RX) ->
//     __builtin___clear_cache instead, and never touches the CoW
//     bookkeeping: a patched CoW page stays a CoW range (its later guest
//     write still goes through on_write_fault as usual), and the
//     note_ro_cache_write call in signals.cpp keeps the RO-cache dirty
//     flag accurate. mprotect/memcpy/clear_cache are async-signal-safe.
//   - The patch table and the arenas are pre-allocated static storage;
//     the only allocation is mmap (a syscall) for a new arena, and the
//     bump allocator is a single atomic fetch_add, so concurrent faults
//     on different threads cannot corrupt it.
//   - A patch is a single 4-byte aligned store, single-copy atomic on
//     ARM64: another thread sees the old word or the new word, never a
//     torn one. The stub is written and cache-flushed BEFORE the site's
//     branch to it. A thread that already fetched the old word executes
//     it, faults, and is emulated — the handler re-reads the live word
//     before patching, so a site the JIT rewrote is never patched with a
//     translation of stale code (versioning by the original word).
//   - The patcher never fails the emulation: every failure path returns
//     false and the handler just keeps emulating.

#ifndef IDROID_ISA_PATCH_H
#define IDROID_ISA_PATCH_H

#include <cstdint>

namespace idroid {

// What a faulting instruction is, for the per-class counters. kOther is
// also the class of a fault the emulator declines.
enum class IsaPatchClass : uint8_t {
  kPac = 0,      // PAC/AUT/XPAC -> NOP
  kPacga,        // PACGA (exact form, 2 instructions)
  kBrAuth,       // BRAA/BLRAA/RETAA -> BR/BLR/RET
  kLdraa,        // LDRAA/LDRAB with a 1:1 form
  kLdraaStub,    // LDRAA/LDRAB with no 1:1 form
  kLdapur,       // LDAPUR (any load form)
  kStlur,        // STLUR (any store form)
  kFjcvtzs,      // fjcvtzs (56-word stub)
  kLdapr,        // LDAPR -> LDAR
  kOther,        // not one of the emulated classes
  kCount,
};

// Classify a faulting instruction word. Mirrors the masks of
// tools/fwprep/isa_rewrite.go and kernel/isa_emulate.cpp.
IsaPatchClass isa_patch_classify(uint32_t insn);

// Whether the instruction has a one-word translation, and what it is.
// PAC -> NOP, PACGA with Rd=XZR -> NOP, BRAA -> BR/BLR/RET, LDRAA/LDAPR/
// LDAPUR/STLUR in their 1:1 forms -> LDR/LDUR/LDAR/STLR. False for
// everything that needs a stub (PACGA, LDRAA-stub, LDAPUR-stub, fjcvtzs)
// or is not emulated.
bool isa_patch_one_to_one(uint32_t insn, uint32_t* out);

// Emit the out-of-line stub for a faulting instruction, for a site at
// `site` patched with `b stub`. The stub ends with `b site+4` (the
// instruction after the site). Writes at most `max_words` words into
// `out` and returns the count, or 0 when the instruction has a 1:1 form
// (use isa_patch_one_to_one), is not emulated, or the return branch is
// out of the B instruction's +-128 MiB range.
int isa_patch_emit_stub(uint32_t insn, uint64_t site, uint64_t stub, uint32_t* out,
                        int max_words);

// Record one SIGILL fault, emulated or not (per-class counter + top-N
// by PC). Call once per fault, from the handler.
void isa_patch_count(uint64_t pc, uint32_t insn, bool emulated);

// Patch-on-first-trap: after a successful emulation of `insn` at `pc`,
// patch the site (1:1 word, or `b <stub>` with the stub in an arena) and
// record it. Best-effort: returns false when the site cannot be patched
// (code changed under us, no arena in range, table full, mprotect
// failed) — the handler just keeps emulating. Never fails the emulation.
bool isa_patch_site(uint64_t pc, uint32_t insn);

// Total SIGILL faults seen (emulated or not).
uint64_t isa_patch_total();

// Log the per-class counters, the patched-site counts, and the top-N
// faulting PCs through `emit` (the caller supplies its logger — logf in
// the ikernel, a stderr wrapper in the host tests — so this file stays
// free of ikernel dependencies). Called from the dump signal, and every
// 1M traps (the caller checks isa_patch_total() for that).
using IsaPatchLogFn = void (*)(const char* fmt, ...);
void isa_patch_stats_log(IsaPatchLogFn emit);

// The fjcvtzs stub generator (a port of tools/fwprep/fjcv_stub.go):
// emit the 56-word stub for `fjcvtzs Wd, Dn` at `stub_addr`, returning to
// `ret_addr`. Returns the word count (56) or 0 when ret_addr is out of
// the B instruction's +-128 MiB range from the stub.
int isa_emit_fjcv_stub(unsigned rd, unsigned rn, uint64_t ret_addr, uint64_t stub_addr,
                       uint32_t* out);

}  // namespace idroid

#endif  // IDROID_ISA_PATCH_H
