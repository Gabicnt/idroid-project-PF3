// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"encoding/binary"
	"errors"
	"flag"
	"fmt"
	"math/bits"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"sort"
	"strconv"
	"strings"
	"sync"
	"syscall"
)

// The shared cache, prepared for a host that maps it itself. ikernel maps the cache at its
// unslid base (slide 0) and runs arm64e code with the pointer-authentication keys off, so a
// signed pointer is the plain pointer. This does once, in place, what the kernel and dyld
// would do at every boot:
//
//   - applies slide info v5 with slide 0: every chained rebase becomes the raw pointer
//     (regular: value_add + offset | high8 << 56; auth: value_add + offset, no signature);
//   - rewrites `mrs xN, tpidrro_el0` to `mov xN, x18` in executable mappings (Linux keeps
//     TPIDRRO_EL0 at zero; ikernel keeps the guest's thread pointer in x18, which Apple's
//     ABI leaves to the platform);
//   - rewrites, by pattern in every executable mapping, the ARMv8.3 PAuth/JSCVT (and v8.4
//     LDAPUR/STLUR) instructions the Kryo 585 cannot execute (isa_rewrite.go);
//   - rewrites the address-authentication instructions to their plain forms, and LDAPR to
//     LDAR for a host without RCpc (rewriteCode);
//   - and makes the code patches below.
//
// The rebases are not idempotent: a file is prepared once, from the firmware's own.
//
// A prepared cache carries its format version beside it (cacheFormatMarkerName), so the
// app can tell a cache an older fwprep made from this one: a cache without the marker,
// or with an older version, was prepared by a fwprep whose bytes differ (the dry-merge's
// fwprep rewrote libcorecrypto, which the FIPS self-test hashes; this one does not, and
// its fjcvtzs stubs are larger), and must be prepared again from the firmware
// (fwprep recache). Bump cacheFormatVersion whenever anything that changes the prepared
// bytes changes: the rewrite rules, the code patches, the stub layout, the slide handling.
// The marker's second line records the options that prepared this cache; only the first
// line is read back (readCacheFormatVersion).
const cacheFormatVersion = 1
const cacheFormatMarkerName = ".idroid-cache-format"

// writeCacheFormatMarker records that the cache files in dir are the prepared output of
// this fwprep. detail is the second line, informational only (which options, or that this
// was a patch-only run); only the first line is read back.
func writeCacheFormatMarker(dir, detail string) error {
	text := fmt.Sprintf("idroid-cache-format %d\n%s\n", cacheFormatVersion, detail)
	return os.WriteFile(filepath.Join(dir, cacheFormatMarkerName), []byte(text), 0o644)
}

// readCacheFormatVersion is the format version the marker in dir claims, or 0 where
// there is no marker, it cannot be read, or it is not this format: 0 is "prepared by a
// fwprep from before the marker", which is always stale.
func readCacheFormatVersion(dir string) int {
	b, err := os.ReadFile(filepath.Join(dir, cacheFormatMarkerName))
	if err != nil {
		return 0
	}
	line, _, _ := strings.Cut(string(b), "\n")
	rest, ok := strings.CutPrefix(line, "idroid-cache-format ")
	if !ok {
		return 0
	}
	v, err := strconv.Atoi(rest)
	if err != nil || v < 0 {
		return 0
	}
	return v
}

const (
	pageAttrNoRebase = 0xFFFF
	mrsTpidrroMask   = 0xFFFFFFE0
	mrsTpidrro       = 0xD53BD060
	movFromX18       = 0xAA1203E0
)

type codePatch struct {
	addr   uint64
	expect []uint32
	words  []uint32
}

func branch(from, to uint64) uint32 { return 0x14000000 | uint32(((to-from)>>2)&0x3FFFFFF) }

// Code patches, by unslid address (a patch already made is left; expect, where given, is
// what must be there otherwise). New ones go here; `fwprep cache -patch-only` adds them to
// a prepared cache.
var codePatches = []codePatch{
	// QuartzCore: no Metal device exists, so the window server composites in software.
	// CA::WindowServer::AccelServer::renderer() becomes a jump to Server::sw_renderer()
	// (the CPU renderer every server carries); render_update/render_surface take whatever
	// renderer() returns. (Where the GPU's host runs, ikernel undoes this at load:
	// kernel/loader.cpp.)
	{0x184301BB4, []uint32{0xD503237F}, []uint32{branch(0x184301BB4, 0x1846713D8)}},
	// CAMetalContextCreate() waits 30 s for an IOAcceleratorES service: return NULL at once.
	{0x1846BA540, nil, []uint32{0xD2800000, 0xD65F03C0}},
}

var le = binary.LittleEndian

// fileBytes is the bytes of one cache file, with bounds-checked reads.
// Every access that indexes the file goes through it: a truncated or
// corrupted cache is an error, never a panic. The file's own header
// values (offsets, counts, sizes) are suggestions from the file, not
// facts — they are checked against len(b) before any indexing.
type fileBytes struct {
	b []byte
}

// need fails when [off, off+n) runs past the end of the file. The
// arithmetic is overflow-safe: the check is done by subtraction, never
// by adding off+n.
func (f fileBytes) need(off, n uint64) error {
	if off > uint64(len(f.b)) || n > uint64(len(f.b))-off {
		return fmt.Errorf("offset %#x + %#x beyond end of file (%#x bytes)", off, n, len(f.b))
	}
	return nil
}

func (f fileBytes) u32(off uint64) (uint32, error) {
	if err := f.need(off, 4); err != nil {
		return 0, err
	}
	return le.Uint32(f.b[off:]), nil
}

func (f fileBytes) u64(off uint64) (uint64, error) {
	if err := f.need(off, 8); err != nil {
		return 0, err
	}
	return le.Uint64(f.b[off:]), nil
}

// table checks a table of count entries of stride bytes at off against
// the bytes that actually exist, by division so the check itself cannot
// overflow (binio's Table): count > (len-off)/stride means the table
// overruns the file.
func (f fileBytes) table(off uint64, count uint32, stride uint64) error {
	if off > uint64(len(f.b)) {
		return fmt.Errorf("table at %#x beyond end of file (%#x bytes)", off, len(f.b))
	}
	if uint64(count) > (uint64(len(f.b))-off)/stride {
		return fmt.Errorf("table at %#x with %d entries of %#x bytes overruns end of file (%#x bytes)", off, count, stride, len(f.b))
	}
	return nil
}

