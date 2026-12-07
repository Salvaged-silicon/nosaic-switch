package main

import (
	"context"
	"errors"
	"fmt"
	"io"
	"os"
	"sort"
	"strconv"
	"strings"
	"text/tabwriter"
	"time"

	"github.com/salvaged-silicon/nosaic-switch/internal/board"
	"github.com/salvaged-silicon/nosaic-switch/internal/platformhal"
	// Board HAL drivers, linked in for their registration. A board asking
	// for a driver gets one only if it is here, which keeps board data
	// honest about what exists.
	_ "github.com/salvaged-silicon/nosaic-switch/internal/platformhal/as4610"
	_ "github.com/salvaged-silicon/nosaic-switch/internal/platformhal/n3172tq" // registers the "n3172tq" driver
	_ "github.com/salvaged-silicon/nosaic-switch/internal/platformhal/s6000"   // registers the "s6000" driver
	"github.com/salvaged-silicon/nosaic-switch/internal/platformhal/scd"
	"github.com/salvaged-silicon/nosaic-switch/internal/platformhal/sff"
)

const platformUsage = `usage: nosaic platform <command>

  status               what the board reports about itself
  mac                  the board's own base MAC, from its identity PROM
  release-asic         take the switch chip out of reset and wait for it
  asic                 what the switch chip says about itself (read-only)
  transceivers         which front-panel cages have modules in them
  retimer [--program]  the signal repeater in front of some cages
  tx <cage|all> on|off turn transmitters on or off
  thermal [--once] [--interval N]
                       run the cooling loop: fans track the hottest sensor,
                       fail to full cooling, and are left at full on exit
  beacon [on|off]      the blue locator, for finding this box in a rack
  ledshow probe <port> <word>
                       write a candidate colour word to one port lamp
  ledshow run <pattern> [options]
                       run a light-show pattern across the front panel
  linkmap              which ports the chip will actually egress to
  scd diff <start> <end>
                       which controller registers are moving (read-only)
  smbus scan [accel] [bus]
                       which addresses answer on the board controller's bus
  i2c <bus> <addr> <reg> [count]
                       read raw i2c registers
  i2c write <bus> <addr> <reg> <value>
                       write one -- bring-up only, and read the warning
  schan selftest       prove S-Channel reaches the chip (read-only)
  schan read <addr>    one register read over S-Channel
  watchdog status      whether the hardware watchdog is armed
  watchdog arm <ms>    arm it; the action is a power cycle
  watchdog disarm      stop it -- only with a console attached
  watchdog raw <hex>   write the register verbatim (bring-up only)

Reads the running board's id from /etc/nosaic/board, or --board <id>.
`

func platformCmd(args []string) error {
	boardID := ""
	var rest []string
	for i := 0; i < len(args); i++ {
		if args[i] == "--board" && i+1 < len(args) {
			boardID = args[i+1]
			i++
			continue
		}
		rest = append(rest, args[i])
	}
	if len(rest) == 0 {
		fmt.Print(platformUsage)
		return nil
	}

	hal, b, err := openBoardHAL(boardID)
	if err != nil {
		return err
	}
	if c, ok := hal.(interface{ Close() error }); ok {
		defer c.Close()
	}

	switch rest[0] {
	case "status":
		return platformStatus(hal, b)
	case "mac":
		return boardMAC(hal)
	case "release-asic":
		return releaseASIC(hal, b)
	case "asic":
		return probeASIC(hal)
	case "smbus":
		return smbusCmd(hal, rest[1:])
	case "linkmap":
		return linkmapCmd(b, args[1:])
	case "schan":
		return schanCmd(b, rest[1:])
	case "scd":
		// Read-only. See scddiff.go for why watching beats probing here.
		if len(rest) > 1 && rest[1] == "diff" {
			return scdDiff(hal, rest[2:])
		}
		return fmt.Errorf("usage: nosaic platform scd diff <start> <end>")
	case "i2c":
		// Read-only, and deliberately not part of any board's driver: it
		// is the instrument the cage-expander map is derived WITH, not a
		// capability a board has. See i2craw.go.
		return i2cReadCmd(rest[1:])
	case "retimer":
		// The repeater between the ASIC and the cages behind it. Reports by
		// default and programs only when asked, because the values it writes
		// are per-board tuning and a wrong one is a marginal link rather than
		// a dead one.
		sc, ok := hal.(*scd.SCD)
		if !ok {
			return fmt.Errorf("this board's platform driver has no repeater support")
		}
		if len(rest) > 1 && rest[1] == "--program" {
			t, err := scd.LoadRetimerTuning(scd.RetimerConfPath)
			if err != nil {
				return err
			}
			if err := sc.ProgramRetimer(t, func(f string, a ...any) {
				fmt.Printf(f+"\n", a...)
			}); err != nil {
				return err
			}
		}
		out, err := sc.RetimerReport()
		if err != nil {
			return err
		}
		fmt.Print(out)
		return nil

	case "transceivers", "xcvr":
		return showTransceivers(hal, rest[1:])
	case "tx":
		return setCageTX(hal, rest[1:])
	case "thermal":
		return thermalCmd(hal, b, rest[1:])
	case "watchdog":
		return watchdogCmd(hal, rest[1:])
	case "beacon":
		return beaconCmd(hal, rest[1:])
	case "ledshow":
		return ledshowCmd(hal, rest[1:])
	}
	return fmt.Errorf("unknown platform command %q", rest[0])
}

