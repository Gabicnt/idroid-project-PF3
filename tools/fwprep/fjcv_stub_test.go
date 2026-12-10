// SPDX-License-Identifier: GPL-3.0-or-later

package main

import "testing"

// Golden stub: `fjcvtzs w18, d19`, site 0x1000, stub at 0x2000, return 0x1004.
// Words from the cross-assembler (aarch64-linux-gnu-as) on the same sequence
// (spikes/fjcv_stub_golden.S); the sequence itself was validated by
// execution against a JS-ToInt32 reference and hardware fjcvtzs, 7244/7244.
var fjcvStubGolden = []uint32{
	0xA9BF47F0, 0xA9BF3BEF, 0x9E660270, 0xD374FA11, 0xF11FFE3F, 0x54000800,
	0xB4000831, 0xD10FFE31, 0xF100023F, 0x540008EB, 0xF101523F, 0x5400074A,
	0xD340CE0F, 0xEA10021F, 0x9A9F57F0, 0xB24C01EF, 0xF100D23F, 0x540002EC,
	0xF100823F, 0x5400056A, 0xCB1103F1, 0x9100D231, 0xD280002E, 0x9AD121CE,
	0xD10005CE, 0xEA0E01FF, 0x9A9F17EE, 0x9AD125EF, 0xF100563F, 0x540006A1,
	0xF24079FF, 0x9A9F01CE, 0x8A1001CE, 0xD2800031, 0x54000161, 0xB4000150,
	0xD2800211, 0xB400010E, 0xD2800011, 0x14000006, 0xD280000E, 0xD100D231,
	0x9AD121EF, 0xD2800031, 0x14000001, 0xB4000090, 0x2A0F03F2, 0x4B1203F2,
	0x14000002, 0x2A0F03F2, 0xD36285CE, 0xD51B420E, 0xD53B442E, 0xAA1101CE,
	0xD51B442E, 0xA8C13BEF, 0xA8C147F0, 0x17FFFBC8, 0xF100021F, 0x9A9F17EE,
	0x52800012, 0x17FFFFF5, 0xD280000E, 0xCB1103F1, 0x9100D231, 0x14000001,
	0x9AD125EF, 0xD2800031, 0x17FFFFE9, 0xD2800031, 0x17FFFFF4, 0xD340CE0F,
	0xB4FFFE4F, 0xD53B440F, 0xD35861EF, 0xEA0F01FF, 0xD2801011, 0xD280020F,
	0x9A8F1231, 0x17FFFFEB, 0xD2800211, 0x17FFFFE9, 0xD2800211, 0xCB0E1231,
	0x17FFFFD9,
}

func TestFJCVStubGolden(t *testing.T) {
	got, err := fjcvStub(18, 19, 0x1004, 0x2000, false)
	if err != nil {
		t.Fatalf("fjcvStub: %v", err)
	}
	if len(got) != len(fjcvStubGolden) {
		t.Fatalf("fjcvStub length %d; want %d", len(got), len(fjcvStubGolden))
	}
	for i, w := range fjcvStubGolden {
		if got[i] != w {
			t.Errorf("word %d: got %#08x; want %#08x (golden, assembler)", i, got[i], w)
		}
	}
}

