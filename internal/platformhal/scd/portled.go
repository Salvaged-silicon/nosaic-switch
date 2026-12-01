package scd

import (
	"bufio"
	"errors"
	"fmt"
	"os"
	"strconv"
	"strings"

	"github.com/salvaged-silicon/nosaic-switch/internal/platformhal"
)

// Per-port front-panel LEDs, on boards whose controller is an SCD.
//
// # Addresses vs colours
//
// Where the port lamps ARE is board data: on this family it is measured by
// reading the register map off the running controller (see board.yml's
// port_leds and docs/hardware.md), and platformhal.PortLEDTable carries it.
//
// What VALUE lights a lamp green, amber or off is a DIFFERENT question this
// file refuses to guess at. The sibling 7050SX2/7050TX-64 boards use bit 28
// for green and bit 27 for amber in a word at the same kind of SCD offset --
// but that was established on THOSE boards by writing a value and having
// somebody look at the panel, and this codebase has twice powered a switch
// off by assuming one board's register encoding carries to the next. A wrong
// guess here is lower stakes than that -- an LED register is not a reset or a
// fan PWM line -- but "probably the same bits" is still a guess, and a panel
// driven from one would be this driver telling an operator something false
// about the hardware.
//
// So the colour encoding is NOT compiled in. It is loaded from a generated
// file, `/etc/nosaic/portleds.conf`, the same arrangement as the chassis lamp
// map in statusled.go and for the same reason -- and until that file exists,
// SetPortLED refuses rather than writing a plausible-looking word.
//
// Generate it with `nosaic platform ledshow probe <port>`, which writes ONE
// candidate word to ONE port, asks what the panel shows, and lets you record
// the answer. A reasonable first candidate to try is the sibling boards'
// encoding (green = 0x10000000, amber = 0x08000000, off = 0x00000000) -- but
// try it and look, rather than trust it.
const portLEDConfPath = "/etc/nosaic/portleds.conf"

// ErrNoPortLEDColours is returned when the board's port-LED colour encoding
// has not been established yet.
var ErrNoPortLEDColours = errors.New(
	"this board's port LED colour encoding is not configured: run " +
		"`nosaic platform ledshow probe <port>` against your own switch and " +
		"save the result as " + portLEDConfPath)

type portLEDColourMap struct {
	word      map[platformhal.LEDState]uint32
	loaded    bool
	loadErr   error
	attempted bool
}

func (s *SCD) loadPortLEDColours() (*portLEDColourMap, error) {
	if s.portLEDColours == nil {
		s.portLEDColours = &portLEDColourMap{}
	}
	m := s.portLEDColours
	if m.attempted {
		return m, m.loadErr
	}
	m.attempted = true

	path := portLEDConfPath
	if p := os.Getenv("NOSAIC_PORTLEDS"); p != "" {
		path = p
	}
	f, err := os.Open(path)
	if err != nil {
		m.loadErr = ErrNoPortLEDColours
		return m, m.loadErr
	}
	defer f.Close()

	word := map[platformhal.LEDState]uint32{}
	sc := bufio.NewScanner(f)
	for ln := 1; sc.Scan(); ln++ {
		line := sc.Text()
		if i := strings.IndexByte(line, '#'); i >= 0 {
			line = line[:i]
		}
		line = strings.TrimSpace(line)
		if line == "" {
			continue
		}
		k, v, ok := strings.Cut(line, "=")
		if !ok {
			m.loadErr = fmt.Errorf("%s:%d: not key=value: %q", path, ln, line)
			return m, m.loadErr
		}
		k, v = strings.TrimSpace(k), strings.TrimSpace(v)
		n, perr := strconv.ParseUint(v, 0, 32)
		if perr != nil {
			m.loadErr = fmt.Errorf("%s:%d: %s: %w", path, ln, k, perr)
			return m, m.loadErr
		}
		switch k {
		case "off_word":
			word[platformhal.LEDOff] = uint32(n)
		case "green_word":
			word[platformhal.LEDGreen] = uint32(n)
		case "amber_word":
			word[platformhal.LEDAmber] = uint32(n)
		default:
			m.loadErr = fmt.Errorf("%s:%d: unknown key %q", path, ln, k)
			return m, m.loadErr
		}
	}
	if err := sc.Err(); err != nil {
		m.loadErr = fmt.Errorf("%s: %w", path, err)
		return m, m.loadErr
	}
	for _, need := range []struct {
		s platformhal.LEDState
		k string
	}{{platformhal.LEDOff, "off_word"}, {platformhal.LEDGreen, "green_word"}} {
		if _, ok := word[need.s]; !ok {
			m.loadErr = fmt.Errorf("%s: needs %s", path, need.k)
			return m, m.loadErr
		}
	}
	// Amber is optional: a board probed only for on/off still works, as a
	// link-or-dark panel, which degrades correctly rather than refusing
	// outright over a colour nobody tested.
	if _, ok := word[platformhal.LEDAmber]; !ok {
		word[platformhal.LEDAmber] = word[platformhal.LEDGreen]
	}
	m.word = word
	m.loaded = true
	return m, nil
}

// PortLEDCount reports how many front-panel port lamps this board has, or 0
// if it has none.
func (s *SCD) PortLEDCount() int {
	if s.portLEDs == nil {
		return 0
	}
	return s.portLEDs.Count
}

// SetPortLED lights one front-panel port lamp.
//
// Write-only, like the sibling chassis lamps on this SCD family: these
// registers do not read back the panel, only whatever was last written to
// them, so there is nothing to verify by reading and no read-modify-write to
// do. The whole word is the colour.
func (s *SCD) SetPortLED(port int, state platformhal.LEDState) error {
	if s.portLEDs == nil {
		return fmt.Errorf("%w: this board has no port LED table", platformhal.ErrUnsupported)
	}
	off, ok := s.portLEDs.Offset(port)
	if !ok {
		return fmt.Errorf("port %d is outside this board's %d port lamps", port, s.portLEDs.Count)
	}
	m, err := s.loadPortLEDColours()
	if err != nil {
		return err
	}
	w, ok := m.word[state]
	if !ok {
		return fmt.Errorf("port %d: no word configured for state %v", port, state)
	}
	if off+4 > len(s.bar) {
		return fmt.Errorf("port %d: register %#x is past the mapped BAR", port, off)
	}
	s.write32(off, w)
	return nil
}

// SetPortLEDRaw writes a candidate word straight to one port's register,
// bypassing the colour map entirely. This is the probe primitive: it exists
// so the colour encoding can be discovered -- write a value, look at the
// panel -- without first having the file that SetPortLED requires.
//
// One port, one write, nothing else touched. The same discipline as the
// read-only SMBus scan and the S-Channel self-test: a bring-up tool is
// scoped as narrowly as the question it answers.
func (s *SCD) SetPortLEDRaw(port int, word uint32) error {
	if s.portLEDs == nil {
		return fmt.Errorf("%w: this board has no port LED table", platformhal.ErrUnsupported)
	}
	off, ok := s.portLEDs.Offset(port)
	if !ok {
		return fmt.Errorf("port %d is outside this board's %d port lamps", port, s.portLEDs.Count)
	}
	if off+4 > len(s.bar) {
		return fmt.Errorf("port %d: register %#x is past the mapped BAR", port, off)
	}
	s.write32(off, word)
	return nil
}