// openBoardHAL finds which board this is and opens its driver.
//
// The board is identified from the running system rather than assumed, because
// the wrong board's driver means writing the wrong registers on real hardware.
func openBoardHAL(id string) (platformhal.HAL, *board.Board, error) {
	// A NOSaic image carries its own board description, so on the switch this
	// needs no argument and cannot be told the wrong board. Off the switch --
	// in the source tree -- the board must be named, because there is nothing
	// to identify and guessing would mean writing one board's registers on
	// another's hardware.
	if id == "" {
		b, err := board.Load(installedBoardFile)
		if err != nil {
			return nil, nil, fmt.Errorf("cannot tell which board this is: %w "+
				"(on a NOSaic image this is written at build time; "+
				"elsewhere pass --board <id>)", err)
		}
		return openFor(b)
	}
	boards, err := board.LoadAll(repoRoot())
	if err != nil {
		return nil, nil, err
	}
	for _, b := range boards {
		if b.ID == id {
			return openFor(b)
		}
	}
	return nil, nil, fmt.Errorf("no board port named %q", id)
}

// installedBoardFile is where a NOSaic image records what hardware it is on.
var installedBoardFile = "/etc/nosaic/board.yml"

func openFor(b *board.Board) (platformhal.HAL, *board.Board, error) {
	cfg := platformhal.Config{
		PCI:                    b.PlatformHAL.PCI,
		ASICPCI:                b.PlatformHAL.ASICPCI,
		SMBus:                  b.PlatformHAL.SMBus,
		Cages:                  b.PlatformHAL.Cages,
		PortLEDs:               b.PlatformHAL.PortLEDs,
		Resets:                 b.PlatformHAL.Resets,
		SwitchResetBits:        b.PlatformHAL.SwitchResetBits,
		SwitchResetAlwaysPulse: b.PlatformHAL.SwitchResetAlwaysPulse,
		SwitchPCIeAfterConfig:  b.PlatformHAL.SwitchPCIeAfterConfig,
		Prefdl:                 b.PlatformHAL.Prefdl,
		BoardData:              b.PlatformHAL.N3172TQ,
	}
	if p := b.PlatformHAL.Prefdl; p != nil {
		cfg.Prefdl = &platformhal.I2CAddr{Bus: p.Bus, Addr: p.Addr}
	}
	hal, err := platformhal.Open(b.PlatformHAL.Driver, cfg)
	if err != nil {
		return nil, nil, err
	}
	return hal, b, nil
}

