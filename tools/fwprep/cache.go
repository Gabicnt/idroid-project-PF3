// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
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
//   - and makes the code patches below.
//
// The rebases are not idempotent: a file is prepared once, from the firmware's own.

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
// boundary falls on a word boundary relative to the mapping start and no
// 4-byte word is split across chunks — the parallel scan reads exactly the
// same words as the single-thread scan.
const scanChunkSize = 64 << 20

// scanChunks splits a mapping's file range into chunks of at most
// chunkSize bytes. chunkSize is rounded down to a multiple of 4 (at least
// 4), so every chunk starts on a word boundary relative to the mapping
// start; the chunks tile the mapping exactly once, with no gaps and no
// overlap, and the last chunk is clamped to the end of the mapping (a
// trailing partial word, if the size is not a multiple of 4, is skipped
// by the scan loop exactly as in the single-thread scan).
func scanChunks(m mapping, chunkSize uint64) [][2]uint64 {
	chunkSize &^= 3
	if chunkSize == 0 {
		chunkSize = 4
	}
	var out [][2]uint64
	for start := m.foff; start < m.foff+m.size; {
		end := start + chunkSize
		if end > m.foff+m.size {
			end = m.foff + m.size
		}
		out = append(out, [2]uint64{start, end})
		start = end
	}
	return out
}

// scanJob is one chunk of one executable mapping of one mapped cache file:
// the unit the scan pool runs. res is the job's own result slot (one slot
// per job, written only by the worker that runs it), so no lock is needed
// to collect the results.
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

func applyCodePatches(b []byte) (int, error) {
	done := 0
	mappings, err := plainMappings(b)
	if err != nil {
		return done, err
	}
	for _, p := range codePatches {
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
				return done, fmt.Errorf("patch at %#x: %w", p.addr, err)
			}
			if err := f.need(off, 4*uint64(len(p.expect))); err != nil {
				return done, fmt.Errorf("patch at %#x: %w", p.addr, err)
			}
			same := true
			for i, w := range p.words {
				same = same && le.Uint32(b[off+uint64(i)*4:]) == w
			}
			if !same {
				for i, w := range p.expect {
					if have := le.Uint32(b[off+uint64(i)*4:]); have != w {
						return done, fmt.Errorf("patch at %#x: found %#x, not %#x", p.addr, have, w)
					}
				}
				for i, w := range p.words {
					le.PutUint32(b[off+uint64(i)*4:], w)
				}
			}
			done++
			break
		}
	}
	return done, nil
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
// The scan used to run single-thread inside prepareCacheFile, one file per
// worker; now the pool runs chunks of mappings instead, which keeps all
// `workers` busy even on the one big file (the subcaches are small and
// uneven). The first error is returned after every file has been visited,
// as before; progress counts files, as before.
func prepareCache(dir string, opts isaRewriteOptions, progress func(done, total int)) error {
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
		if slideFailed {
			mf.close()
			report()
			continue
		}
		open = append(open, mf)
	}
	// Phase 2: the scan, on the one pool. Every executable mapping of
	// every open file, in 64 MiB chunks; each chunk writes only its own
	// words, so the results add up to the single-thread scan. The result
	// slots are allocated up front: taking &results[i] after an append
	// would break if the append reallocated the slice.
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
			for _, c := range scanChunks(m, scanChunkSize) {
				jobs = append(jobs, scanJob{b: mf.b, m: m, start: c[0], end: c[1], opts: opts})
			}
		}
	}
	results := make([]scanResult, len(jobs))
	for i := range jobs {
		jobs[i].res = &results[i]
	}
	runScanJobs(jobs)
	// Phase 3: code patches, sequential, then unmap.
	for _, mf := range open {
		if _, err := applyCodePatches(mf.b); err != nil && failure == nil {
			failure = fmt.Errorf("%s: %w", filepath.Base(mf.path), err)
		}
		mf.close()
		report()
	}
	return failure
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
func patchCache(dir string, opts isaRewriteOptions) error {
	all, err := filepath.Glob(filepath.Join(dir, "dyld_shared_cache_arm64e*"))
	if err != nil {
		return err
	}
	for _, p := range all {
		if !cacheFileName.MatchString(filepath.Base(p)) {
			continue
		}
		if err := mapFile(p, func(b []byte) error {
			if !strings.HasPrefix(string(b[:7]), "dyld_v1") {
				return nil
			}
			if _, err := rewriteISA(b, opts); err != nil {
				return err
			}
			_, err := applyCodePatches(b)
			return err
		}); err != nil {
			return fmt.Errorf("%s: %w", filepath.Base(p), err)
		}
	}
	return nil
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
	return prepareCache(dir, opts, func(done, total int) { fmt.Printf("progress %d %d\n", done, total) })
}
