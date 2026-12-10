#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Count `svc #0x80` (0xD4001001) sites per image in a dyld shared cache.

Same section walk as the ikernel's patch_shared_cache_fast_svc()
(loader.cpp): LC_SEGMENT_64 with initprot&4, sections with flags
0x80000400 (pure+some instructions). Counts the exact 32-bit word, so
false positives from data are negligible.

usage: python3 svc-census.py CACHE_DIR [substr...]
  With substrings, only images whose path contains one are listed.
"""
import struct
import sys
from pathlib import Path

import numpy as np

K_SVC = 0xD4001001


def mappings(path: Path):
    with path.open("rb") as f:
        hdr = f.read(0x200)
        if not hdr.startswith(b"dyld_v1"):
            return []
        off, count = struct.unpack_from("<II", hdr, 0x10)
        f.seek(off)
        out = []
        for _ in range(count):
            addr, size, foff, maxp, initp = struct.unpack("<QQQII", f.read(32))
            out.append((addr, size, foff, maxp, initp))
        return out


class Cache:
    def __init__(self, cache_dir: Path):
        self.maps = []  # (addr, size, foff, path)
        for p in sorted(cache_dir.glob("dyld_shared_cache_arm64e*")):
            if p.suffix in (".atlas", ".symbols", ".map"):
                continue
            for addr, size, foff, maxp, initp in mappings(p):
                self.maps.append((addr, size, foff, p))
        self.maps.sort()

    def read(self, addr: int, size: int) -> bytes:
        for maddr, msize, foff, p in self.maps:
            if maddr <= addr and addr + size <= maddr + msize:
                with p.open("rb") as f:
                    f.seek(foff + (addr - maddr))
                    return f.read(size)
        return b""


def is_safe_svc_next(nxt: int) -> bool:
    return (nxt == 0xD65F03C0 or nxt == 0xD65F0FFF or nxt == 0xD65F0BFF or
            (nxt & 0xFF00001F) == 0x54000003 or (nxt & 0xFF00001F) == 0x54000002)


def main(cache_dir: str, only: list[str]) -> None:
    cache = Cache(Path(cache_dir))
    main_file = Path(cache_dir) / "dyld_shared_cache_arm64e"
    with main_file.open("rb") as f:
        hdr = f.read(0x400)
        img_off, img_count = struct.unpack_from("<II", hdr, 0x1C0)
        f.seek(img_off)
        images = []
        for _ in range(img_count):
            address, mod_time, inode, path_off, pad = struct.unpack("<QQQII", f.read(32))
            images.append((address, path_off))
        paths = {}
        for address, path_off in images:
            f.seek(path_off)
            raw = b""
            while True:
                b = f.read(1)
                if not b or b == b"\x00":
                    break
                raw += b
            paths[address] = raw.decode()

    rows = []
    for address, path in sorted(paths.items()):
        mh = cache.read(address, 32)
        if len(mh) < 32 or struct.unpack_from("<I", mh, 0)[0] != 0xFEEDFACF:
            continue
        ncmds, sizeofcmds = struct.unpack_from("<II", mh, 16)
        cmds = cache.read(address + 32, sizeofcmds)
        if len(cmds) < sizeofcmds:
            continue
        svc = 0
        patchable = 0
        at = 0
        for _ in range(ncmds):
            if at + 8 > len(cmds):
                break
            cmd, ln = struct.unpack_from("<II", cmds, at)
            if ln < 8 or ln > len(cmds) - at:
                break
            if cmd == 0x19 and ln >= 72:  # LC_SEGMENT_64
                initprot, nsects = struct.unpack_from("<II", cmds, at + 60)
                if initprot & 4:
                    for s in range(nsects):
                        if 72 + (s + 1) * 80 > ln:
                            break
                        sect = cmds[at + 72 + s * 80: at + 72 + (s + 1) * 80]
                        saddr, ssize = struct.unpack_from("<QQ", sect, 32)
                        sflags, = struct.unpack_from("<I", sect, 64)
                        if not (sflags & 0x80000400) or ssize < 4:
                            continue
                        words = np.frombuffer(cache.read(saddr, ssize & ~3),
                                               dtype="<u4")
                        hits = np.nonzero(words == K_SVC)[0]
                        svc += len(hits)
                        for i in hits:
                            if i + 1 < len(words) and is_safe_svc_next(int(words[i + 1])):
                                patchable += 1
            at += ln
        rows.append((svc, patchable, path))

    total = sum(s for s, _, _ in rows)
    total_patch = sum(p for _, p, _ in rows)
    print(f"images: {len(rows)}, total svc sites in executable sections: {total:,} "
          f"({total_patch:,} patchable = svc + safe next insn)")
    rows.sort(key=lambda r: (-r[0], r[2]))
    print(f"{'svc sites':>10}  {'patchable':>9}  image")
    for svc, patchable, path in rows:
        if only and not any(o in path for o in only):
            continue
        if svc == 0 and patchable == 0 and not only:
            continue
        print(f"{svc:>10,}  {patchable:>9,}  {path}")
    if only:
        sub = sum(s for s, _, p in rows if any(o in p for o in only))
        subp = sum(p for _, p, pp in rows if any(o in pp for o in only))
        print(f"{'':>10}  {'':>9}  subtotal listed: {sub:,} svc / {subp:,} patchable "
              f"({100.0 * sub / total:.1f}% of all svc sites)")


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2:])
