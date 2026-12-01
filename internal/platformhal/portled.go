package platformhal

import "fmt"

// LEDState is what one front-panel port lamp shows. Link LEDs on this
// hardware are not RGB or dimmable -- off, or whichever of up to two emitters
// the board has -- so this is a small enum rather than a colour value.
type LEDState byte

const (
	LEDOff LEDState = iota
	LEDGreen
	LEDAmber
)

func (s LEDState) String() string {
	switch s {
	case LEDOff:
		return "off"
	case LEDGreen:
		return "green"
	case LEDAmber:
		return "amber"
	}
	return "unknown"
}

// PortLEDTable is where a board's per-port front-panel LEDs are, as
// memory-mapped words on the controller.
//
// Only the ADDRESSES are board data in the sense the rest of this package
// uses the term -- i.e. measured and stated rather than assumed. What VALUE
// lights a port green, amber or off is a separate question this table does
// not answer: see the driver's own PortLEDColours, which is loaded from a
// generated file for the same reason internal/platformhal/scd's chassis-lamp
// map is. An address can be read off a register-offset list; a colour can
// only be confirmed by writing a candidate and looking at the panel, and a
// wrong guess here just leaves a lamp lit or dark, which is why it is kept
// out of this struct and out of board.yml.
type PortLEDTable struct {
	// Base is the first port's register offset.
	Base int `yaml:"base"`
	// Stride is the byte distance from one port's register to the next.
	Stride int `yaml:"stride"`
	// Count is how many ports have a lamp here.
	Count int `yaml:"count"`
}

// Validate checks the table is at least self-consistent. It cannot check that
// the addresses are right -- only hardware can -- so a validated table is one
// that is not obviously wrong, not one that is known good.
func (t *PortLEDTable) Validate() error {
	if t == nil {
		return nil
	}
	switch {
	case t.Base <= 0:
		return fmt.Errorf("port_leds: base %#x is not a register offset", t.Base)
	case t.Stride <= 0:
		return fmt.Errorf("port_leds: stride %d must be positive", t.Stride)
	case t.Count < 1 || t.Count > 256:
		return fmt.Errorf("port_leds: count %d is outside 1..256", t.Count)
	}
	return nil
}

// Offset returns the register offset of port p (1-based), and whether p is in
// range.
func (t *PortLEDTable) Offset(p int) (int, bool) {
	if t == nil || p < 1 || p > t.Count {
		return 0, false
	}
	return t.Base + t.Stride*(p-1), true
}
