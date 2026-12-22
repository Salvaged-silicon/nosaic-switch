package scd

import (
	"fmt"
	"os"
	"sync"
	"syscall"

	"github.com/salvaged-silicon/nosaic-switch/internal/platformhal"
)

// Fans on the AMD SB800 southbridge (fan controller part "sb800").
//
// On the 7150S-52 the four fan trays are not behind an SMBus CPLD, as on the
// 7050 family, but on the southbridge's own fan controller -- which is why an
// SMBus scan for one found nothing. Both blocks sit in the SB800's ACPI MMIO
// page at 0xfed80000, every register one byte:
//
//	GPIO 0x100 + pin   tray presence, bit 7, low when a tray is fitted:
//	                   pins 206, 212, 220, 224 for trays 1-4
//	PM2  0x400 + ...   per tray i, at 0x10*i:
//	                     +0 input control  +1 control  +2 frequency  +3 duty
//	                   tach detect enable at 0x66 + 5i; the tachometer at
//	                   0x69 + 5i (low byte) and 0x6a + 5i (high)
//
// The duty register is the PWM, 0-255. RPM = 22700 * 60 / (2 * tach).
//
// These are hardware facts, read out of Arista's GPL raven-fan-driver for the
// facts alone and confirmed on the switch (2026-12-01): four trays present,
// 10,800-11,500 rpm at duty 0x60. Nothing of that driver's code is here.
//
// # Taking over from the firmware
//
// At power-on the trays are in the state the BIOS leaves them: input control
// 0x03, duty 0x60 (38 %), tach detection off. Before the first duty is
// commanded each tray is set the way that driver configures it for host
// control -- input control 0x06, control 0x04, frequency 0x01 -- and tach
// detection is turned on. Reading fans enables only tach detection, so `show
// fans` alone never takes a tray out of the firmware's hands.
//
// ⚠ ONLY THESE REGISTERS ARE EVER WRITTEN. The same GPIO block holds the line
// that enables the board's reference-clock oscillator (GPIO 191, fm6000 notes);
// a write there cuts the switch chip's clock. Nothing here sweeps, and every
// offset written is named above.
const (
	sb800Phys    = 0xfed80000
	sb800MapLen  = 0x1000
	sb800GPIO    = 0x100
	sb800PM2     = 0x400
	sb800InCtl   = 0x00
	sb800Ctl     = 0x01
	sb800Freq    = 0x02
	sb800Duty    = 0x03
	sb800Stride  = 0x10
	sb800Detect  = 0x66
	sb800Tach    = 0x69
	sb800TachGap = 5
	sb800MaxPWM  = 255
)

var sb800PresentPin = [...]int{206, 212, 220, 224}

// sb800 is the mapped page. regs is a byte slice so tests can stand in for it.
type sb800 struct {
	mu   sync.Mutex
	regs []byte
}

// rd and wr are the only accesses to the page, one byte each, and they are
// kept out of line so the compiler cannot merge two of them: Go combines
// adjacent byte loads into one wider load, which ordinary memory does not
// mind and this device does -- a 16-bit read of a tachometer's low and high
// bytes, at an odd address, read fans 1 and 2 as 0 rpm and fan 4 as 44
// (install426/427) while byte reads gave all four a steady 11,000.
//
//go:noinline
func (b *sb800) rd(off int) byte { return b.regs[off] }

//go:noinline
func (b *sb800) wr(off int, v byte) { b.regs[off] = v }
func pm2(i, reg int) int            { return sb800PM2 + sb800Stride*i + reg }
func tachLo(i int) int              { return sb800PM2 + sb800Tach + sb800TachGap*i }
func detect(i int) int              { return sb800PM2 + sb800Detect + sb800TachGap*i }
func presentPin(i int) int          { return sb800GPIO + sb800PresentPin[i] }
func (b *sb800) present(i int) bool { return b.rd(presentPin(i))&0x80 == 0 }
func (b *sb800) dutyOf(i int) int   { return int(b.rd(pm2(i, sb800Duty))) }