// add64 returns a+b and whether the sum overflowed.
func add64(a, b uint64) (uint64, bool) {
	s := a + b
	return s, s < a
}

// errNotCache marks a file that maps fine but is not a dyld shared
// cache (wrong magic): the caller skips it silently, as the loader
// does, instead of failing the run.
var errNotCache = errors.New("not a dyld shared cache")

type mapping struct {
	addr, size, foff, sfoff, sfsize uint64
	initp                           uint32
}

func slideMappings(b []byte) ([]mapping, error) {
	f := fileBytes{b}
	off, err := f.u32(0x138)
	if err != nil {
		return nil, err
	}
	count, err := f.u32(0x13c)
	if err != nil {
		return nil, err
	}
	if off == 0 {
		return nil, nil
	}
	if err := f.table(uint64(off), count, 56); err != nil {
		return nil, err
	}
	var out []mapping
	for i := uint32(0); i < count; i++ {
		p := b[uint64(off)+uint64(i)*56:]
		m := mapping{addr: le.Uint64(p), size: le.Uint64(p[8:]), foff: le.Uint64(p[16:]),
			sfoff: le.Uint64(p[24:]), sfsize: le.Uint64(p[32:]), initp: le.Uint32(p[52:])}
		// The mapping's bytes and its slide info must be inside the
		// file: a header that claims more than the file holds is a
		// truncated or corrupted cache, not a mapping to scan.
		if err := f.need(m.foff, m.size); err != nil {
			return nil, fmt.Errorf("slide mapping at %#x: %w", m.addr, err)
		}
		if err := f.need(m.sfoff, m.sfsize); err != nil {
			return nil, fmt.Errorf("slide mapping at %#x: slide info: %w", m.addr, err)
		}
		out = append(out, m)
	}
	return out, nil
}

func plainMappings(b []byte) ([]mapping, error) {
	f := fileBytes{b}
	off, err := f.u32(0x10)
	if err != nil {
		return nil, err
	}
	count, err := f.u32(0x14)
	if err != nil {
		return nil, err
	}
	if err := f.table(uint64(off), count, 32); err != nil {
		return nil, err
	}
	var out []mapping
	for i := uint32(0); i < count; i++ {
		p := b[uint64(off)+uint64(i)*32:]
		m := mapping{addr: le.Uint64(p), size: le.Uint64(p[8:]), foff: le.Uint64(p[16:]), initp: le.Uint32(p[28:])}
		if err := f.need(m.foff, m.size); err != nil {
			return nil, fmt.Errorf("mapping at %#x: %w", m.addr, err)
		}
		out = append(out, m)
	}
	return out, nil
}

func applySlideV5(b []byte, m mapping) (int, error) {
	f := fileBytes{b}
	// The slide info lives at [m.sfoff, m.sfoff+m.sfsize): it must be
	// inside the file before any of it is read.
	if err := f.need(m.sfoff, m.sfsize); err != nil {
		return 0, fmt.Errorf("mapping at %#x: slide info: %w", m.addr, err)
	}
	s := b[m.sfoff : m.sfoff+m.sfsize]
	if len(s) < 24 {
		return 0, fmt.Errorf("mapping at %#x: slide info too short (%d bytes)", m.addr, len(s))
	}
	version, pageSize, count := le.Uint32(s), le.Uint32(s[4:]), le.Uint32(s[8:])
	if version != 5 {
		return 0, fmt.Errorf("slide info v%d not handled (mapping at %#x)", version, m.addr)
	}
	if pageSize == 0 {
		return 0, fmt.Errorf("mapping at %#x: slide info has page size 0", m.addr)
	}
	// The page-start table (24 + count*2 bytes) must fit in the slide
	// info; the count comes from the file, so the check is done in
	// uint64 and never multiplies the untrusted count.
	if 24+uint64(count)*2 > uint64(len(s)) {
		return 0, fmt.Errorf("mapping at %#x: slide info page table (%d pages) overruns %d bytes of slide info", m.addr, count, len(s))
	}
	valueAdd := le.Uint64(s[16:])
	fixed := 0
	for page := uint32(0); page < count; page++ {
		start := le.Uint16(s[24+page*2:])
		if start == pageAttrNoRebase {
			continue
		}
		// loc is computed with overflow-checked arithmetic: the page
		// offset and the start both come from the file, and a wrapped
		// sum would land on the wrong bytes.
		hi, lo := bits.Mul64(uint64(page), uint64(pageSize))
		if hi != 0 {
			return fixed, fmt.Errorf("mapping at %#x: page %d offset overflows", m.addr, page)
		}
		loc, overflow := add64(m.foff, lo)
		if overflow {
			return fixed, fmt.Errorf("mapping at %#x: page %d offset overflows", m.addr, page)
		}
		loc, overflow = add64(loc, uint64(start))
		if overflow {
			return fixed, fmt.Errorf("mapping at %#x: page %d start offset overflows", m.addr, page)
		}
		for {
			// Every chained fixup is checked before it is read or
			// written: the chain comes from the file, and a corrupt
			// chain would otherwise walk past the end of the file.
			if err := f.need(loc, 8); err != nil {
				return fixed, fmt.Errorf("mapping at %#x: chained fixup: %w", m.addr, err)
			}
			raw := le.Uint64(b[loc:])
			offset := raw & (1<<34 - 1)
			next := (raw >> 52) & 0x7FF
			var value uint64
			if raw>>63 != 0 {
				value = valueAdd + offset
			} else {
				value = (valueAdd + offset) | ((raw>>34)&0xFF)<<56
			}
			le.PutUint64(b[loc:], value)
			fixed++
			if next == 0 {
				break
			}
			loc += next * 8
		}
	}
	return fixed, nil
}

func rewriteTpidrroRange(b []byte, m mapping, start, end uint64) int {
	n := 0
	// Clamp the range to the file: a mapping whose range runs past the
	// end of a truncated file scans only the bytes that exist.
	if start > uint64(len(b)) {
		return 0
	}
	if end > uint64(len(b)) {
		end = uint64(len(b))
	}
	for off := start; off+4 <= end; off += 4 {
		if w := le.Uint32(b[off:]); w&mrsTpidrroMask == mrsTpidrro {
			le.PutUint32(b[off:], movFromX18|(w&0x1F))
			n++
		}
	}
	return n
}

func rewriteTpidrro(b []byte, m mapping) int {
	return rewriteTpidrroRange(b, m, m.foff, m.foff+m.size)
}