func platformStatus(hal platformhal.HAL, b *board.Board) error {
	w := tabwriter.NewWriter(os.Stdout, 0, 0, 2, ' ', 0)
	fmt.Fprintf(w, "board\t%s\n", b.ID)

	// Every line below reports what the hardware said or why it could not
	// say, never a plausible-looking default. A HAL that invents a reading
	// makes the box unfalsifiable.
	if id, err := hal.Board(); err != nil {
		fmt.Fprintf(w, "identity\t— %v\n", err)
	} else {
		fmt.Fprintf(w, "identity\t%s  serial %s  rev %s  sid %s\n",
			id.Model, id.Serial, id.Revision, id.SID)
		if len(id.MAC) > 0 {
			fmt.Fprintf(w, "mac\t%s  (%d addresses)\n", id.MAC, id.MACCount)
		}
	}

	for _, r := range []platformhal.Reset{platformhal.ResetSwitchCore, platformhal.ResetSwitchPCIe} {
		held, err := hal.ResetState(r)
		switch {
		case err != nil:
			fmt.Fprintf(w, "reset %s\t— %v\n", r, err)
		case held:
			fmt.Fprintf(w, "reset %s\tHELD in reset\n", r)
		default:
			fmt.Fprintf(w, "reset %s\treleased\n", r)
		}
	}

	if wd, err := hal.Watchdog(); err != nil {
		fmt.Fprintf(w, "watchdog\t— %v\n", err)
	} else if armed, ms, err := wd.Armed(); err != nil {
		fmt.Fprintf(w, "watchdog\t— %v\n", err)
	} else if armed {
		fmt.Fprintf(w, "watchdog\tarmed, %d ms, power-cycles on expiry\n", ms)
	} else {
		fmt.Fprintf(w, "watchdog\tNOT armed\n")
	}

	if r, ok := hal.(interface{ FanControllerRevision() (byte, error) }); ok {
		if rev, err := r.FanControllerRevision(); err != nil {
			fmt.Fprintf(w, "fan controller\t— %v\n", err)
		} else {
			fmt.Fprintf(w, "fan controller\tCPLD revision %#02x\n", rev)
		}
	}
	if f, ok := hal.(platformhal.Cooling); ok {
		if fans, err := f.Fans(); err != nil {
			fmt.Fprintf(w, "fans\t— %v\n", err)
		} else {
			for _, fan := range fans {
				if !fan.Present {
					fmt.Fprintf(w, "fan %d\tabsent (%s)\n", fan.Index, fan.Raw)
					continue
				}
				if fan.RPM == 0 {
					fmt.Fprintf(w, "fan %d\tPRESENT BUT STOPPED, duty %d%% (%s)\n",
						fan.Index, fan.Percent, fan.Raw)
					continue
				}
				fmt.Fprintf(w, "fan %d\t%d rpm, duty %d%%\n",
					fan.Index, fan.RPM, fan.Percent)
			}
		}
	}

	temps, err := hal.Temperatures()
	if err != nil && len(temps) == 0 {
		fmt.Fprintf(w, "temperature\t— %v\n", err)
	}
	names := make([]string, 0, len(temps))
	for n := range temps {
		names = append(names, n)
	}
	sort.Strings(names)
	for _, n := range names {
		fmt.Fprintf(w, "temp %s\t%.1f °C\n", n, float64(temps[n])/1000)
	}

	if r, ok := hal.(interface{ PSURaw() uint32 }); ok {
		fmt.Fprintf(w, "psu register\t%#08x\n", r.PSURaw())
	}
	if psus, err := hal.PSUPresent(); err != nil {
		fmt.Fprintf(w, "psu\t— %v\n", err)
	} else {
		for _, n := range sortedKeys(psus) {
			state := "absent"
			if psus[n] {
				state = "present"
			}
			fmt.Fprintf(w, "psu %s\t%s\n", n, state)
		}
	}

	if l, ok := hal.(interface {
		LampSummary() (map[string]string, error)
	}); ok {
		lamps, err := l.LampSummary()
		if err != nil && len(lamps) == 0 {
			fmt.Fprintf(w, "chassis lamps\t— %v\n", err)
		}
		names := make([]string, 0, len(lamps))
		for n := range lamps {
			names = append(names, n)
		}
		sort.Strings(names)
		for _, n := range names {
			fmt.Fprintf(w, "lamp %s\t%s\n", n, lamps[n])
		}
	}
	return w.Flush()
}

// boardMAC prints the base MAC the board was manufactured with, and nothing
// else -- no label, no newline decoration -- because its caller is a shell
// script substituting it into `ip link set address`.
//
// Exists as its own command rather than as a field of `platform status`
// because parsing a status table in a boot script is how a formatting change
// becomes an outage.
func boardMAC(hal platformhal.HAL) error {
	h, ok := hal.(interface{ BoardMAC() (string, error) })
	if !ok {
		return fmt.Errorf("%w: this board cannot read its own MAC",
			platformhal.ErrUnsupported)
	}
	mac, err := h.BoardMAC()
	if err != nil {
		return err
	}
	fmt.Println(mac)
	return nil
}

// releaseASIC brings the switch chip onto the bus.
//
// The watchdog is checked first and the answer is only a warning: releasing a
// reset is not itself dangerous, but everything that follows it is, and a
// switch with no automatic recovery is a switch that gets recovered by hand.
func releaseASIC(hal platformhal.HAL, b *board.Board) error {
	if wd, err := hal.Watchdog(); err == nil {
		if armed, _, err := wd.Armed(); err == nil && !armed {
			fmt.Fprintln(os.Stderr,
				"warning: the watchdog is not armed. If this wedges the box, "+
					"recovery is manual. Arm it with: nosaic platform watchdog arm 60000")
		}
	}

	// Wire the driver's trace to the console. This is bring-up on hardware
	// that is not in the vendor's own open tree, so what the registers did is
	// the result, not a debugging aid.
	if t, ok := hal.(interface{ SetTrace(func(string, ...any)) }); ok {
		t.SetTrace(func(f string, a ...any) {
			fmt.Printf("  scd: "+f+"\n", a...)
		})
	}

	fmt.Println("releasing the switch chip from reset...")
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	defer cancel()
	if err := hal.ReleaseSwitchChip(ctx); err != nil {
		// ⚠ A BOARD THAT HAS NOTHING TO RELEASE IS NOT A FAILURE.
		//
		// The HAL contract says every method may answer ErrUnsupported, and a
		// board whose switch chip is already on the PCI bus -- with nothing we
		// can reach holding it in reset -- answers exactly that. This runs as
		// a generated oneshot that nosd depends on, so returning the refusal
		// takes the service database down with it and the datapath never
		// starts: the truthful answer would brick the boot.
		if errors.Is(err, platformhal.ErrUnsupported) {
			fmt.Println("this board's switch chip needs no releasing; nothing to do.")
			return nil
		}
		return err
	}
	// Not "on the bus" on every board. Where the chip enumerates only after
	// the datapath has configured it, saying so here would be false at the
	// moment it is printed, and it is the one line an operator reads to decide
	// whether a board is healthy.
	if b != nil && b.PlatformHAL.SwitchPCIeAfterConfig {
		fmt.Println("the switch chip is out of reset. It is not on the PCI bus " +
			"yet, and will not be until the datapath has configured it.")
		return nil
	}
	fmt.Println("the switch chip is on the bus.")
	return nil
}

