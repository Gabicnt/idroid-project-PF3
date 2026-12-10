// SPDX-License-Identifier: GPL-3.0-or-later

// Assembler source of the fjcvtzs stub golden in tools/fwprep/fjcv_stub_test.go
// (`fjcvtzs w18, d19`, site 0x1000, stub at 0x2000, return 0x1004).
// Scratches: a=x16, b=x17, c=x15, d=x14 (fjcvScratches(18)).
// Assemble and dump the 85 words with:
//   aarch64-linux-gnu-as spikes/fjcv_stub_golden.S -o /tmp/stub.o
//   aarch64-linux-gnu-objdump -d --start-address=0x2000 --stop-address=0x2154 /tmp/stub.o
// The return target Lret sits at 0x1004 so the final `b` encodes the real
// backward branch; the `nop` there is padding, not part of the stub.
// The stub sets NZCV to 0::z::00 like the hardware (Z iff the conversion is
// exact); see tools/fwprep/fjcv_stub.go for the exactness rule. It also
// accumulates the FPSR exception bits in scratch b (Invalid, Inexact,
// InputDenormal) and ORs them into FPSR at Ldone.

	.text
	.org 0x1004
Lret:
	nop
	.org 0x2000
	.globl _start
_start:
	stp x16, x17, [sp, #-16]!
	stp x15, x14, [sp, #-16]!
	fmov x16, d19
	ubfx x17, x16, #52, #11
	cmp x17, #0x7FF
	b.eq LzeroInv
	cbz x17, LzeroSub
	sub x17, x17, #1023
	cmp x17, #0
	b.lt LzeroInex
	cmp x17, #84
	b.ge LzeroInv
	ubfx x15, x16, #0, #52
	tst x16, x16
	cset x16, mi
	orr x15, x15, #0x10000000000000
	cmp x17, #52
	b.gt Lshl
	cmp x17, #32
	b.ge LbigE
Lshift:
	neg x17, x17
	add x17, x17, #52
	mov x14, #1
	lsl x14, x14, x17
	sub x14, x14, #1
	tst x15, x14
	cset x14, eq
LdoLsr:
	lsr x15, x15, x17
	cmp x17, #21
	b.ne LsetExc
	tst x15, #0x7fffffff
	csel x14, x14, xzr, eq
	and x14, x14, x16
	mov x17, #1
	b.ne Lsign
	cbz x16, Lsign
	mov x17, #0x10
	cbz x14, Lsign
	mov x17, #0
	b Lsign
Lshl:
	mov x14, #0
	sub x17, x17, #52
	lsl x15, x15, x17
	mov x17, #1
	b Lsign
Lsign:
	cbz x16, Lput
	mov w18, w15
	neg w18, w18
	b Ldone
Lput:
	mov w18, w15
Ldone:
	lsl x14, x14, #30
	msr nzcv, x14
	mrs x14, fpsr
	orr x14, x14, x17
	msr fpsr, x14
	ldp x15, x14, [sp], #16
	ldp x16, x17, [sp], #16
	b Lret
Lzero:
	cmp x16, #0
	cset x14, eq
	mov w18, #0
	b Ldone
LbigE:
	mov x14, #0
	neg x17, x17
	add x17, x17, #52
	b LbigLsr
LbigLsr:
	lsr x15, x15, x17
	mov x17, #1
	b Lsign
LzeroInv:
	mov x17, #1
	b Lzero
LzeroSub:
	ubfx x15, x16, #0, #52
	cbz x15, Lzero
	mrs x15, fpcr
	ubfx x15, x15, #24, #1
	tst x15, x15
	mov x17, #0x80
	mov x15, #0x10
	csel x17, x17, x15, ne
	b Lzero
LzeroInex:
	mov x17, #0x10
	b Lzero
LsetExc:
	mov x17, #0x10
	sub x17, x17, x14, lsl #4
	b Lsign