// scanChunkSize is the scan chunk: 64 MiB. A multiple of 4, so every chunk
// boundary falls on a word boundary relative to the range start and no
// 4-byte word is split across chunks — the parallel scan reads exactly the
// same words as the single-thread scan.
const scanChunkSize = 64 << 20

// scanChunks splits the file range [start, end) into chunks of at most
// chunkSize bytes. chunkSize is rounded down to a multiple of 4 (at least
// 4), so every chunk starts on a word boundary relative to the range start;
// the chunks tile the range exactly once, with no gaps and no overlap, and
// the last chunk is clamped to the end of the range (a trailing partial
// word, if the size is not a multiple of 4, is skipped by the scan loop
// exactly as in the single-thread scan).
func scanChunks(start, end, chunkSize uint64) [][2]uint64 {
	chunkSize &^= 3
	if chunkSize == 0 {
		chunkSize = 4
	}
	var out [][2]uint64
	for s := start; s < end; {
		e := s + chunkSize
		if e > end {
			e = end
		}
		out = append(out, [2]uint64{s, e})
		s = e
	}
	return out
}

// With the address keys off (ikernel turns them off on a host that has them) an
// authenticated branch is the plain branch, a PAC/AUT leaves its register alone and LDRAA
// is a load from the unsigned address. A host without PAuth traps on each of them (ikernel
// then does it in software: kernel/isa_compat.cpp), and the cache has some 34 million of
// them, one in most functions' return: so they become their plain forms here, on every
// host. XPACD becomes a NOP too: the data pointers it strips were never signed (a canonical
// user address has nothing where the signature would be), and dyld4 strips one in each
// step of its loader lists (AuthenticatedValue). PACGA (a keyed hash: there is no plain
// form), LDRAA whose offset no LDR takes and FJCVTZS are left; so is code outside the
// cache (dyld itself, the programs).
// Two more are rewritten only for a host without PAuth (Options.NoPauth), where each is a
// trap and ikernel does in software exactly what the plain form does; a host with PAuth
// runs them as they are. XPACI becomes a NOP: the compiler strips a code pointer to check
// it before a tail call. And the stubs between the images lose their BRAA (rewriteStubs).
// LDAPR (RCpc, Armv8.3) becomes LDAR, whose ordering is stronger, only for a host without
// RCpc (Options.Ldar): on one that has it LDAR would be the slower. The cache has some
// 166,000 of them.
// Only instruction sections are looked at: the cache's executable mappings also hold
// strings and constants, which a pattern of 19 fixed bits would match now and then.
const (
	machMagic64    = 0xFEEDFACF
	cpuTypeArm64   = 0x0100000C
	lcSegment64    = 0x19
	lcIDDylib      = 0xD
	sectInstrPure  = 0x80000000
	sectInstrSome  = 0x00000400
	insnNop        = 0xD503201F
	insnRet        = 0xD65F03C0
	insnRetaa      = 0xD65F0BFF
	insnRetab      = 0xD65F0FFF
	insnBr         = 0xD61F0000 // BLR: | 1<<21
	authBranchMask = 0xFFDFF800
	authBranchReg  = 0xD71F0800 // BRAA/BRAB/BLRAA/BLRAB Xn, Xm
	authBranchZero = 0xD61F0800 // BRAAZ/BRABZ/BLRAAZ/BLRABZ Xn (Rm = 31)
	pacAutMask     = 0xFFFFE000
	pacAut         = 0xDAC10000 // PACIA..AUTDB Xd, Xn
	pacAutZero     = 0xDAC12000 // PACIZA..AUTDZB Xd (Rn = 31)
	xpacdMask      = 0xFFFFFFE0
	xpacd          = 0xDAC147E0 // XPACD Xd
	xpaci          = 0xDAC143E0 // XPACI Xd
	stubLoad       = 0xF9400230 // LDR X16, [X17]
	stubBranch     = 0xD71F0A11 // BRAA X16, X17
	ldraaMask      = 0xFF200400
	ldraa          = 0xF8200400 // LDRAA/LDRAB Xt, [Xn, #imm]{!}
	ldrUnsignedOff = 0xF9400000 // LDR Xt, [Xn, #imm12*8]
	ldurUnscaled   = 0xF8400000 // LDUR Xt, [Xn, #imm9]
	ldrPreIndex    = 0xF8400C00 // LDR Xt, [Xn, #imm9]!
	ldaprMask      = 0x3FFFFC00
	ldapr          = 0x38BFC000 // LDAPR{B,H} Wt/Xt, [Xn] (size in bits 31:30)
	ldar           = 0x08DFFC00 // LDAR{B,H} Wt/Xt, [Xn]
)

// plainLdapr is LDAPR's LDAR, or 0 where w is no LDAPR.
func plainLdapr(w uint32) uint32 {
	if w&ldaprMask != ldapr {
		return 0
	}
	return ldar | w&0xC00003FF
}

// plainPauth is w's plain form, or 0 where w is none of the rewritten ones.
func plainPauth(w uint32) uint32 {
	switch {
	case w == insnRetaa || w == insnRetab:
		return insnRet
	case w&authBranchMask == authBranchReg,
		w&authBranchMask == authBranchZero && w&0x1F == 0x1F:
		return insnBr | w&(1<<21) | w&(0x1F<<5)
	case w&pacAutMask == pacAut,
		w&pacAutMask == pacAutZero && (w>>5)&0x1F == 0x1F,
		w&xpacdMask == xpacd:
		return insnNop
	case w&ldraaMask == ldraa:
		rn, rt := (w>>5)&0x1F, w&0x1F
		off := (int32((w>>12)&0x1FF) - int32((w>>13)&0x200)) * 8 // S:imm9, signed, in bytes
		switch {
		case w&(1<<11) != 0: // pre-index, written back
			if rn == rt || off < -256 || off > 255 {
				return 0
			}
			return ldrPreIndex | uint32(off)&0x1FF<<12 | rn<<5 | rt
		case off >= 0:
			return ldrUnsignedOff | uint32(off/8)<<10 | rn<<5 | rt
		case off >= -256:
			return ldurUnscaled | uint32(off)&0x1FF<<12 | rn<<5 | rt
		}
	}
	return 0
}

// Images whose code checks itself: corecrypto's FIPS self-test at start-up hashes its own
// __TEXT and fails on any change to it (launchd then stops the boot).
// The run-time half lives in kernel/codekeep.h (kCodeKeepPaths): patch-on-first-trap
// must never rewrite a site inside one of these either — keep the two lists in sync.
var codeKeep = map[string]bool{"/usr/lib/system/libcorecrypto.dylib": true}

