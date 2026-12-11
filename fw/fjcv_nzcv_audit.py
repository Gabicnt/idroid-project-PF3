# SPDX-License-Identifier: GPL-3.0-or-later

# /// script
# requires-python = ">=3.11"
# dependencies = ["numpy"]
# ///
"""Audit NZCV consumption after `fjcvtzs` in a dyld shared cache.

The `fjcvtzs` fast path (research/fast-paths.md §2, tradutor-fastpaths.md §2)
does NOT reproduce the hardware NZCV (Z=1 iff the conversion is exact):
the JSC sequence's CMP gives Z=1 for in-range fractions (hardware: Z=0) and
C=1 (hardware: C=0); Nina's sequence leaves NZCV stale. Either fast path is
only safe if no guest code consumes NZCV after a `fjcvtzs`.

For each of the 1,186 `fjcvtzs` sites in the real cache, this walks forward
(up to 4 instructions) and reports the first NZCV consumer, the first NZCV
setter (which makes the flags dead, hence safe), or neither.

usage: uv run fw/fjcv_nzcv_audit.py CACHE_DIR
"""
import struct
import sys
from pathlib import Path

import numpy as np

from isa_census import mappings

FJC_MASK, FJC_VAL = 0xFFFFFC00, 0x1E7E0000


def is_b_cond(w: int) -> bool:
    # B.cond: 0101 0100 imm19 0 cond — cond 0xE/0xF are AL/NV (still a consumer
    # in the sense that the encoding reads the condition field).
    return (w & 0xFF000010) == 0x54000000


def is_csel_family(w: int) -> bool:
    # CSEL/CSINC/CSINV/CSNEG: bits 28:21 = 11010100. (The first version
    # also required bits 11:10 == 01, which only matches CSINC/CSNEG and
    # misses CSEL/CSINV (op2 == 00) — the assembler proves csel w2, w1,
    # wzr, ne = 0x1A9F1022 has bits 11:10 == 00.)
    return ((w >> 21) & 0xFF) == 0xD4


def is_adc_sbc(w: int) -> bool:
    # ADC/SBC/ADCS/SBCS (incl. NGC/NGCS = SBC/SBCS with Rn=31): all read C.
    # Bits 28:21 = 11010000; sf/op/S vary. (The first version missed SBC:
    # it only listed the ADC/ADCS bit patterns.)
    return ((w >> 21) & 0xFF) == 0xD0


def is_ccmp_ccmn(w: int) -> bool:
    # CCMP/CCMN: bits 28:21 = 11010010. Conditional setter AND consumer.
    return ((w >> 21) & 0xFF) == 0xD2


def is_mrs_nzcv(w: int) -> bool:
    return (w & 0xFFFFFFE0) == 0xD53B4200


def is_fccmp(w: int) -> bool:
    # FCCMP/FCCMPE (V31): they read NZCV through their condition. Bits
    # 28:21 are 0xF1 (S) / 0xF3 (D) / 0xF7 (H) — but that bucket alone also
    # matches FMOV/FADD/FCMP/..., so bits 11:10 == 01 is what singles out
    # the conditional compare (assembler: fccmp d0, d1, #0, eq = 0x1E610400,
    # fccmp h0, h1, #0, eq = 0x1EE10400; fmov/fadd/fcmp have 00 or 10).
    return ((w >> 21) & 0xFF) in (0xF1, 0xF3, 0xF7) and ((w >> 10) & 0x3) == 0x1


def is_fcsel(w: int) -> bool:
    # FCSEL (V31): same top byte as FCCMP, bits 11:10 == 11
    # (fcsel d0, d1, d2, eq = 0x1E620C20).
    return ((w >> 21) & 0xFF) in (0xF1, 0xF3, 0xF7) and ((w >> 10) & 0x3) == 0x3


def is_cbranch(w: int) -> bool:
    # CBZ/CBNZ/TBZ/TBNZ (V31): conditional branches that do not read NZCV —
    # but the fall-through is not the only path, so a setter after them
    # does not kill the flags on the taken path. The scan must stop here
    # instead of continuing to a fall-through setter.
    return (w & 0x7E000000) in (0x34000000, 0x36000000)


def is_msr_nzcv(w: int) -> bool:
    return (w & 0xFFFFFFE0) == 0xD51B4200


def is_fjcvtzs(w: int) -> bool:
    return (w & FJC_MASK) == FJC_VAL


def is_flag_setting(w: int) -> bool:
    # ADDS/SUBS/CMP/CMN, immediate or shifted register: S is bit 29, and
    # bits 28:24 are 10001 (immediate) or 01011 (shifted register).
    # ANDS/TST, immediate (top byte F2/72) or shifted register (EA/6A).
    # (The first version used a too-broad top-bit range and caught loads.)
    grp = (w >> 24) & 0x1F
    if (grp == 0x11 or grp == 0x0B) and (w & 0x20000000):
        return True
    top = (w >> 24) & 0xFF
    return top in (0xF2, 0x72, 0xEA, 0x6A)


