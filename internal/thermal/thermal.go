// Package thermal is NOSaic's cooling loop.
//
// Every switch has fans and sensors, so this is board-independent: it talks to
// platformhal.Cooling and nothing else. What varies per board is the curve --
// where a chassis wants full cooling differs with its airflow and its silicon
// -- and that is board data, not code.
//
// The design is EdgeNOS's, which ran it on the Arista 7050SX2, and the
// reasoning is preserved with it because every property here exists to stop a
// specific way of cooking a switch.
package thermal

import (
	"context"
	"fmt"
	"io"
	"time"

	"github.com/salvaged-silicon/nosaic-switch/internal/platformhal"
)

// Curve is where a board wants its fans.
type Curve struct {
	// MinC and below sits at the floor; MaxC and above is flat out.
	MinC, MaxC int
	// SlewDownMax is how much the duty may fall in one interval. Rises are
	// applied immediately.
	SlewDownMax int
	Interval    time.Duration
}

// DefaultCurve is used where a board states nothing. Deliberately cautious:
// a board that has not said what it wants gets more cooling, not less.
var DefaultCurve = Curve{MinC: 35, MaxC: 65, SlewDownMax: 5, Interval: 10 * time.Second}

// WithDefaults fills in anything a board left unset.
func (c Curve) WithDefaults() Curve {
	if c.MinC == 0 && c.MaxC == 0 {
		c.MinC, c.MaxC = DefaultCurve.MinC, DefaultCurve.MaxC
	}
	if c.SlewDownMax <= 0 {
		c.SlewDownMax = DefaultCurve.SlewDownMax
	}
	if c.Interval <= 0 {
		c.Interval = DefaultCurve.Interval
	}
	return c
}

// Target maps the hottest sensor to a fan duty.
//
// A temperature below zero means nothing could be read, and the answer to that
// is full cooling. The failure mode of a cooling loop must be too much
// cooling; the one thing it must never do is hold its last value because it
// could not measure anything.
func (c Curve) Target(hotC, floor int) int {
	c = c.WithDefaults()
	switch {
	case hotC < 0:
		return 100
	case hotC <= c.MinC:
		return floor
	case hotC >= c.MaxC:
		return 100
	}
	return floor + (hotC-c.MinC)*(100-floor)/(c.MaxC-c.MinC)
}

// Sensors is the part of the HAL the loop reads.
type Sensors interface {
	Temperatures() (map[string]int, error)
}

// Lamps is a board that has chassis health lamps.
//
// Optional, and asked for by type assertion rather than added to Cooling: a
// board with fans and no status lamps is an ordinary switch, not a board with
// an unimplementable interface. The lamps are driven from here because this is
// the loop already reading the fans and the sensors every cycle -- rendering
// health from numbers measured for another purpose is what stops the panel and
// the cooling from ever disagreeing about how the box is doing.
type Lamps interface {
	HealthLamps(fans []platformhal.Fan, hottestC, maxC int, fanErr error) error
	// LampsUnmanaged marks the panel as no longer being rendered.
	LampsUnmanaged() error
}

// Hottest returns the highest sensor reading in whole degrees, or -1 if
// nothing could be read.
//
// "Hottest" means the hottest thing the HAL can measure, which on every board
// so far is a set of board sensors on an i2c monitor. It is not the hottest
// thing in the box: the switch ASIC's own die is typically the largest heat
// source by a wide margin, and no board's HAL reports it yet, so this loop has
// never seen it. Boards compensate with a conservative band -- margin standing
// in for a missing sensor, not headroom to spend.
//
// The die belongs behind the HAL like every other sensor, with each board
// implementing its own way to reach it (the SDK over PCIe on one board is not
// the answer on the next). Nothing changes in this loop when that lands: it
// arrives through Temperatures() and is simply another reading to be hottest.
// What does want revisiting is each board's band, which was set blind to it.
func Hottest(s Sensors) (int, map[string]int) {
	temps, err := s.Temperatures()
	if err != nil && len(temps) == 0 {
		return -1, nil
	}
	hot := -1
	for _, milli := range temps {
		if c := milli / 1000; c > hot {
			hot = c
		}
	}
	return hot, temps
}