// rewriteStubs rewrites the stubs of an executable mapping that holds no image. A call
// from one image to another goes through a stub, which loads the target from the caller's
// __auth_got and ends in BRAA X16, X17; the cache moves the stubs out of the images into
// mappings of their own, with no Mach-O header and so no section to tell code from data.
// Only the stub's last two instructions together are matched (64 fixed bits).
func rewriteStubs(b []byte, m mapping) int {
	n := 0
	for off, end := m.foff, m.foff+m.size; off+8 <= end; off += 4 {
		if le.Uint32(b[off:]) == stubLoad && le.Uint32(b[off+4:]) == stubBranch {
			le.PutUint32(b[off+4:], plainPauth(stubBranch))
			n++
		}
	}
	return n
}

// rewriteCode rewrites the instruction sections of the images whose Mach-O header lies in
// the executable mapping m (an image's __TEXT, header first, is in one mapping), and for
// a host without PAuth the stubs of a mapping without any.
func rewriteCode(b []byte, m mapping, o Options) int {
	n, images := 0, 0
	end := m.foff + m.size
	for h := m.foff; h+32 <= end; h += 0x1000 {
		if le.Uint32(b[h:]) != machMagic64 || le.Uint32(b[h+4:]) != cpuTypeArm64 {
			continue
		}
		images++
		ncmds, cmdsEnd := le.Uint32(b[h+16:]), h+32+uint64(le.Uint32(b[h+20:]))
		if cmdsEnd > end {
			continue
		}
		// The load commands: (offset, cmd, size) of each that fits.
		var cmds [][3]uint64
		for i, lc := uint32(0), h+32; i < ncmds && lc+8 <= cmdsEnd; i++ {
			cmd, size := le.Uint32(b[lc:]), uint64(le.Uint32(b[lc+4:]))
			if size < 8 || lc+size > cmdsEnd {
				break
			}
			cmds = append(cmds, [3]uint64{lc, uint64(cmd), size})
			lc += size
		}
		if codeKeep[installName(b, cmds)] {
			continue
		}
		for _, c := range cmds {
			lc, size := c[0], c[2]
			if c[1] != lcSegment64 || size < 72 {
				continue
			}
			nsects := uint64(le.Uint32(b[lc+64:]))
			for s := lc + 72; s+80 <= lc+size && nsects > 0; s, nsects = s+80, nsects-1 {
				addr, ssize, flags := le.Uint64(b[s+32:]), le.Uint64(b[s+40:]), le.Uint32(b[s+64:])
				if flags&(sectInstrPure|sectInstrSome) == 0 || addr < m.addr || addr+ssize > m.addr+m.size {
					continue
				}
				from := m.foff + addr - m.addr
				for off := from; off+4 <= from+ssize; off += 4 {
					w := le.Uint32(b[off:])
					p := plainPauth(w)
					if p == 0 && o.NoPauth && w&xpacdMask == xpaci {
						p = insnNop
					}
					if p == 0 && o.Ldar {
						p = plainLdapr(w)
					}
					if p != 0 {
						le.PutUint32(b[off:], p)
						n++
					}
				}
			}
		}
	}
	if images == 0 && o.NoPauth {
		n += rewriteStubs(b, m)
	}
	return n
}

// installName is the image's LC_ID_DYLIB name, or "".
func installName(b []byte, cmds [][3]uint64) string {
	for _, c := range cmds {
		lc, size := c[0], c[2]
		if c[1] != lcIDDylib || size < 24 {
			continue
		}
		at := uint64(le.Uint32(b[lc+8:]))
		if at >= size {
			return ""
		}
		name := b[lc+at : lc+size]
		if i := bytes.IndexByte(name, 0); i >= 0 {
			name = name[:i]
		}
		return string(name)
	}
	return ""
}

// The same two patches for the QuartzCore of watchOS 27.2 (24S118, Watch7,1). The words this
// list replaces are kept beside the cache (restoreFile), and ikernel puts them back at load
// where the GPU's host runs (kernel/loader.cpp).
var watchCodePatches = []codePatch{
	{0x183ACA964, []uint32{0xD503237F}, []uint32{branch(0x183ACA964, 0x183DB7730)}},
	{0x183E08B14, nil, []uint32{0xD2800000, 0xD65F03C0}},
	// NanoTimeKit: without a Metal device every face is unavailable (NTKFaceStyleIsAvailable
	// asks NTKGPUIsEnabled first), and the face gallery's loading is not written for that: a
	// bundle's default face is nil, an array is made of its options, and ClockFace ends on
	// the exception, again at each start, a few seconds apart, so the face flickers. The block
	// that loads one bundle's gallery faces (-[NTKFacesBundleArrayGalleryCollection
	// loadFaces]'s) returns at once: the gallery is empty where no face could be added
	// anyway.
	{0x1C3C03CFC, []uint32{0xD503237F}, []uint32{0xD65F03C0}},
}

// The patches of the caches that have their own, by the UUID in the main file's header;
// every other cache gets codePatches, which fail on a cache they were not made for.
var patchesByCache = map[string][]codePatch{
	"5d2c3c24243038ad87c8de1e45cab89c": watchCodePatches,
}

// selectCodePatches chooses the patches for the cache in dir, for the calls that follow.
func selectCodePatches(dir string) {
	activePatches = codePatches
	replaced.Lock()
	replaced.uuid, replaced.words = "", map[uint64]uint32{}
	replaced.Unlock()
	f, err := os.Open(filepath.Join(dir, "dyld_shared_cache_arm64e"))
	if err != nil {
		return
	}
	defer f.Close()
	uuid := make([]byte, 16)
	if _, err := f.ReadAt(uuid, 0x58); err != nil {
		return
	}
	if p, ok := patchesByCache[fmt.Sprintf("%x", uuid)]; ok {
		activePatches = p
		replaced.Lock()
		replaced.uuid = fmt.Sprintf("%x", uuid)
		replaced.words = map[uint64]uint32{}
		replaced.Unlock()
	}
}

