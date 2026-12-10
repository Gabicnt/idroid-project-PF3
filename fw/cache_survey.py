# SPDX-License-Identifier: GPL-3.0-or-later

"""Survey a dyld shared cache for fjcvtzs stub placement (Passo 3) and for
the ldapur/stlur count (Passo 5).

The fjcvtzs stub (tools/fwprep/fjcv_stub.go, 38 words) lives out of line and
the site is patched with `b stub`, so each stub must sit within +-128 MiB of
its site and in executable memory. This survey measures, per cache file and
per executable mapping:

  - trailing zero-word slack at the end of the mapping (stubs could go there
    with no header change),
  - the address gap to the next mapping (a mapping could grow into it),
  - how many fjcvtzs sites the mapping holds and where they are,
  - ldapur/stlur counts (Passo 5),
  - whether the file's last mapping (by file offset) can grow by appending.

usage: python3 fw/cache_survey.py CACHE_DIR
"""
import struct
import sys
from pathlib import Path

import numpy as np

FJC_MASK, FJC_VAL = 0xFFFFFC00, 0x1E7E0000
# Same combined class as fw/isa_census.py (bit 22 is the L bit: 1 = LDAPUR,
# 0 = STLUR, so the census lumps them; verified against the assembler:
# ldapur x2,[x3,#-8] = 0xD95F8062, stlur x6,[x5,#8] = 0xD90080A6).
LDAPUR_STLUR_MASK, LDAPUR_STLUR_VAL = 0x3F200C00, 0x19000000
BRANCH_RANGE = 128 << 20


def mappings(path: Path):
    with path.open("rb") as f:
        hdr = f.read(0x200)
        if not hdr.startswith(b"dyld_v1"):
            raise ValueError(f"{path}: not a dyld cache (bad magic)")
        off, count = struct.unpack_from("<II", hdr, 0x10)
        f.seek(off)
        out = []
        for _ in range(count):
            addr, size, foff, maxp, initp = struct.unpack("<QQQII", f.read(32))
            out.append((addr, size, foff, maxp, initp))
        pools_off, pools_count = struct.unpack_from("<II", hdr, 0x70)
        return out, {"branch_pools": (pools_off, pools_count)}


def trailing_zero_words(words: np.ndarray) -> int:
    n = 0
    for w in words[::-1]:
        if w != 0:
            break
        n += 1
    return n


def main(cache_dir: str) -> None:
    files = sorted(p for p in Path(cache_dir).glob("dyld_shared_cache_arm64e*")
                   if p.suffix not in (".atlas", ".symbols", ".map"))
    if not files:
        print("no cache files in", cache_dir)
        return 1
    total_fjc = total_ldapur_stlur = 0
    for p in files:
        maps, hdr = mappings(p)
        print(f"== {p.name}  ({p.stat().st_size / 2**20:.1f} MiB, "
              f"branch pools off={hdr['branch_pools'][0]} count={hdr['branch_pools'][1]})")
        exec_maps = [(a, s, f, ip) for a, s, f, _, ip in maps if ip & 4]
        exec_maps.sort()
        last_foff = max((f + s, a) for a, s, f, _, _ in maps)
        for i, (addr, size, foff, initp) in enumerate(exec_maps):
            words = np.fromfile(p, dtype="<u4", count=size // 4, offset=foff)
            fjc = np.flatnonzero((words & FJC_MASK) == FJC_VAL)
            ldapur_stlur = int(np.count_nonzero(
                (words & LDAPUR_STLUR_MASK) == LDAPUR_STLUR_VAL))
            total_fjc += len(fjc)
            total_ldapur_stlur += ldapur_stlur
            slack = trailing_zero_words(words)
            gap = ""
            if i + 1 < len(exec_maps):
                nxt = exec_maps[i + 1][0]
                gap = f"gap to next mapping: {(nxt - (addr + size)) / 2**20:.1f} MiB"
            elif maps:
                gap = "last mapping (addr order)"
            is_last_file = (foff + size) == last_foff[0]
            fjc_range = ""
            if len(fjc):
                lo, hi = int(fjc[0]) * 4, int(fjc[-1]) * 4
                # Distance from the farthest site to the mapping end (stub
                # area candidate): must stay under 128 MiB.
                far = max(addr + size - (addr + lo), (addr + hi) - addr)
                fjc_range = (f"fjcvtzs {len(fjc)} at +{lo:#x}..+{hi:#x}, "
                             f"farthest site to mapping end: {far / 2**20:.1f} MiB")
            print(f"  exec {addr:#x}..{addr + size:#x} ({size / 2**20:.1f} MiB) "
                  f"foff={foff:#x}{' LAST-IN-FILE' if is_last_file else ''}")
            print(f"    trailing zero slack: {slack * 4} bytes ({slack} words); {gap}")
            print(f"    {fjc_range or 'fjcvtzs 0'}; ldapur/stlur {ldapur_stlur}")
    print(f"\ntotal: fjcvtzs {total_fjc}, ldapur/stlur {total_ldapur_stlur}")
    print(f"stub space needed if one stub per site: {total_fjc * 38 * 4 / 1024:.1f} KiB "
          f"({total_fjc} sites x 152 bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1]))