def classify(w: int) -> str:
    """One instruction after a fjcvtzs: what does it do with NZCV?"""
    if is_b_cond(w):
        return "B.cond"
    if is_csel_family(w):
        return "CSEL/CSINC/CSINV/CSNEG"
    if is_adc_sbc(w):
        return "ADC/SBC/NGC"
    if is_ccmp_ccmn(w):
        return "CCMP/CCMN"
    if is_fccmp(w):
        return "FCCMP/FCCMPE"
    if is_fcsel(w):
        return "FCSEL"
    if is_mrs_nzcv(w):
        return "MRS NZCV"
    if is_msr_nzcv(w) or is_fjcvtzs(w) or is_flag_setting(w):
        return "SETTER"
    if is_cbranch(w):
        return "CBRANCH"
    # Unconditional branch/return/call: control leaves the straight line;
    # the flags are not consumed here.
    if (w & 0x7C000000) == 0x14000000:  # B
        return "BRANCH"
    if (w & 0x7C000000) == 0x94000000:  # BL
        return "BRANCH"
    if (w & 0xFFFFFC1F) == 0xD65F0000:  # RET (incl. RETA/RETAB forms)
        return "BRANCH"
    return "OTHER"


def main(cache_dir: str) -> None:
    files = sorted(p for p in Path(cache_dir).glob("dyld_shared_cache_arm64e*")
                   if p.suffix not in (".atlas", ".symbols", ".map"))
    sites = 0
    consumer_next: dict[str, int] = {}
    consumer_within4: dict[str, int] = {}
    setter_first = 0
    branch_first = 0
    cbranch_first = 0
    neither = 0
    examples: dict[str, list[tuple[str, int, int]]] = {}
    for p in files:
        for addr, size, foff, maxp, initp in mappings(p):
            if not (initp & 4):
                continue
            words = np.fromfile(p, dtype="<u4", count=size // 4, offset=foff)
            idx = np.nonzero((words & FJC_MASK) == FJC_VAL)[0]
            for i in idx:
                sites += 1
                nxt = int(words[i + 1]) if i + 1 < len(words) else 0
                c = classify(nxt)
                if c not in ("SETTER", "BRANCH", "OTHER"):
                    consumer_next[c] = consumer_next.get(c, 0) + 1
                    consumer_within4[c] = consumer_within4.get(c, 0) + 1
                    examples.setdefault(c, []).append((p.name, int(addr) + int(i) * 4, nxt))
                    continue
                # Walk up to 3 more instructions for a consumer before a
                # setter — but only while the flags are still live and the
                # flow continues: if the next word already set the flags
                # or left the straight line, a later consumer cannot see
                # the fjcvtzs flags, so do not search past it. A conditional
                # branch (V31) also stops the walk: a setter in its
                # fall-through does not kill the flags on the taken path.
                found = None
                blocked = None
                if c == "OTHER":
                    for j in range(2, 5):
                        if i + j >= len(words):
                            break
                        cj = classify(int(words[i + j]))
                        if cj not in ("SETTER", "BRANCH", "CBRANCH", "OTHER"):
                            found = cj
                            break
                        if cj in ("SETTER", "BRANCH", "CBRANCH"):
                            blocked = cj
                            break
                if found:
                    consumer_within4[found] = consumer_within4.get(found, 0) + 1
                    examples.setdefault(found + " (within 4)", []).append(
                        (p.name, int(addr) + int(i) * 4, nxt))
                elif c == "SETTER":
                    setter_first += 1
                elif c == "BRANCH":
                    branch_first += 1
                elif c == "CBRANCH" or blocked == "CBRANCH":
                    cbranch_first += 1
                else:
                    neither += 1
    print(f"fjcvtzs sites: {sites:,}")
    print(f"\nNZCV consumer as the NEXT instruction: {sum(consumer_next.values())}")
    for k, v in sorted(consumer_next.items(), key=lambda x: -x[1]):
        print(f"  {k:28} {v:>6}")
    print(f"\nNZCV consumer within 4 instructions (before any setter): "
          f"{sum(consumer_within4.values())}")
    for k, v in sorted(consumer_within4.items(), key=lambda x: -x[1]):
        print(f"  {k:28} {v:>6}")
    print(f"\nfirst a SETTER (flags dead, fast path safe): {setter_first}")
    print(f"first a BRANCH/RET (control leaves):         {branch_first}")
    print(f"blocked by CBZ/CBNZ/TBZ/TBNZ (V31):         {cbranch_first}")
    print(f"neither consumer nor setter within 4:        {neither}")
    for k, v in sorted(examples.items()):
        print(f"\nexample {k}:")
        for name, va, nxt in v[:3]:
            print(f"  {name} va=0x{va:x} next=0x{nxt:08x}")


if __name__ == "__main__":
    main(sys.argv[1])