// What the patches of a cache with a list of its own replaced, by address: the words that
// were in this copy of the firmware, kept on the device beside the cache so that ikernel can
// put them back for a system with a GPU. They are never in this repository: the file is made
// from the user's firmware when it is prepared. A cache patched by an fwprep that kept no
// such file has none (a patch already made tells nothing of what was there), and is not
// restored: its system draws on the CPU as before, until its firmware is installed again.
//
//	uuid 5d2c3c24243038ad87c8de1e45cab89c     the cache's, from its header
//	183aca964 xxxxxxxx                        address and word, hexadecimal, one a line
const restoreFile = "idroid-restore"

var replaced struct {
	sync.Mutex
	uuid  string // "" where the cache has no list of its own: nothing is kept
	words map[uint64]uint32
}

// saveReplaced adds what this run's patches replaced to dir's restoreFile. A word the file
// already has for the cache stays: it is the firmware's.
func saveReplaced(dir string) error {
	replaced.Lock()
	defer replaced.Unlock()
	if replaced.uuid == "" || len(replaced.words) == 0 {
		return nil
	}
	path := filepath.Join(dir, restoreFile)
	words := map[uint64]uint32{}
	for a, w := range replaced.words {
		words[a] = w
	}
	if b, err := os.ReadFile(path); err == nil {
		lines := strings.Split(string(b), "\n")
		if len(lines) > 0 && lines[0] == "uuid "+replaced.uuid {
			for _, l := range lines[1:] {
				var a uint64
				var w uint32
				if n, _ := fmt.Sscanf(l, "%x %x", &a, &w); n == 2 {
					words[a] = w
				}
			}
		}
	}
	addrs := make([]uint64, 0, len(words))
	for a := range words {
		addrs = append(addrs, a)
	}
	sort.Slice(addrs, func(i, j int) bool { return addrs[i] < addrs[j] })
	var out strings.Builder
	fmt.Fprintf(&out, "uuid %s\n", replaced.uuid)
	for _, a := range addrs {
		fmt.Fprintf(&out, "%x %08x\n", a, words[a])
	}
	return writeFileAtomic(path, []byte(out.String()))
}

var activePatches = codePatches

// isaSections returns the file-offset ranges of the instruction sections of
// the images whose Mach-O header lies in the executable mapping m — the
// ranges the pattern scan (rewriteISA, and the tpidrro pass with it) looks
// at. The header walk mirrors rewriteCode's: only sections flagged
// S_ATTR_PURE_INSTRUCTIONS or S_ATTR_SOME_INSTRUCTIONS count, and an image
// in codeKeep (corecrypto: its FIPS self-test hashes its own __TEXT)
// contributes no sections at all, so the scan never touches it. A mapping
// with no Mach-O header (the stubs' own mappings, handled by rewriteStubs
// in rewriteCode) contributes nothing: the scan used to walk the whole
// mapping, which also rewrote pattern-matching words in strings, constants
// and data — false positives the section walk does not produce.
func isaSections(b []byte, m mapping) [][2]uint64 {
	var out [][2]uint64
	end := m.foff + m.size
	for h := m.foff; h+32 <= end; h += 0x1000 {
		if le.Uint32(b[h:]) != machMagic64 || le.Uint32(b[h+4:]) != cpuTypeArm64 {
			continue
		}
		ncmds, cmdsEnd := le.Uint32(b[h+16:]), h+32+uint64(le.Uint32(b[h+20:]))
		if cmdsEnd > end {
			continue
		}
		// The load commands: (offset, cmd, size) of each that fits.
		var cmds [][3]uint64
		for i, lc := uint32(0), h+32; i < ncmds && lc+8 <= cmdsEnd; i++ {
			cmd, size := le.Uint32(b[lc:]), uint64(le.Uint32(b[lc+4:]))
			if size < 8 || lc+size > cmdsEnd {
				break
			}
			cmds = append(cmds, [3]uint64{lc, uint64(cmd), size})
			lc += size
		}
		if codeKeep[installName(b, cmds)] {
			continue
		}
		for _, c := range cmds {
			lc, size := c[0], c[2]
			if c[1] != lcSegment64 || size < 72 {
				continue
			}
			nsects := uint64(le.Uint32(b[lc+64:]))
			for s := lc + 72; s+80 <= lc+size && nsects > 0; s, nsects = s+80, nsects-1 {
				addr, ssize, flags := le.Uint64(b[s+32:]), le.Uint64(b[s+40:]), le.Uint32(b[s+64:])
				if flags&(sectInstrPure|sectInstrSome) == 0 || addr < m.addr || addr+ssize > m.addr+m.size {
					continue
				}
				from := m.foff + addr - m.addr
				out = append(out, [2]uint64{from, from + ssize})
			}
		}
	}
	return out
}

// scanJob is one chunk of one instruction section of one executable mapping
// of one mapped cache file: the unit the scan pool runs. res is the job's
// own result slot (one slot per job, written only by the worker that runs
// it), so no lock is needed to collect the results.
type scanJob struct {
	b          []byte
	m          mapping
	start, end uint64
	opts       isaRewriteOptions
	res        *scanResult
}

type scanResult struct {
	tpidrro int
	counts  isaCounts
}

// runScanJobs runs the jobs on the one worker pool (`workers` goroutines,
// the same pool that used to prepare one file each) and waits for them
// all. The scan of a chunk is the tpidrro rewrite plus the ISA rewrite
// over that chunk's range; chunks are independent (each word is read and
// written by exactly one chunk), so the results add up to the
// single-thread scan. There is no second pool: this is the pool, and the
// slide and the code patches stay sequential in the caller.
func runScanJobs(jobs []scanJob) {
	if len(jobs) == 0 {
		return
	}
	next := make(chan scanJob)
	var wg sync.WaitGroup
	for i := 0; i < workers; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for j := range next {
				j.res.tpidrro = rewriteTpidrroRange(j.b, j.m, j.start, j.end)
				j.res.counts = rewriteISARange(j.b, j.m, j.start, j.end, j.opts)
			}
		}()
	}
	for _, j := range jobs {
		next <- j
	}
	close(next)
	wg.Wait()
}