func watchdogCmd(hal platformhal.HAL, args []string) error {
	wd, err := hal.Watchdog()
	if err != nil {
		return err
	}
	if len(args) == 0 {
		args = []string{"status"}
	}
	switch args[0] {
	case "status":
		armed, ms, err := wd.Armed()
		if err != nil {
			return err
		}
		// The raw value first, because the decode rests on a timeout model
		// established by measurement rather than from the vendor's driver.
		if r, ok := wd.(interface{ Raw() uint32 }); ok {
			fmt.Printf("register  %#08x\n", r.Raw())
		}
		if armed {
			fmt.Printf("armed, %d ms, power-cycles on expiry\n", ms)
		} else {
			fmt.Println("not armed")
		}
		return nil

	case "arm":
		if len(args) < 2 {
			return fmt.Errorf("watchdog arm needs a timeout in milliseconds")
		}
		ms, err := strconv.Atoi(args[1])
		if err != nil {
			return fmt.Errorf("timeout %q is not a number of milliseconds", args[1])
		}
		if err := wd.Arm(ms); err != nil {
			return err
		}
		// Read back rather than report success from the write having returned.
		armed, got, err := wd.Armed()
		if err != nil || !armed {
			return fmt.Errorf("armed the watchdog but it does not read back as armed")
		}
		fmt.Printf("armed, %d ms. It must be petted before then or the board power-cycles.\n", got)
		return nil

	case "raw":
		// Deliberately awkward to reach and loudly labelled. Writing this
		// register wrong either removes the recovery net or power-cycles the
		// box under whoever is working on it.
		if len(args) < 2 {
			return fmt.Errorf("watchdog raw needs a 32-bit value in hex, e.g. 0xc0001770")
		}
		v, err := strconv.ParseUint(strings.TrimPrefix(args[1], "0x"), 16, 32)
		if err != nil {
			return fmt.Errorf("%q is not a 32-bit hex value", args[1])
		}
		rw, ok := wd.(interface{ WriteRaw(uint32) uint32 })
		if !ok {
			return fmt.Errorf("%w: this board's watchdog has no raw access", platformhal.ErrUnsupported)
		}
		fmt.Printf("writing %#08x to the watchdog register\n", uint32(v))
		fmt.Printf("readback  %#08x\n", rw.WriteRaw(uint32(v)))
		return nil

	case "disarm":
		if err := wd.Disarm(); err != nil {
			return err
		}
		fmt.Println("disarmed. There is no automatic recovery now.")
		return nil
	}
	return fmt.Errorf("unknown watchdog command %q", args[0])
}

func sortedKeys(m map[string]bool) []string {
	out := make([]string, 0, len(m))
	for k := range m {
		out = append(out, k)
	}
	sort.Strings(out)
	return out
}

