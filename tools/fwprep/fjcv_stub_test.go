// SPDX-License-Identifier: GPL-3.0-or-later

package main

import "testing"

// Golden stub: `fjcvtzs w18, d19`, site 0x1000, stub at 0x2000, return 0x1004.
// Words from the cross-assembler (aarch64-linux-gnu-as) on the same sequence
// (spikes/fjcv/fjcv_stub_golden.S); the sequence itself was validated by
// execution against a JS-ToInt32 reference and hardware fjcvtzs, 7244/7244.
var fjcvStubGolden = []uint32{
	0xA9BF47F0, 0xF81F0FEF, 0xD53B4210, 0xF81F0FF0, 0x9E660270, 0xD374FA11,
	0xF11FFE3F, 0x540003A0, 0xB4000391, 0xD10FFE31, 0xF100023F, 0x5400032B,
	0xF101523F, 0x540002EA, 0xD340CE0F, 0xEA10021F, 0x9A9F57F0, 0xB24C01EF,
	0xF100D23F, 0x540000AC, 0xCB1103F1, 0x9100D231, 0x9AD125EF, 0x14000003,
	0xD100D231, 0x9AD121EF, 0xB4000090, 0x2A0F03F2, 0x4B1203F2, 0x14000002,
	0x2A0F03F2, 0xF84107F0, 0xD51B4210, 0xF84107EF, 0xA8C147F0, 0x17FFFBDE,
	0x52800012, 0x17FFFFFA,
}

func TestFJCVStubGolden(t *testing.T) {
	got, err := fjcvStub(18, 19, 0x1004, 0x2000)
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

func TestFJCVStubScratches(t *testing.T) {
	// No scratch may alias Rd: a restore would overwrite the result.
	// Also the fmov must read the right Dn and the mov/neg the right Wd.
	for rd := 0; rd < 32; rd++ {
		a, b, c := fjcvScratches(rd)
		for _, s := range []int{a, b, c} {
			if s == rd {
				t.Errorf("rd %d: scratch %d aliases Rd", rd, s)
			}
		}
		if a == b || b == c || a == c {
			t.Errorf("rd %d: scratches not distinct: %d %d %d", rd, a, b, c)
		}
		for _, s := range []int{a, b, c} {
			if s == 18 {
				t.Errorf("rd %d: scratch is x18 (guest thread pointer)", rd)
			}
		}
		stub, err := fjcvStub(rd, 7, 0x1004, 0x2000)
		if err != nil {
			t.Fatalf("rd %d: fjcvStub: %v", rd, err)
		}
		if len(stub) != fjcvStubLen {
			t.Fatalf("rd %d: length %d; want %d", rd, len(stub), fjcvStubLen)
		}
		// fmov word 4 reads d7 into scratch a; mov words 27/30 write Wd from Wc.
		if got := stub[4]; got != 0x9E660000|7<<5|uint32(a) {
			t.Errorf("rd %d: fmov word = %#08x; want %#08x", rd, got, 0x9E660000|7<<5|uint32(a))
		}
		if got := stub[27]; got != 0x2A0003E0|uint32(c)<<16|uint32(rd) {
			t.Errorf("rd %d: mov word = %#08x; want %#08x", rd, got, 0x2A0003E0|uint32(c)<<16|uint32(rd))
		}
	}
}

func TestFJCVStubRange(t *testing.T) {
	if _, err := fjcvStub(0, 0, 0x1004, 0x2000); err != nil {
		t.Errorf("in-range stub rejected: %v", err)
	}
	if _, err := fjcvStub(0, 0, 0x1004, 0x1004+256<<20); err == nil {
		t.Errorf("out-of-range return accepted (256 MiB away)")
	}
}
