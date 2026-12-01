package scd

import "testing"

// A fake SB800 page in the state the switch was found in (2026-12-01): all
// four trays fitted, the firmware's duty 0x60, a tach count of 0x3d.
func fakeSB800() *sb800 {
	regs := make([]byte, sb800MapLen)
	for i := range regs {
		regs[i] = 0xa5 // anything not written below must stay exactly this
	}
	for i, pin := range sb800PresentPin {
		regs[sb800GPIO+pin] = 0x20 // bit 7 low: fitted
		regs[pm2(i, sb800InCtl)] = 0x03
		regs[pm2(i, sb800Ctl)] = 0x04
		regs[pm2(i, sb800Freq)] = 0x01
		regs[pm2(i, sb800Duty)] = 0x60
		regs[detect(i)] = 0x00
		regs[tachLo(i)] = 0x3d
		regs[tachLo(i)+1] = 0x00
	}
	return &sb800{regs: regs}
}

func TestSB800Reads(t *testing.T) {
	b := fakeSB800()
	b.regs[sb800GPIO+sb800PresentPin[2]] = 0xa0 // tray 3 pulled: bit 7 high
	fans := b.fans(4)
	if len(fans) != 4 {
		t.Fatalf("%d fans", len(fans))
	}
	for i, f := range fans {
		if f.Index != i+1 {
			t.Errorf("fan %d has index %d", i, f.Index)
		}
		if f.Present != (i != 2) {
			t.Errorf("fan %d present=%v", i+1, f.Present)
		}
		if f.RPM != 11163 { // 22700*60 / (2*0x3d), what the switch showed
			t.Errorf("fan %d rpm %d, want 11163", i+1, f.RPM)
		}
		if f.Percent != 0x60*100/255 {
			t.Errorf("fan %d percent %d", i+1, f.Percent)
		}
	}
	if b.regs[detect(0)] != 0x01 {
		t.Errorf("reading fans did not enable tach detection")
	}
	if b.regs[pm2(0, sb800InCtl)] != 0x03 {
		t.Errorf("reading fans took a tray from the firmware (input control %#02x)",
			b.regs[pm2(0, sb800InCtl)])
	}
}

// With tach detection already on -- another process enabled it -- reading the
// fans writes nothing at all: a rewrite restarts the count and reads as a
// stopped fan.
func TestSB800ReadingWritesNothingOnceDetectionIsOn(t *testing.T) {
	b := fakeSB800()
	for i := range sb800PresentPin {
		b.regs[detect(i)] = 0x01
	}
	before := append([]byte(nil), b.regs...)
	b.fans(4)
	b.fans(4)
	for off := range b.regs {
		if b.regs[off] != before[off] {
			t.Errorf("reading fans wrote %#x (%#02x -> %#02x)", off, before[off], b.regs[off])
		}
	}
}

func TestSB800RPMOfNothing(t *testing.T) {
	for _, tach := range []int{0, 0xffff} {
		if r := sb800RPM(tach); r != 0 {
			t.Errorf("tach %#x gave %d rpm", tach, r)
		}
	}
}

// Commanding a duty writes only the tray's own named registers. The page also
// holds the GPIO that enables the board's reference clock; a stray write here
// stops the switch chip.
func TestSB800WritesOnlyItsOwnRegisters(t *testing.T) {
	b := fakeSB800()
	before := append([]byte(nil), b.regs...)
	b.setDuty(1, 0x80)
	b.setDuty(1, 0x90)

	allowed := map[int]bool{
		pm2(1, sb800InCtl): true, pm2(1, sb800Ctl): true, pm2(1, sb800Freq): true,
		pm2(1, sb800Duty): true,
	}
	for i := range sb800PresentPin {
		allowed[detect(i)] = true // tach detection, every tray
	}
	for off := range b.regs {
		if b.regs[off] != before[off] && !allowed[off] {
			t.Errorf("wrote %#x (%#02x -> %#02x), which is not tray 2's",
				off, before[off], b.regs[off])
		}
	}
	if got := b.regs[pm2(1, sb800Duty)]; got != 0x90 {
		t.Errorf("duty %#02x, want 0x90", got)
	}
	if b.regs[pm2(1, sb800InCtl)] != 0x06 || b.regs[pm2(0, sb800InCtl)] != 0x03 {
		t.Errorf("host control: tray 2 %#02x (want 0x06), tray 1 %#02x (want untouched 0x03)",
			b.regs[pm2(1, sb800InCtl)], b.regs[pm2(0, sb800InCtl)])
	}
	if b.regs[sb800GPIO+191] != before[sb800GPIO+191] {
		t.Errorf("the clock-enable GPIO was written")
	}
}
