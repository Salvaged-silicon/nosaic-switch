package main

import (
	"context"
	"fmt"
	"os"
	"os/signal"
	"strconv"
	"strings"
	"syscall"
	"time"

	"github.com/salvaged-silicon/nosaic-switch/internal/ledshow"
	"github.com/salvaged-silicon/nosaic-switch/internal/platformhal"
)

const ledshowUsage = `usage: nosaic platform ledshow <command>

  probe <port> <word>    write one candidate colour word to one port's lamp
                          and look at the panel. word is hex, e.g. 0x10000000.
                          Nothing else is touched -- see internal/platformhal
                          /scd/portled.go for why this exists instead of a
                          compiled-in guess.

  run <pattern> [options]
                          run a light-show pattern against this board's port
                          lamps. Requires ` + "`/etc/nosaic/portleds.conf`" + `
                          (built from a probe session) -- see the error if
                          it's missing.

                          patterns: %s

                          --epoch <unix-seconds>   when t=0 is. Give the SAME
                                                    value on every switch in
                                                    the show so they render
                                                    identical frames from
                                                    their own synced clocks --
                                                    see internal/ledshow for
                                                    why no other sync is
                                                    needed. Default: now.
                          --fps <n>                frames per second (default 10)
                          --rows <n>                canvas rows (default 1 --
                                                    this board's panel is
                                                    physically one row)
                          --cols <n>                canvas columns (default:
                                                    this board's port count)
                          --duration <seconds>     stop after this long
                                                    (default: runs until
                                                    Ctrl-C)

Ports are filled row-major, left to right then top to bottom, 1-based, up to
this board's port count -- extra canvas cells beyond that are rendered but not
written anywhere. Ctrl-C (or --duration elapsing) turns every lamp off before
exiting, rather than leaving the panel on a frozen frame.
`

type portLEDHAL interface {
	PortLEDCount() int
	SetPortLED(int, platformhal.LEDState) error
}

type portLEDRawHAL interface {
	SetPortLEDRaw(int, uint32) error
}

func ledshowCmd(hal platformhal.HAL, args []string) error {
	if len(args) == 0 {
		fmt.Printf(ledshowUsage, strings.Join(ledshow.Names(), ", "))
		return nil
	}
	switch args[0] {
	case "probe":
		return ledshowProbe(hal, args[1:])
	case "run":
		return ledshowRun(hal, args[1:])
	}
	return fmt.Errorf("unknown ledshow command %q", args[0])
}

func ledshowProbe(hal platformhal.HAL, args []string) error {
	r, ok := hal.(portLEDRawHAL)
	if !ok {
		return fmt.Errorf("%w: this board's driver has no port LED table", platformhal.ErrUnsupported)
	}
	if len(args) < 2 {
		fmt.Println(`usage: nosaic platform ledshow probe <port> <word>

Writes ONE word to ONE port's lamp register and nothing else. Look at the
panel after each call and note what it shows.

A reasonable first word to try, inherited from the sibling 7050SX2/7050TX-64
boards on the same SCD family but NOT confirmed on this board:

  0x10000000   (their "green")
  0x08000000   (their "amber")
  0x00000000   (their "off")

Once you know which word (if any) produces green, amber and off on THIS
board's panel, write them to /etc/nosaic/portleds.conf as:

  off_word   = 0x...
  green_word = 0x...
  amber_word = 0x...   (optional -- omit if the panel has no amber)

then 'nosaic platform ledshow run' will work.`)
		return nil
	}
	port, err := strconv.Atoi(args[0])
	if err != nil {
		return fmt.Errorf("port %q is not a number", args[0])
	}
	word, err := strconv.ParseUint(strings.TrimPrefix(args[1], "0x"), 16, 32)
	if err != nil {
		return fmt.Errorf("word %q is not a 32-bit hex value", args[1])
	}
	if err := r.SetPortLEDRaw(port, uint32(word)); err != nil {
		return err
	}
	fmt.Printf("wrote %#08x to port %d's lamp register. What does the panel show?\n", uint32(word), port)
	return nil
}