// probeASIC reports the switch chip's identity and whether it answers MMIO.
//
// The question it exists to answer is narrow and worth stating: everything
// known about this ASIC was learned after a kexec from the vendor OS, which
// leaves it in a state a standalone boot does not reproduce. "It answered last
// time" is not evidence for the path NOSaic takes.
func probeASIC(hal platformhal.HAL) error {
	p, ok := hal.(interface {
		ProbeASIC() (*scd.ASICProbe, error)
	})
	if !ok {
		return fmt.Errorf("%w: this board has no ASIC probe", platformhal.ErrUnsupported)
	}
	r, err := p.ProbeASIC()
	if err != nil {
		return err
	}

	w := tabwriter.NewWriter(os.Stdout, 0, 0, 2, ' ', 0)
	fmt.Fprintf(w, "pci\t%s\n", r.PCI)
	fmt.Fprintf(w, "id\t%04x:%04x  revision %02x\n", r.Vendor, r.Device, r.Revision)
	fmt.Fprintf(w, "bar0\t%#x  %d KiB\n", r.BAR0, r.BAR0Size/1024)
	switch {
	case r.DevRevOK:
		// Named from what PCI reported rather than from a constant: the point
		// of the check is that two independent paths to the chip agree, and
		// printing a fixed part number would state the opposite of what was
		// verified on any board but the first.
		fmt.Fprintf(w, "dev_rev_id\t%#08x  matches BCM%04x at revision %02x from PCI\n",
			r.DevRevID, r.Device, r.Revision)
	case r.DevRevID != 0:
		// Worth failing loudly on: the chip answered, with the wrong identity.
		fmt.Fprintf(w, "dev_rev_id\t%#08x  UNEXPECTED, PCI says BCM%04x revision %02x\n",
			r.DevRevID, r.Device, r.Revision)
	}
	w.Flush()

	if r.AllOnes {
		// Every read returning 0xffffffff is what the host bridge gives back
		// when nothing answers. Reporting it as data would be reporting the
		// absence of a chip as the presence of one.
		return fmt.Errorf("every word of BAR0 read back as 0xffffffff, which is what " +
			"a PCI read returns when nothing answers: the chip is on the bus but not " +
			"responding to MMIO")
	}

	fmt.Printf("\nBAR0 +0x000 .. +%#05x, first non-trivial words:\n", len(r.Words)*4)
	shown := 0
	for i, v := range r.Words {
		if v == 0 || v == 0xffffffff {
			continue
		}
		fmt.Printf("  +%#05x  %#08x\n", i*4, v)
		if shown++; shown >= 16 {
			fmt.Printf("  ... (%d more non-zero words)\n", countInteresting(r.Words)-shown)
			break
		}
	}
	if shown == 0 {
		fmt.Println("  (all zero -- the chip answers, but this window reads as zeroes)")
	}
	fmt.Printf("\nthe chip answers MMIO from a standalone boot.\n")
	return nil
}

func countInteresting(ws []uint32) int {
	n := 0
	for _, v := range ws {
		if v != 0 && v != 0xffffffff {
			n++
		}
	}
	return n
}

// showTransceivers reports which cages are populated.
//
// Read from the board controller, not the switch chip, so it works with the
// ASIC dark and owes nothing to the port map -- which is what makes it useful
// for establishing one. A cage with a module in it is a cage that should have
// link once the right logical port is pointed at it.
func showTransceivers(hal platformhal.HAL, args []string) error {
	// A cage number asks the module itself rather than the board about it.
	if len(args) > 0 {
		cage, err := strconv.Atoi(args[0])
		if err != nil {
			return fmt.Errorf("expected a cage number, got %q", args[0])
		}
		if len(args) > 1 && args[1] == "raw" {
			return dumpModule(hal, cage)
		}
		return showModule(hal, cage)
	}
	t, ok := hal.(interface{ Transceivers() ([]scd.Cage, error) })
	if !ok {
		return fmt.Errorf("%w: this board cannot report its cages", platformhal.ErrUnsupported)
	}
	cages, err := t.Transceivers()
	if err != nil {
		return err
	}

	w := tabwriter.NewWriter(os.Stdout, 0, 0, 2, ' ', 0)
	fmt.Fprintln(w, "cage\ttype\tstate\traw")
	var populated, empty, unknown, unpowered int
	for _, c := range cages {
		switch c.State {
		case scd.PresenceEmpty:
			empty++
			continue
		case scd.PresenceUnconfigured:
			unpowered++
		case scd.PresenceUnknown:
			unknown++
		default:
			populated++
		}
		fmt.Fprintf(w, "%d\t%s\t%s\t%#08x\n", c.Index, c.Kind, c.State, c.Raw)
	}
	w.Flush()

	fmt.Printf("\n%d populated, %d empty, %d not powered, %d undetermined, of %d cages.\n",
		populated, empty, unpowered, unknown, len(cages))

	if unpowered > 0 {
		// Not a decoding gap -- a real one. Worth stating as a thing this
		// switch is not doing rather than as a thing it cannot read.
		fmt.Println("\nThe cages that are not powered cannot be read at all: a module in\n" +
			"one answers no EEPROM and reports no presence, so it is invisible\n" +
			"rather than absent. Powering them is a step the vendor OS performs\n" +
			"at boot and NOSaic does not yet.")
	}

	if unknown > 0 {
		// Worth saying plainly rather than leaving the reader to notice.
		fmt.Println("\nThe undetermined cages read words this driver has no meaning for.\n" +
			"The three it knows were measured while the vendor OS was driving the\n" +
			"board controller, and it is not driving it now -- so these are most\n" +
			"likely the table in some other state rather than modules that are\n" +
			"present. Presence cannot be told from this until the words are\n" +
			"established for a board the vendor OS has not touched.")
	}
	return nil
}