// enableTach turns on tach detection for any tray where it is off -- and
// writes nothing where it is on. Rewriting it restarts the count: on the
// switch (install426) a second process doing so made the thermal loop read
// fans 1 and 2 as stopped and fan 4 at 44 rpm, while reading alone gave all
// four a steady 11,000 rpm. Several processes read these fans (the thermal
// loop, `platform status`), so it is checked every time, not remembered.
func (b *sb800) enableTach() {
	for i := range sb800PresentPin {
		if b.rd(detect(i)) != 0x01 {
			b.wr(detect(i), 0x01)
		}
	}
}

// tach reads the 16-bit count, twice, and takes the second pair if the low
// byte moved between reading it and its high byte.
func (b *sb800) tach(i int) int {
	lo, hi := b.rd(tachLo(i)), b.rd(tachLo(i)+1)
	lo2, hi2 := b.rd(tachLo(i)), b.rd(tachLo(i)+1)
	if lo2 != lo {
		lo, hi = lo2, hi2
	}
	return int(lo) | int(hi)<<8
}

func sb800RPM(tach int) int {
	if tach <= 0 || tach == 0xffff {
		return 0
	}
	return 22700 * 60 / (2 * tach)
}

func (b *sb800) fans(count int) []platformhal.Fan {
	b.mu.Lock()
	defer b.mu.Unlock()
	b.enableTach()
	fans := make([]platformhal.Fan, 0, count)
	for i := 0; i < count && i < len(sb800PresentPin); i++ {
		t := b.tach(i)
		f := platformhal.Fan{
			Index:   i + 1,
			Present: b.present(i),
			RPM:     sb800RPM(t),
			Percent: b.dutyOf(i) * 100 / sb800MaxPWM,
			Raw: fmt.Sprintf("gpio%d %#02x, duty %#02x, tach %d",
				sb800PresentPin[i], b.rd(presentPin(i)), b.dutyOf(i), t),
		}
		fans = append(fans, f)
	}
	return fans
}

// setDuty puts tray i under host control (once) and commands a duty.
func (b *sb800) setDuty(i int, duty byte) {
	b.mu.Lock()
	defer b.mu.Unlock()
	b.enableTach()
	// host control, set only where it is not already -- another process
	// (the thermal loop) may hold the tray, and rewriting a live register
	// for nothing is the kind of write that disturbed the tachometers
	for _, r := range []struct {
		reg int
		v   byte
	}{{sb800InCtl, 0x06}, {sb800Ctl, 0x04}, {sb800Freq, 0x01}} {
		if b.rd(pm2(i, r.reg)) != r.v {
			b.wr(pm2(i, r.reg), r.v)
		}
	}
	if b.rd(pm2(i, sb800Duty)) != duty {
		b.wr(pm2(i, sb800Duty), duty)
	}
}

func (s *SCD) southbridge() (*sb800, error) {
	if s.sb != nil {
		return s.sb, nil
	}
	f, err := os.OpenFile("/dev/mem", os.O_RDWR|os.O_SYNC, 0)
	if err != nil {
		return nil, fmt.Errorf("fan controller (sb800): %w", err)
	}
	defer f.Close()
	m, err := syscall.Mmap(int(f.Fd()), sb800Phys, sb800MapLen,
		syscall.PROT_READ|syscall.PROT_WRITE, syscall.MAP_SHARED)
	if err != nil {
		// uint64, because an untyped constant handed to fmt is an int, and
		// 0xfed80000 overflows int on a 32-bit target: this line alone kept
		// the whole CLI from compiling for armhf and armel.
		return nil, fmt.Errorf("fan controller (sb800 at %#x): %w", uint64(sb800Phys), err)
	}
	s.sb = &sb800{regs: m}
	return s.sb, nil
}