// Applies the code patches to one cache file, and reports which patch
// addresses it applied (V15): a patch that matches no mapping in this
// file is not an error here — a multi-file cache keeps each library in
// one file, so QuartzCore's patches live in exactly one of them — but
// the caller aggregates the addresses over all files and errors when a
// patch was applied nowhere in a whole cache, so a patch whose address
// moved is caught instead of silently skipped.
func applyCodePatches(b []byte) ([]uint64, error) {
	applied := []uint64{}
	mappings, err := plainMappings(b)
	if err != nil {
		return applied, err
	}
	for _, p := range activePatches {
		for _, m := range mappings {
			// Overflow-safe range check: p.addr must be inside the
			// mapping, computed by subtraction so m.addr+m.size can
			// never wrap.
			if p.addr < m.addr || p.addr-m.addr >= m.size {
				continue
			}
			off := m.foff + p.addr - m.addr
			// The patch words must be inside the file: a patch at the
			// very end of a truncated mapping would otherwise read
			// and write past the end.
			f := fileBytes{b}
			if err := f.need(off, 4*uint64(len(p.words))); err != nil {
				return applied, fmt.Errorf("patch at %#x: %w", p.addr, err)
			}
			if err := f.need(off, 4*uint64(len(p.expect))); err != nil {
				return applied, fmt.Errorf("patch at %#x: %w", p.addr, err)
			}
			same := true
			for i, w := range p.words {
				same = same && le.Uint32(b[off+uint64(i)*4:]) == w
			}
			if !same {
				for i, w := range p.expect {
					if have := le.Uint32(b[off+uint64(i)*4:]); have != w {
						return applied, fmt.Errorf("patch at %#x: found %#x, not %#x", p.addr, have, w)
					}
				}
				replaced.Lock()
				for i, w := range p.words {
					if replaced.uuid != "" {
						replaced.words[p.addr+uint64(i)*4] = le.Uint32(b[off+uint64(i)*4:])
					}
					le.PutUint32(b[off+uint64(i)*4:], w)
				}
				replaced.Unlock()
			}
			applied = append(applied, p.addr)
			break
		}
	}
	return applied, nil
}

// Every code patch must have landed somewhere (V15): a patch whose
// address moved out of the cache (a firmware change) used to pass
// silently, and the guest then ran the unpatched code. `wholeCache`
// says the directory holds the main cache file: only then is a patch
// that applied nowhere an error — a single subcache legitimately holds
// no QuartzCore, so there it is only a warning on stderr, where the
// panel's fwprep.log keeps it.
func checkPatchesApplied(applied map[uint64]bool, wholeCache bool) error {
	for _, p := range activePatches { // the list selectCodePatches chose for this cache
		if applied[p.addr] {
			continue
		}
		if wholeCache {
			return fmt.Errorf("patch at %#x: address not in any mapping", p.addr)
		}
		fmt.Fprintf(os.Stderr, "fwprep: warning: patch at %#x: address not in any mapping\n", p.addr)
	}
	return nil
}

// Options are the host-dependent parts of the preparation.
type Options struct {
	Ldar    bool // LDAPR to LDAR: for a host without RCpc
	NoPauth bool // XPACI to NOP, the stubs' BRAA to BR: for a host without PAuth
}

// HostOptions are the options for the machine fwprep runs on (the phone, when the app
// installs the firmware). Elsewhere (a Mac preparing a cache for a device) they are the
// defaults, which suit a host with every feature.
func HostOptions() Options {
	// The phone's build is GOOS=android, which "linux" does not match: NoPauth looks for
	// both. Ldar is left as it was, so that this changes nothing on a phone with PAuth.
	linux := runtime.GOOS == "linux" || runtime.GOOS == "android"
	return Options{
		Ldar:    runtime.GOOS == "linux" && runtime.GOARCH == "arm64" && !hostHWCap(hwcapLRCPC),
		NoPauth: linux && runtime.GOARCH == "arm64" && !hostHWCap(hwcapPACA),
	}
}

const (
	atHWCap    = 16
	hwcapLRCPC = 1 << 15
	hwcapPACA  = 1 << 30
)

// hostHWCap reports whether AT_HWCAP has bit; true where the auxiliary vector cannot be read.
func hostHWCap(bit uint64) bool {
	aux, err := os.ReadFile("/proc/self/auxv")
	if err != nil {
		return true
	}
	for i := 0; i+16 <= len(aux); i += 16 {
		if le.Uint64(aux[i:]) == atHWCap {
			return le.Uint64(aux[i+8:])&bit != 0
		}
	}
	return true
}

// mappedCacheFile is one cache file, mapped shared and writable, held open
// across the phases of prepareCache: the slide runs first (sequential, per
// file), then the parallel scan runs over all files' chunks, then the code
// patches (sequential, per file).
type mappedCacheFile struct {
	path string
	f    *os.File
	b    []byte
}

func (m *mappedCacheFile) close() {
	if m.b != nil {
		syscall.Munmap(m.b)
		m.b = nil
	}
	if m.f != nil {
		m.f.Close()
		m.f = nil
	}
}

func mapCacheFile(path string) (*mappedCacheFile, error) {
	f, err := os.OpenFile(path, os.O_RDWR, 0)
	if err != nil {
		return nil, err
	}
	info, err := f.Stat()
	if err != nil {
		f.Close()
		return nil, err
	}
	if info.Size() < 0x200 {
		f.Close()
		return nil, fmt.Errorf("%s: file too small (%d bytes), not a shared cache", filepath.Base(path), info.Size())
	}
	b, err := syscall.Mmap(int(f.Fd()), 0, int(info.Size()), syscall.PROT_READ|syscall.PROT_WRITE, syscall.MAP_SHARED)
	if err != nil {
		f.Close()
		return nil, err
	}
	// Validate the magic on open, like the loader does: a file that
	// is not a cache is skipped by the caller, not prepared.
	if !strings.HasPrefix(string(b[:7]), "dyld_v1") {
		syscall.Munmap(b)
		f.Close()
		return nil, errNotCache
	}
	return &mappedCacheFile{path: path, f: f, b: b}, nil
}