// Fast-entry golden: same (rd, rn, ret, stub) with the 4-word JSC fast
// entry prepended. The slow body is the plain golden shifted by 4 words;
// only the final branch differs (it sits 4 words later, so its offset to
// retAddr is 4 words shorter). The 4 entry words are assembler-verified:
// fcvtzs x18, d19 = 0x9E780272, cmp x18, w18, sxtw = 0xEB32C25F,
// b.ne LslowBody = 0x54000041 (offset +2), b retAddr = 0x17FFFBFE.
var fjcvStubFastGolden = []uint32{
	0x9E780272, 0xEB32C25F, 0x54000041, 0x17FFFBFE,
	0xA9BF47F0, 0xA9BF3BEF, 0x9E660270, 0xD374FA11, 0xF11FFE3F, 0x54000800,
	0xB4000831, 0xD10FFE31, 0xF100023F, 0x540008EB, 0xF101523F, 0x5400074A,
	0xD340CE0F, 0xEA10021F, 0x9A9F57F0, 0xB24C01EF, 0xF100D23F, 0x540002EC,
	0xF100823F, 0x5400056A, 0xCB1103F1, 0x9100D231, 0xD280002E, 0x9AD121CE,
	0xD10005CE, 0xEA0E01FF, 0x9A9F17EE, 0x9AD125EF, 0xF100563F, 0x540006A1,
	0xF24079FF, 0x9A9F01CE, 0x8A1001CE, 0xD2800031, 0x54000161, 0xB4000150,
	0xD2800211, 0xB400010E, 0xD2800011, 0x14000006, 0xD280000E, 0xD100D231,
	0x9AD121EF, 0xD2800031, 0x14000001, 0xB4000090, 0x2A0F03F2, 0x4B1203F2,
	0x14000002, 0x2A0F03F2, 0xD36285CE, 0xD51B420E, 0xD53B442E, 0xAA1101CE,
	0xD51B442E, 0xA8C13BEF, 0xA8C147F0, 0x17FFFBC4, 0xF100021F, 0x9A9F17EE,
	0x52800012, 0x17FFFFF5, 0xD280000E, 0xCB1103F1, 0x9100D231, 0x14000001,
	0x9AD125EF, 0xD2800031, 0x17FFFFE9, 0xD2800031, 0x17FFFFF4, 0xD340CE0F,
	0xB4FFFE4F, 0xD53B440F, 0xD35861EF, 0xEA0F01FF, 0xD2801011, 0xD280020F,
	0x9A8F1231, 0x17FFFFEB, 0xD2800211, 0x17FFFFE9, 0xD2800211, 0xCB0E1231,
	0x17FFFFD9,
}

func TestFJCVStubFastGolden(t *testing.T) {
	got, err := fjcvStub(18, 19, 0x1004, 0x2000, true)
	if err != nil {
		t.Fatalf("fjcvStub fast: %v", err)
	}
	if len(got) != len(fjcvStubFastGolden) {
		t.Fatalf("fjcvStub fast length %d; want %d", len(got), len(fjcvStubFastGolden))
	}
	for i, w := range fjcvStubFastGolden {
		if got[i] != w {
			t.Errorf("fast word %d: got %#08x; want %#08x", i, got[i], w)
		}
	}
}

func TestFJCVStubScratches(t *testing.T) {
	// No scratch may alias Rd: a restore would overwrite the result.
	// Also the fmov must read the right Dn and the mov/neg the right Wd.
	for rd := 0; rd < 32; rd++ {
		a, b, c, d := fjcvScratches(rd)
		for _, s := range []int{a, b, c, d} {
			if s == rd {
				t.Errorf("rd %d: scratch %d aliases Rd", rd, s)
			}
		}
		if a == b || a == c || a == d || b == c || b == d || c == d {
			t.Errorf("rd %d: scratches not distinct: %d %d %d %d", rd, a, b, c, d)
		}
		for _, s := range []int{a, b, c, d} {
			if s == 18 {
				t.Errorf("rd %d: scratch is x18 (guest thread pointer)", rd)
			}
		}
		stub, err := fjcvStub(rd, 7, 0x1004, 0x2000, false)
		if err != nil {
			t.Fatalf("rd %d: fjcvStub: %v", rd, err)
		}
		if len(stub) != fjcvStubLen {
			t.Fatalf("rd %d: length %d; want %d", rd, len(stub), fjcvStubLen)
		}
		// fmov word 2 reads d7 into scratch a; mov words 46/49 write Wd from Wc.
		if got := stub[2]; got != 0x9E660000|7<<5|uint32(a) {
			t.Errorf("rd %d: fmov word = %#08x; want %#08x", rd, got, 0x9E660000|7<<5|uint32(a))
		}
		if got := stub[46]; got != 0x2A0003E0|uint32(c)<<16|uint32(rd) {
			t.Errorf("rd %d: mov word = %#08x; want %#08x", rd, got, 0x2A0003E0|uint32(c)<<16|uint32(rd))
		}
		if got := stub[49]; got != 0x2A0003E0|uint32(c)<<16|uint32(rd) {
			t.Errorf("rd %d: mov word = %#08x; want %#08x", rd, got, 0x2A0003E0|uint32(c)<<16|uint32(rd))
		}
	}
}

func TestFJCVStubRange(t *testing.T) {
	if _, err := fjcvStub(0, 0, 0x1004, 0x2000, false); err != nil {
		t.Errorf("in-range stub rejected: %v", err)
	}
	if _, err := fjcvStub(0, 0, 0x1004, 0x1004+256<<20, false); err == nil {
		t.Errorf("out-of-range return accepted (256 MiB away)")
	}
	if _, err := fjcvStub(0, 0, 0x1004, 0x2000, true); err != nil {
		t.Errorf("in-range fast stub rejected: %v", err)
	}
}