// setCageTX turns a front-panel cage's laser on or off.
//
// The board controller gates it, not the switch chip, so this is the one thing
// no amount of correct datapath configuration can do. A cage left disabled
// produces a link that is up from this end and absent from the other.
func setCageTX(hal platformhal.HAL, args []string) error {
	t, ok := hal.(interface {
		SetTX(int, bool) (uint32, uint32, error)
	})
	if !ok {
		return fmt.Errorf("%w: this board cannot gate its transmitters", platformhal.ErrUnsupported)
	}
	if len(args) < 2 {
		return fmt.Errorf("usage: nosaic platform tx <cage> on|off")
	}
	all := args[0] == "all"
	cage := 0
	if !all {
		var err error
		cage, err = strconv.Atoi(args[0])
		if err != nil {
			return fmt.Errorf("%q is not a cage number or \"all\"", args[0])
		}
	}
	var on bool
	switch args[1] {
	case "on":
		on = true
	case "off":
		on = false
	default:
		return fmt.Errorf("expected on or off, got %q", args[1])
	}

	state := "off"
	if on {
		state = "on"
	}

	if !all {
		before, after, err := t.SetTX(cage, on)
		if err != nil {
			return err
		}
		fmt.Printf("cage %d transmitter %s: %#08x -> %#08x\n", cage, state, before, after)
		return nil
	}

	// Every cage.
	//
	// An empty cage has no laser to light, so turning them all on is not the
	// blunt instrument it sounds like -- it is the equivalent of every port
	// being administratively up, which is what a switch that has just booted
	// should be. Leaving them dark instead produces a link that is up from
	// this end and absent from the other, which is the hardest kind of fault
	// to see.
	c, ok := hal.(interface{ Transceivers() ([]scd.Cage, error) })
	if !ok {
		return fmt.Errorf("%w: this board cannot enumerate its cages", platformhal.ErrUnsupported)
	}
	cages, err := c.Transceivers()
	if err != nil {
		return err
	}
	changed, failed := 0, 0
	for _, cg := range cages {
		if _, _, err := t.SetTX(cg.Index, on); err != nil {
			failed++
			continue
		}
		changed++
	}
	fmt.Printf("%d of %d transmitters %s", changed, len(cages), state)
	if failed > 0 {
		fmt.Printf(", %d refused", failed)
	}
	fmt.Println(".")
	if failed > 0 {
		return fmt.Errorf("%d cage(s) would not change", failed)
	}
	return nil
}

// beaconCmd lights or clears the blue locator.
//
// Separate from everything the thermal loop drives, and deliberately so: this
// is the one lamp an operator sets by hand, to find a box in an aisle. Nothing
// that renders health is allowed to touch it, or it would go out while
// somebody was walking towards the rack looking for it.
func beaconCmd(hal platformhal.HAL, args []string) error {
	b, ok := hal.(interface {
		SetBeacon(bool) error
		BeaconOn() (bool, error)
	})
	if !ok {
		return fmt.Errorf("this board has no locator beacon")
	}
	if len(args) == 0 {
		on, err := b.BeaconOn()
		if err != nil {
			return err
		}
		fmt.Printf("beacon %s\n", map[bool]string{true: "on", false: "off"}[on])
		return nil
	}
	switch args[0] {
	case "on":
		return b.SetBeacon(true)
	case "off":
		return b.SetBeacon(false)
	}
	return fmt.Errorf("usage: nosaic platform beacon [on|off]")
}

// showModule reads one transceiver's own diagnostics: what it is, and how much
// light is going each way.
//
// Separate from the cage table above because they answer different questions
// from different places. The table is the SCD's view -- is a module seated,
// is its laser gated -- and is readable with the module dark and the ASIC
// down. This asks the module, over its own i2c bus, and needs it powered and
// answering.
func showModule(hal platformhal.HAL, cage int) error {
	o, ok := hal.(platformhal.Optics)
	if !ok {
		return fmt.Errorf("%w: this board cannot read its transceivers' diagnostics",
			platformhal.ErrUnsupported)
	}
	m, err := platformhal.ReadModule(o, cage, true)
	if err != nil {
		return err
	}

	w := tabwriter.NewWriter(os.Stdout, 0, 0, 2, ' ', 0)
	fmt.Fprintf(w, "cage\t%d\n", cage)
	fmt.Fprintf(w, "type\t%s (identifier %#02x)\n", m.Kind, m.Identifier)
	if m.Vendor != "" || m.PartNumber != "" {
		fmt.Fprintf(w, "vendor\t%s %s\n", m.Vendor, m.PartNumber)
	}
	if m.SerialNumber != "" {
		fmt.Fprintf(w, "serial\t%s\n", m.SerialNumber)
	}
	dead := m.DiagnosticsAllZero()
	if m.TempOK && !dead {
		fmt.Fprintf(w, "temperature\t%.1f C\n", float64(m.TempMilliC)/1000)
	}
	if m.VccOK && !dead {
		fmt.Fprintf(w, "supply\t%.2f V\n", float64(m.VccMV)/1000)
	}
	if err := w.Flush(); err != nil {
		return err
	}
	if len(m.Lanes) == 0 {
		fmt.Println("\nthis module reports no diagnostics")
		return nil
	}

	if dead {
		fmt.Println("\nthis module implements diagnostics and reports all zeroes in")
		fmt.Println("them, temperature included -- so no light level is available.")
		fmt.Println("The zeroes below are what it says, not a measurement, and say")
		fmt.Println("nothing about the link. Use `nosaic show ports` for that.")
	}

	fmt.Println()
	lw := tabwriter.NewWriter(os.Stdout, 0, 0, 2, ' ', 0)
	fmt.Fprintln(lw, "lane\trx\ttx\tbias")
	for _, l := range m.Lanes {
		tx := "not measured"
		if l.TXPowerOK {
			tx = sff.FormatDBm(l.TXPowerUW)
		}
		fmt.Fprintf(lw, "%d\t%s\t%s\t%.1f mA\n",
			l.Index, sff.FormatDBm(l.RXPowerUW), tx, float64(l.TXBiasUA)/1000)
	}
	return lw.Flush()
}