// prepareCache prepares the cache files in dir in place and deletes what the device has no
// use for (the symbols, the atlas). Three phases, in the same order per file
// as before (slide, then scan, then code patches):
//
//   - Phase 1, sequential: map each file and apply slide info v5.
//   - Phase 2, the one worker pool: the scan (tpidrro + ISA rewrite) over
//     every executable mapping, in 64 MiB chunks (runScanJobs).
//   - Phase 3, sequential: the code patches, then unmap.
//
// The scan used to run single-thread, one file per worker; now the pool runs chunks of mappings instead, which keeps all
// `workers` busy even on the one big file (the subcaches are small and
// uneven). The first error is returned after every file has been visited,
// as before; progress counts files, as before.
func prepareCache(dir string, o Options, opts isaRewriteOptions, progress func(done, total int)) error {
	selectCodePatches(dir)
	all, err := filepath.Glob(filepath.Join(dir, "dyld_shared_cache_arm64e*"))
	if err != nil {
		return err
	}
	sort.Strings(all)
	var files []string
	for _, p := range all {
		switch filepath.Ext(p) {
		case ".atlas", ".symbols", ".map":
			if err := os.Remove(p); err != nil {
				return err
			}
		default:
			files = append(files, p)
		}
	}
	var failure error
	// The target's measured RCpc (isaRewriteOptions.hostLRCPC, from p0probe
	// on the POCO F3) overrides the host's auto-detected Options.Ldar: the
	// phone's kernel (4.19) does not report HWCAP_LRCPC, so auto-detection
	// would rewrite LDAPR to LDAR even though the Kryo 585 runs LDAPR
	// natively. Without this, rewriteCode would undo the LDAPR-kept
	// optimization in every instruction section.
	codeOpts := o
	if opts.hostLRCPC {
		codeOpts.Ldar = false
	}
	// A marker from an earlier prepare must not survive this one: only a
	// prepare that runs to its end may claim the cache is this fwprep's.
	os.Remove(filepath.Join(dir, cacheFormatMarkerName))
	done := 0
	report := func() {
		done++
		if progress != nil {
			progress(done, len(files))
		}
	}
	// Phase 1: slide, sequential. A file that is not a cache file or whose
	// slide fails is counted as done here and skipped from the scan.
	var open []*mappedCacheFile
	for _, p := range files {
		mf, err := mapCacheFile(p)
		if err != nil {
			if errors.Is(err, errNotCache) {
				report()
				continue
			}
			if failure == nil {
				failure = fmt.Errorf("%s: %w", filepath.Base(p), err)
			}
			report()
			continue
		}
		slideFailed := false
		slide, err := slideMappings(mf.b)
		if err != nil {
			if failure == nil {
				failure = fmt.Errorf("%s: %w", filepath.Base(p), err)
			}
			slideFailed = true
		} else {
			for _, m := range slide {
				if m.sfsize == 0 {
					continue
				}
				if _, err := applySlideV5(mf.b, m); err != nil {
					if failure == nil {
						failure = fmt.Errorf("%s: %w", filepath.Base(p), err)
					}
					slideFailed = true
					break
				}
			}
		}
		// The upstream section rewrite (rewriteCode), once per mapping:
		// running it per chunk would redo the section walk per chunk.
		// It runs before the parallel scan, as in the old single-thread
		// scan: rewriteCode's outputs match none of
		// rewriteISA's patterns, so the order is irrelevant to the
		// bytes, but the section pass must see the slid file.
		if mappings, err := plainMappings(mf.b); err != nil {
			if failure == nil {
				failure = fmt.Errorf("%s: %w", filepath.Base(p), err)
			}
			slideFailed = true
		} else {
			for _, m := range mappings {
				if m.initp&4 != 0 {
					rewriteCode(mf.b, m, codeOpts)
				}
			}
		}
		if slideFailed {
			mf.close()
			report()
			continue
		}
		open = append(open, mf)
	}
	// Phase 2: the scan, on the one pool. The instruction sections
	// (isaSections) of every executable mapping of every open file, in
	// 64 MiB chunks; each chunk writes only its own words, so the results
	// add up to the single-thread scan. The result slots are allocated up
	// front: taking &results[i] after an append would break if the append
	// reallocated the slice.
	var jobs []scanJob
	for _, mf := range open {
		mappings, err := plainMappings(mf.b)
		if err != nil {
			if failure == nil {
				failure = fmt.Errorf("%s: %w", filepath.Base(mf.path), err)
			}
			continue
		}
		for _, m := range mappings {
			if m.initp&4 == 0 { // not VM_PROT_EXECUTE
				continue
			}
			for _, s := range isaSections(mf.b, m) {
				for _, c := range scanChunks(s[0], s[1], scanChunkSize) {
					jobs = append(jobs, scanJob{b: mf.b, m: m, start: c[0], end: c[1], opts: opts})
				}
			}
		}
	}
	results := make([]scanResult, len(jobs))
	for i := range jobs {
		jobs[i].res = &results[i]
	}
	runScanJobs(jobs)
	// Phase 3: code patches, sequential, then unmap.
	applied := map[uint64]bool{}
	wholeCache := false
	for _, mf := range open {
		if filepath.Base(mf.path) == "dyld_shared_cache_arm64e" {
			wholeCache = true
		}
		if got, err := applyCodePatches(mf.b); err != nil && failure == nil {
			failure = fmt.Errorf("%s: %w", filepath.Base(mf.path), err)
		} else {
			for _, addr := range got {
				applied[addr] = true
			}
		}
		mf.close()
		report()
	}
	if failure == nil && len(open) > 0 {
		if err := checkPatchesApplied(applied, wholeCache); err != nil {
			failure = err
		}
	}
	if failure != nil {
		return failure
	}
	if len(open) == 0 {
		if len(files) > 0 {
			// Files were there but none opened as a cache (every one failed
			// to map as one): claiming success would leave the boot on an
			// unprepared cache while the recache prints done.
			return fmt.Errorf("no valid shared cache in %s", dir)
		}
		// No cache file in the dir: nothing to mark (and nothing to claim).
		return nil
	}
	if err := saveReplaced(dir); err != nil {
		return err
	}
	// The cache is fully prepared by this fwprep: mark it, with the options
	// that prepared it (codeOpts: Ldar already overridden by hostLRCPC).
	// A cache without the marker, or with an older version, is one an older
	// fwprep made, and the app prepares it again (recache).
	return writeCacheFormatMarker(dir,
		fmt.Sprintf("lrcpc=%t ldar=%t nopauth=%t", opts.hostLRCPC, codeOpts.Ldar, codeOpts.NoPauth))
}