func ledshowRun(hal platformhal.HAL, args []string) error {
	l, ok := hal.(portLEDHAL)
	if !ok {
		return fmt.Errorf("%w: this board's driver has no port LED table", platformhal.ErrUnsupported)
	}
	if len(args) == 0 {
		return fmt.Errorf("usage: nosaic platform ledshow run <pattern> [options]\n"+
			"  patterns: %s", strings.Join(ledshow.Names(), ", "))
	}
	name := args[0]
	pattern, ok := ledshow.Registry[name]
	if !ok {
		return fmt.Errorf("unknown pattern %q (have: %s)", name, strings.Join(ledshow.Names(), ", "))
	}

	count := l.PortLEDCount()
	if count == 0 {
		return fmt.Errorf("this board reports no port lamps")
	}

	epoch := time.Now()
	fps := 10.0
	rows := 1
	cols := count
	var duration time.Duration

	rest := args[1:]
	for i := 0; i < len(rest); i++ {
		next := func() (string, error) {
			if i+1 >= len(rest) {
				return "", fmt.Errorf("%s needs a value", rest[i])
			}
			i++
			return rest[i], nil
		}
		switch rest[i] {
		case "--epoch":
			v, err := next()
			if err != nil {
				return err
			}
			sec, err := strconv.ParseInt(v, 10, 64)
			if err != nil {
				return fmt.Errorf("--epoch %q is not a unix timestamp in seconds", v)
			}
			epoch = time.Unix(sec, 0)
		case "--fps":
			v, err := next()
			if err != nil {
				return err
			}
			fps, err = strconv.ParseFloat(v, 64)
			if err != nil {
				return fmt.Errorf("--fps %q is not a number", v)
			}
		case "--rows":
			v, err := next()
			if err != nil {
				return err
			}
			rows, err = strconv.Atoi(v)
			if err != nil {
				return fmt.Errorf("--rows %q is not a number", v)
			}
		case "--cols":
			v, err := next()
			if err != nil {
				return err
			}
			cols, err = strconv.Atoi(v)
			if err != nil {
				return fmt.Errorf("--cols %q is not a number", v)
			}
		case "--duration":
			v, err := next()
			if err != nil {
				return err
			}
			sec, err := strconv.ParseFloat(v, 64)
			if err != nil {
				return fmt.Errorf("--duration %q is not a number of seconds", v)
			}
			duration = time.Duration(sec * float64(time.Second))
		default:
			return fmt.Errorf("unknown option %q", rest[i])
		}
	}
	if rows < 1 || cols < 1 {
		return fmt.Errorf("--rows/--cols must be at least 1")
	}

	fmt.Printf("ledshow: %s, %dx%d canvas, %g fps, epoch %s (%s)\n",
		name, cols, rows, fps, epoch.Format(time.RFC3339), relTime(epoch))
	fmt.Printf("ledshow: driving %d of this board's %d port lamp(s). Ctrl-C to stop.\n",
		min(rows*cols, count), count)

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	if duration > 0 {
		var cancel context.CancelFunc
		ctx, cancel = context.WithTimeout(ctx, duration)
		defer cancel()
	}

	render := func(f ledshow.Frame) error {
		port := 1
		for y := 0; y < rows; y++ {
			for x := 0; x < cols; x++ {
				if port <= count {
					if err := l.SetPortLED(port, f[y][x]); err != nil {
						return fmt.Errorf("port %d: %w", port, err)
					}
				}
				port++
			}
		}
		return nil
	}

	err := ledshow.Run(ctx, epoch, fps, pattern, cols, rows, render)

	// Dark rather than frozen on whatever frame was showing when this
	// stopped -- the same reasoning nosaic_led_stop uses in the datapath's
	// own LED driver.
	for p := 1; p <= count; p++ {
		_ = l.SetPortLED(p, platformhal.LEDOff)
	}
	fmt.Println("\nledshow: stopped, panel cleared.")
	return err
}

func relTime(t time.Time) string {
	d := time.Until(t)
	if d >= 0 {
		return fmt.Sprintf("starts in %s", d.Round(time.Millisecond))
	}
	return fmt.Sprintf("started %s ago", (-d).Round(time.Millisecond))
}