// dumpModule prints a module's raw memory, which is what you want the moment a
// decode disagrees with reality. Decoded zeroes and an unreachable bus look
// identical through any amount of formatting.
func dumpModule(hal platformhal.HAL, cage int) error {
	o, ok := hal.(platformhal.Optics)
	if !ok {
		return fmt.Errorf("%w: this board cannot read its transceivers' diagnostics",
			platformhal.ErrUnsupported)
	}
	for _, r := range []struct {
		what       string
		addr, page int
		off, n     int
	}{
		{"0x50 lower (diagnostics)", 0x50, -1, 0, 128},
		{"0x50 upper page 00h (identity)", 0x50, 0, 128, 128},
	} {
		b, err := o.ReadModuleBytes(cage, r.addr, r.page, r.off, r.n)
		if err != nil {
			fmt.Printf("%s: %v\n", r.what, err)
			continue
		}
		fmt.Printf("%s:\n", r.what)
		for i := 0; i < len(b); i += 16 {
			fmt.Printf("  %3d:", r.off+i)
			for j := i; j < i+16 && j < len(b); j++ {
				fmt.Printf(" %02x", b[j])
			}
			fmt.Println()
		}
	}
	return nil
}

// smbusScan reports which addresses answer on the board controller's SMBus.
//
// A driver is written against a part the board is known to have. This is for
// the step before that, when the question is what is on the bus at all --
// which is exactly where this board is for its fans: the chassis has them,
// nothing has been found that controls them, and a scan of one address range
// on two accelerators came back empty. A scan that covers the whole range and
// prints what it finds is a better answer than a narrower one that finds
// nothing.
//
// ⚠ READS ONLY, and it reads register 0. Probing by writing is how an
// unmapped device on a live switch gets reconfigured by a diagnostic, and
// every part on this bus is a sensor, a power controller or a signal
// conditioner on a box that may be forwarding.
//
// A scan is evidence about this board in this state, not a datasheet. An
// address that does not answer may be a part held in reset by something that
// has not run yet -- which is the same trap the transceiver cages set, where
// an unpowered cage reports exactly as an empty one.
type smbusReader interface {
	SMBusReadReg(accel, bus, addr, reg int) (byte, error)
}

func smbusScan(r smbusReader, args []string) error {
	return smbusScanTo(os.Stdout, r, args)
}