// Run drives the fans until the context is cancelled.
//
// It starts at full and comes down: starting at the floor and ramping up
// leaves a box that is already hot under-cooled for a whole interval. However
// it ends -- cancellation, a failure, the caller dying -- the fans are left at
// full, not at whatever a cool moment happened to command.
func Run(ctx context.Context, c platformhal.Cooling, s Sensors, curve Curve, once bool, log io.Writer) error {
	curve = curve.WithDefaults()
	floor := c.FanFloorPercent()

	lastLampErr := ""
	cur := 100
	var initRefused int
	var initErr error
	_ = platformhal.WithLockBestEffort("", func() error {
		initRefused, initErr = c.SetFanPercent(cur)
		return nil
	})
	if initErr != nil {
		return fmt.Errorf("cannot command the fans at all (%d of %d refused): %w",
			initRefused, c.FanCount(), initErr)
	}

	defer func() {
		// Nothing renders health once this returns, so a green status lamp
		// would be a stale claim rather than a reading. Amber says "not being
		// managed", which is what is true.
		_ = platformhal.WithLockBestEffort("", func() error {
			if l, ok := c.(Lamps); ok {
				_ = l.LampsUnmanaged()
			}
			fmt.Fprintf(log, "thermal: stopping, setting fans to 100%%\n")
			if refused, err := c.SetFanPercent(100); err != nil {
				fmt.Fprintf(log, "thermal: COULD NOT RESTORE FULL COOLING "+
					"(%d of %d refused): %v\n", refused, c.FanCount(), err)
			}
			return nil
		})
	}()

	fmt.Fprintf(log, "thermal: floor %d%%, %d°C->%d°C maps %d%%->100%%, every %s\n",
		floor, curve.MinC, curve.MaxC, floor, curve.Interval)

	for {
		_ = platformhal.WithLockBestEffort("", func() error {
			hot, temps := Hottest(s)
			want := curve.Target(hot, floor)

			// Up immediately, down slowly. Falling instantly makes the fans
			// oscillate around a threshold; rising slowly would be a thermal risk,
			// so the asymmetry is deliberate.
			switch {
			case want > cur:
				cur = want
			case cur-want > curve.SlewDownMax:
				cur -= curve.SlewDownMax
			default:
				cur = want
			}

			note := ""
			if refused, err := c.SetFanPercent(cur); err != nil {
				// The hardware holds its last value, which is why this starts
				// high. Say so loudly and keep trying.
				note = fmt.Sprintf("   *** %d of %d FANS REFUSED ***", refused, c.FanCount())
			}
			if hot < 0 {
				fmt.Fprintf(log, "thermal: NO SENSOR READABLE -> %d%%%s\n", cur, note)
			} else {
				fmt.Fprintf(log, "thermal: hottest %d°C %v -> %d%%%s\n", hot, temps, cur, note)
			}

			// The panel, from the same measurements. A lamp that cannot be written
			// is worth one log line and nothing more: cooling is the job here, and
			// a switch that stops cooling itself because an LED refused a write
			// would be a far worse bug than a dark lamp.
			if l, ok := c.(Lamps); ok {
				fans, fanErr := c.Fans()
				if err := l.HealthLamps(fans, hot, curve.MaxC, fanErr); err != nil {
					// Once per distinct fault, not once per sweep. A board with no
					// lamp map is in a steady state, and repeating it every
					// interval for ever is how a log stops being read.
					if s := err.Error(); s != lastLampErr {
						fmt.Fprintf(log, "thermal: chassis lamps: %v\n", err)
						lastLampErr = s
					}
				} else {
					lastLampErr = ""
				}
			}
			return nil
		})

		if once {
			return nil
		}
		select {
		case <-ctx.Done():
			return nil
		case <-time.After(curve.Interval):
		}
	}
}
