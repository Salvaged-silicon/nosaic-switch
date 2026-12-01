package scd

import (
	"encoding/binary"
	"os"
	"path/filepath"
	"testing"

	"github.com/salvaged-silicon/nosaic-switch/internal/platformhal"
)

// The SCD palette as measured on the 7150S-52's panel (and the 7050TX-64's).
const scdLampConf = `driver     = scd
status     = 0x6050
fan        = 0x6060
psu1       = 0x6070
psu2       = 0x6080
beacon     = 0x6090
off_word   = 0x0006ff00
green_word = 0x1006ff00
red_word   = 0x0806ff00
`

func scdLampBoard(t *testing.T) *SCD {
	t.Helper()
	p := filepath.Join(t.TempDir(), "statusleds.conf")
	if err := os.WriteFile(p, []byte(scdLampConf), 0o644); err != nil {
		t.Fatal(err)
	}
	t.Setenv("NOSAIC_STATUSLEDS", p)
	return &SCD{bar: make([]byte, 0x10000)}
}

func word(s *SCD, off int) uint32 { return binary.LittleEndian.Uint32(s.bar[off:]) }

// The beacon is lit from reset on these boards, and blue wins over green on
// the status lamp: the first time the health lamps take the panel they clear
// it -- and only then, so one lit afterwards to find the box stays lit.
func TestSCDHealthLampsClearThePowerOnBeaconOnce(t *testing.T) {
	s := scdLampBoard(t)
	fans := []platformhal.Fan{{Index: 1, Present: true, RPM: 11000}}
	binary.LittleEndian.PutUint32(s.bar[0x6090:], 0xdeadbeef) // "lit"

	if err := s.HealthLamps(fans, 30, 70, nil); err != nil {
		t.Fatal(err)
	}
	if got := word(s, 0x6090); got != 0x0006ff00 {
		t.Fatalf("beacon %#x after the first pass, want off 0x0006ff00", got)
	}
	if got := word(s, 0x6050); got != 0x1006ff00 {
		t.Errorf("status %#x, want green", got)
	}

	binary.LittleEndian.PutUint32(s.bar[0x6090:], 0xdeadbeef) // an operator lit it
	if err := s.HealthLamps(fans, 30, 70, nil); err != nil {
		t.Fatal(err)
	}
	if got := word(s, 0x6090); got != 0xdeadbeef {
		t.Errorf("the second pass touched the beacon (%#x)", got)
	}
}

func TestSCDBeaconOnIsStillRefused(t *testing.T) {
	s := scdLampBoard(t)
	if err := s.SetBeacon(true); err == nil {
		t.Errorf("SetBeacon(true) wrote a value nobody has seen light the beacon")
	}
	if got := word(s, 0x6090); got != 0 {
		t.Errorf("a refused SetBeacon(true) still wrote %#x", got)
	}
}