func smbusScanTo(out io.Writer, r smbusReader, args []string) error {
	accels := []int{0, 1}
	buses := []int{0, 1, 2, 3, 4, 5, 6, 7}
	atoi := func(s string) (int, error) {
		v, err := strconv.ParseInt(strings.TrimPrefix(strings.TrimPrefix(s, "0x"), "0X"), 0, 32)
		if strings.HasPrefix(s, "0x") || strings.HasPrefix(s, "0X") {
			v, err = strconv.ParseInt(s[2:], 16, 32)
		}
		return int(v), err
	}
	if len(args) > 0 {
		a, err := atoi(args[0])
		if err != nil {
			return fmt.Errorf("accelerator %q: %w", args[0], err)
		}
		accels = []int{a}
	}
	if len(args) > 1 {
		b, err := atoi(args[1])
		if err != nil {
			return fmt.Errorf("bus %q: %w", args[1], err)
		}
		buses = []int{b}
	}

	// ⚠ A SUCCESSFUL READ IS NOT A DEVICE.
	//
	// This master reports success whether or not anything acknowledged, and
	// an unpulled line reads back as all ones. Scanning two accelerators
	// here returns 1120 "answers", every one of them 0xff, which is a bus
	// with nothing on it rather than 1120 parts. The transceiver cages say
	// the same thing in the same way: an absent module reads identifier
	// 0xff.
	//
	// So all-ones is treated as silence. A part whose register 0 genuinely
	// reads 0xff would be missed, and that is the right trade: a scan that
	// reports every address on the board is not a scan.
	// ⚠ AND A REFUSAL IS NOT AN ABSENCE EITHER.
	//
	// This bus times out often enough that a device answers one read and not
	// the next -- dumping 48 registers from a part that is definitely there
	// returns a mix of values and timeouts, repeatably. A single-shot scan
	// therefore reports some present devices as missing, and "no fan
	// controller on this board" was concluded from exactly that kind of
	// scan.
	//
	// So every address is asked more than once, and only an address that
	// never answers is called silent.
	const tries = 3
	probe := func(a, b, addr int) (byte, bool) {
		for i := 0; i < tries; i++ {
			if v, err := r.SMBusReadReg(a, b, addr, 0); err == nil {
				return v, true
			}
		}
		return 0, false
	}

	found, floated, refused := 0, 0, 0
	for _, a := range accels {
		for _, b := range buses {
			for addr := 0x08; addr <= 0x77; addr++ {
				v, ok := probe(a, b, addr)
				switch {
				case !ok:
					refused++
				case v == 0xff:
					floated++
				default:
					fmt.Fprintf(out, "accel %d bus %d  %#02x  reg0 = %#02x\n", a, b, addr, v)
					found++
				}
			}
		}
	}
	fmt.Fprintf(out, "\n%d device(s); %d addresses read all-ones, %d never answered in %d tries.\n",
		found, floated, refused, tries)
	if found == 0 {
		fmt.Fprintln(out, "Nothing answered with anything but all-ones. That is a statement\n"+
			"about this board in this state, not about the board: a part held in\n"+
			"reset by a step that has not run answers exactly like a part that is\n"+
			"not fitted.")
	}
	return nil
}

// smbusCmd reads one register off the board controller's SMBus.
//
// Reads only. There is no write here on purpose: the devices on this bus are
// sensors, power controllers and signal conditioners on a switch that is
// forwarding, and a diagnostic that can only look cannot be the thing that
// took the box down.
func smbusCmd(hal platformhal.HAL, args []string) error {
	r, ok := hal.(interface {
		SMBusReadReg(accel, bus, addr, reg int) (byte, error)
	})
	if !ok {
		return fmt.Errorf("%w: this board has no SMBus to read", platformhal.ErrUnsupported)
	}
	if len(args) > 0 && args[0] == "scan" {
		return smbusScan(r, args[1:])
	}
	if len(args) < 4 || args[0] != "read" {
		return fmt.Errorf("usage: nosaic platform smbus read <accel> <bus> <addr> <reg> [count]\n" +
			"         nosaic platform smbus scan [accel] [bus]\n" +
			"  addr and reg are hex; count defaults to 1\n" +
			"  e.g. smbus read 1 7 0x58 0x00 8")
	}
	num := func(s string) (int, error) {
		return func() (int, error) {
			var v int64
			var err error
			if strings.HasPrefix(s, "0x") || strings.HasPrefix(s, "0X") {
				v, err = strconv.ParseInt(s[2:], 16, 32)
			} else {
				v, err = strconv.ParseInt(s, 10, 32)
			}
			return int(v), err
		}()
	}
	accel, err := num(args[1])
	if err != nil {
		return fmt.Errorf("accelerator %q: %w", args[1], err)
	}
	bus, err := num(args[2])
	if err != nil {
		return fmt.Errorf("bus %q: %w", args[2], err)
	}
	addr, err := num(args[3])
	if err != nil {
		return fmt.Errorf("address %q: %w", args[3], err)
	}
	reg := 0
	if len(args) > 4 {
		if reg, err = num(args[4]); err != nil {
			return fmt.Errorf("register %q: %w", args[4], err)
		}
	}
	count := 1
	if len(args) > 5 {
		if count, err = num(args[5]); err != nil {
			return fmt.Errorf("count %q: %w", args[5], err)
		}
	}

	for i := 0; i < count; i++ {
		v, err := r.SMBusReadReg(accel, bus, addr, reg+i)
		if err != nil {
			// Reported per register rather than aborting: on a bus where the
			// question is whether anything answers at all, which registers
			// failed is the answer.
			fmt.Printf("accel %d bus %d %#02x reg %#02x: %v\n", accel, bus, addr, reg+i, err)
			continue
		}
		fmt.Printf("accel %d bus %d %#02x reg %#02x = %#02x\n", accel, bus, addr, reg+i, v)
	}
	return nil
}