// mapFile gives fn the file, mapped shared and writable: what fn changes is the file's.
// A file too small to hold the 0x200-byte header is an error, not a
// silent skip: a truncated cache must fail loudly.
func mapFile(path string, fn func(b []byte) error) error {
	f, err := os.OpenFile(path, os.O_RDWR, 0)
	if err != nil {
		return err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil {
		return err
	}
	if info.Size() < 0x200 {
		return fmt.Errorf("%s: file too small (%d bytes), not a shared cache", filepath.Base(path), info.Size())
	}
	b, err := syscall.Mmap(int(f.Fd()), 0, int(info.Size()), syscall.PROT_READ|syscall.PROT_WRITE, syscall.MAP_SHARED)
	if err != nil {
		return err
	}
	defer syscall.Munmap(b)
	return fn(b)
}

// patchCache makes the code patches alone, in a prepared cache: for a patch added since.
// It also applies the ISA rewrite (fjcvtzs stubs and the like), which a patch may rely
// on, and marks the cache afterwards: with the patch in, the bytes are this fwprep's.
func patchCache(dir string, opts isaRewriteOptions) error {
	selectCodePatches(dir)
	all, err := filepath.Glob(filepath.Join(dir, "dyld_shared_cache_arm64e*"))
	if err != nil {
		return err
	}
	patched := 0
	seen := 0
	applied := map[uint64]bool{}
	for _, p := range all {
		if !cacheFileName.MatchString(filepath.Base(p)) {
			continue
		}
		seen++
		if err := mapFile(p, func(b []byte) error {
			if !strings.HasPrefix(string(b[:7]), "dyld_v1") {
				return nil
			}
			patched++
			if _, err := rewriteISA(b, opts); err != nil {
				return err
			}
			got, err := applyCodePatches(b)
			for _, addr := range got {
				applied[addr] = true
			}
			return err
		}); err != nil {
			return fmt.Errorf("%s: %w", filepath.Base(p), err)
		}
	}
	if patched == 0 {
		if seen > 0 {
			// Cache-named files were there but none was a valid cache:
			// claiming success would mark an unpatched cache as this
			// fwprep's.
			return fmt.Errorf("no valid shared cache in %s", dir)
		}
		return nil // no cache file in the dir: nothing to mark
	}
	// (V15) every patch must have landed somewhere in a whole cache, as
	// in prepareCache above: a patch whose address moved out of the
	// cache is an error, not a silent skip. A single subcache on its
	// own legitimately holds no QuartzCore, so there it is only a
	// warning (see checkPatchesApplied).
	wholeCache := false
	for _, p := range all {
		if filepath.Base(p) == "dyld_shared_cache_arm64e" {
			wholeCache = true
			break
		}
	}
	if err := checkPatchesApplied(applied, wholeCache); err != nil {
		return err
	}
	if err := saveReplaced(dir); err != nil {
		return err
	}
	return writeCacheFormatMarker(dir, fmt.Sprintf("patch-only lrcpc=%t", opts.hostLRCPC))

	return saveReplaced(dir)
}

// A watch's root prepared by an older fwprep gets the code patches added since, before a
// boot (`fwprep job`): the cache's files are patched in place, as `cache -patch-only` does,
// once for each version of the list (a patch already made is left). The Data volume is not
// touched. The phone's roots are left as they are: their list has no patch that a root made
// by an older fwprep lacks and needs.
const watchCachePatchVersion = "1\n" // 1: the empty face gallery

func refreshWatchCachePatches(root string) error {
	if !isWatch(root) {
		return nil
	}
	dir := filepath.Join(root, "System/Library/Caches/com.apple.dyld")
	if _, err := os.Stat(filepath.Join(dir, "dyld_shared_cache_arm64e")); err != nil {
		return nil // no cache yet: an install prepares it with this list
	}
	stamp := filepath.Join(root, "System/Library/Caches/idroid/cache-patches.version")
	if b, err := os.ReadFile(stamp); err == nil && string(b) == watchCachePatchVersion {
		return nil
	}
	// The watch is locked off (Device.current is always PHONE), so this path never
	// runs on the phone; it only has to compile. Zero options: the ISA rewrite
	// inside patchCache then uses its defaults.
	if err := patchCache(dir, isaRewriteOptions{}); err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Dir(stamp), 0o755); err != nil {
		return err
	}
	return writeFileAtomic(stamp, []byte(watchCachePatchVersion))
}

// cloneCache puts the firmware's cache files from src into dir, as clones where the file
// system has them (APFS: only the blocks the preparation changes take space), for
// prepareCache to prepare: the main file and its subcaches, not the symbols, the atlas or
// what other tools leave beside them (ipsw's .a2s).
var cacheFileName = regexp.MustCompile(`^dyld_shared_cache_arm64e(\.[0-9]+(\.dyld[a-z]+)?)?$`)

func cloneCache(src, dir string) error {
	all, err := filepath.Glob(filepath.Join(src, "dyld_shared_cache_arm64e*"))
	if err != nil {
		return err
	}
	if len(all) == 0 {
		return fmt.Errorf("no dyld_shared_cache_arm64e* in %s", src)
	}
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	for _, p := range all {
		if !cacheFileName.MatchString(filepath.Base(p)) {
			continue
		}
		to := filepath.Join(dir, filepath.Base(p))
		os.Remove(to)
		if runtime.GOOS == "darwin" && exec.Command("cp", "-c", p, to).Run() == nil {
			continue
		}
		if err := copyFile(p, to); err != nil {
			return err
		}
	}
	return nil
}

func cacheCmd(args []string) error {
	fl := flag.NewFlagSet("cache", flag.ExitOnError)
	from := fl.String("from", "", "the firmware's cache directory, copied into DIR first (DIR is otherwise prepared in place)")
	patchOnly := fl.Bool("patch-only", false, "only the code patches, in a prepared DIR")
	o := HostOptions()
	fl.BoolVar(&o.Ldar, "ldar", o.Ldar, "rewrite LDAPR to LDAR, for a device without RCpc (the default on such a device)")
	fl.BoolVar(&o.NoPauth, "nopauth", o.NoPauth, "rewrite XPACI and the stubs' BRAA, for a device without PAuth (the default on such a device)")
	// -target-lrcpc: the target host implements FEAT_LRCPC (the Kryo 585
	// does — p0probe measures `ldapr` passing on the POCO F3), so LDAPR is
	// left native instead of rewritten to the stronger LDAR. Default off:
	// without the flag the rewrite is kept, which is always safe.
	targetLRCPC := fl.Bool("target-lrcpc", false, "target host has RCpc: leave LDAPR native")
	fl.Parse(args)
	if fl.NArg() != 1 || (*from != "" && *patchOnly) {
		usage()
	}
	dir := fl.Arg(0)
	opts := isaRewriteOptions{hostLRCPC: *targetLRCPC}
	if *patchOnly {
		return patchCache(dir, opts)
	}
	if *from != "" {
		if err := cloneCache(*from, dir); err != nil {
			return err
		}
	}
	return prepareCache(dir, o, opts, func(done, total int) { fmt.Printf("progress %d %d\n", done, total) })
}
