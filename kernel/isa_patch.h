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
  kFjcvtzs,      // fjcvtzs (85-word stub, 89 with the fast entry)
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
// out of the B instruction's +-128 MiB range. `fjcv_fast` only matters
// for fjcvtzs: it selects the 89-word stub with the JSC fast entry
// (see isa_emit_fjcv_stub); the caller (isa_patch_site) decides it from
// the NZCV gating rule below.
int isa_patch_emit_stub(uint32_t insn, uint64_t site, uint64_t stub, uint32_t* out,
                        int max_words, bool fjcv_fast);

// NZCV gating for the fjcvtzs fast entry (Passo 3 / issue #3, gargalo #4).
// The fast entry does NOT reproduce the hardware NZCV (its CMP gives Z=1
// for in-range fractions, hardware gives Z=0, and C=1 vs 0), so it may
// only be installed where no guest code consumes NZCV after the site.
// The audit (fw/fjcv_nzcv_audit.py, cache 27.2.1, 1,186 sites) found 583
// sites (49%) with an NZCV consumer as the next instruction — 582 CSEL
// family (the JSC's exactness-check idiom) and 1 CCMP — and 631 (53%)
// within 4 instructions. A blanket fast entry would corrupt those sites.
//   - isa_patch_nzcv_consumer(w): w reads NZCV (B.cond, CSEL/CSINC/
//     CSINV/CSNEG, ADC/SBC/ADCS/SBCS, CCMP/CCMN, MRS NZCV).
//   - isa_patch_nzcv_setter(w): w writes NZCV (MSR NZCV, fjcvtzs, any
//     flag-setting ALU op) — after it the flags from the stub are dead.
//   - isa_patch_fjcv_fast_ok(after, nwords): scan the `nwords` words
//     after the site (straight-line); true only when a setter or an
//     unconditional control transfer is found BEFORE any consumer; false
//     when a consumer comes first or the window ends with neither
//     (conservative — a consumer further out is not ruled out).
bool isa_patch_nzcv_consumer(uint32_t insn);
bool isa_patch_nzcv_setter(uint32_t insn);
bool isa_patch_fjcv_fast_ok(const uint32_t* after, int nwords);

// Record one SIGILL fault, emulated or not (per-class counter + top-N
// by PC). Call once per fault, from the handler.
void isa_patch_count(uint64_t pc, uint32_t insn, bool emulated);

// Patch-on-first-trap: after a successful emulation of `insn` at `pc`,
// patch the site (1:1 word, or `b <stub>` with the stub in an arena) and
// record it. Best-effort: returns false when the site cannot be patched
// (code changed under us, no arena in range, table full, mprotect
// failed) — the handler just keeps emulating. Never fails the emulation.
bool isa_patch_site(uint64_t pc, uint32_t insn);

// The original (pre-patch) instruction word at a patched site, for the
// SIGILL handler's stale-icache retry (see kernel/signals.cpp): the CPU
// may execute the pre-patch word still in its icache after the site was
// patched to a native word, so the handler reads the native word (which
// the emulator declines) while the CPU actually ran the PAuth word.
// Returns the original word when the site is patched or being patched
// (state 1 or 2), or 0 when the site was never patched (state 0) or its
// patch has not published the original yet (state 3).
// Async-signal-safe: only atomic loads.
uint32_t isa_patch_orig(uint64_t pc);

// Total SIGILL faults seen (emulated or not).
uint64_t isa_patch_total();

// Clear the patch table, the table-full log-once flag, the per-class
// counters and the top-N, for a fresh code image: an exec replaces the
// process's code, so the previous image's patched sites (and their
// stale original words) must not survive into the new image — every
// daemon inherits launchd's table across fork, and without this an
// exec kept the old image's entries forever. Called from
// proc::exec_image. The stub arenas are NOT cleared (their memory stays
// mapped and usable by the new image, which loads at the same fixed
// addresses). See the definition for the narrow race with an in-flight
// patch on another thread during an execve.
void isa_patch_reset();

// Log the per-class counters, the patched-site counts, and the top-N
// faulting PCs through `emit` (the caller supplies its logger — logf in
// the ikernel, a stderr wrapper in the host tests — so this file stays
// free of ikernel dependencies). Called from the dump signal, and every
// 1M traps (the caller checks isa_patch_total() for that).
using IsaPatchLogFn = void (*)(const char* fmt, ...);
void isa_patch_stats_log(IsaPatchLogFn emit);

// The fjcvtzs stub generator (a port of tools/fwprep/fjcv_stub.go):
// emit the stub for `fjcvtzs Wd, Dn` at `stub_addr`, returning to
// `ret_addr`. With fast_entry=false the plain 85-word stub (correct NZCV
// and FPSR everywhere); with fast_entry=true the 89-word stub with the 4-word JSC
// fast entry prepended (FCVTZS + CMP SXTW + B.NE + B ret; the MOV is
// elided because the int64 temporary is Xd itself). Returns the word
// count (85 or 89) or 0 when ret_addr is out of the B instruction's
// +-128 MiB range from the stub.
int isa_emit_fjcv_stub(unsigned rd, unsigned rn, uint64_t ret_addr, uint64_t stub_addr,
                       uint32_t* out, bool fast_entry);

}  // namespace idroid

#endif  // IDROID_ISA_PATCH_H
