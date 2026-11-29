// Command fm6000i2c is a bring-up probe for the FM6000 on the 7150S-52 that
// reaches the chip through its management I2C slave (SCD accelerator 0, bus
// 2, address 0x40) instead of the SCD's local-bus window.
//
// It exists to answer one question: does the PCIe target path (BAR0 memory
// reads) work when the chip is brought to PCIe without ever being touched
// over the local bus? See docs/hardware.md and the 7150S BAR0 notes.
//
//	fm6000i2c rd <word>            read one register over I2C
//	fm6000i2c wr <word> <val>      write one register over I2C
//	fm6000i2c bringup [-pulse]     SPI-boot wait, PCIe bring-up, BAR0 probe
//
// Bring-up arms the SCD watchdog (power-cycle, 60 s) before the first BAR0
// access, so a host hang recovers by itself.
package main

import (
	"encoding/binary"
	"flag"
	"fmt"
	"os"
	"strconv"
	"strings"
	"syscall"
	"time"
	"unsafe"

	"github.com/salvaged-silicon/nosaic-switch/internal/platformhal/scdsmbus"
)

const (
	scdSlot  = "0000:04:00.0"
	asicSlot = "0000:02:00.0"
	rootPort = "0000:00:04.0"

	accel, bus, slave = 0, 2, 0x40

	wdReg = 0x0120
)

type bar struct{ b []byte }

func (r *bar) Read32(off int) uint32 {
	return *(*uint32)(unsafe.Pointer(&r.b[off]))
}
func (r *bar) Write32(off int, v uint32) {
	*(*uint32)(unsafe.Pointer(&r.b[off])) = v
}
func (r *bar) Len() int { return len(r.b) }

func mapFile(path string, off int64, size int) []byte {
	f, err := os.OpenFile(path, os.O_RDWR|os.O_SYNC, 0)
	if err != nil {
		die("open %s: %v", path, err)
	}
	b, err := syscall.Mmap(int(f.Fd()), off, size, syscall.PROT_READ|syscall.PROT_WRITE, syscall.MAP_SHARED)
	if err != nil {
		die("mmap %s: %v", path, err)
	}
	return b
}

var (
	scd *bar
	smb *scdsmbus.Master
)

func die(f string, a ...any) {
	fmt.Fprintf(os.Stderr, "fm6000i2c: "+f+"\n", a...)
	os.Exit(1)
}

func logf(f string, a ...any) {
	s := fmt.Sprintf(f, a...)
	fmt.Println(s)
	if k, err := os.OpenFile("/dev/kmsg", os.O_WRONLY, 0); err == nil {
		k.WriteString("fm6000i2c: " + s + "\n")
		k.Close()
	}
}

func i2cRd(a uint32) (uint32, error) {
	out, err := smb.Xfer(accel, bus, slave, []scdsmbus.Msg{
		{Data: []byte{byte(a >> 16), byte(a >> 8), byte(a)}},
		{Read: true, Len: 4},
	})
	if err != nil {
		return 0xffffffff, err
	}
	return binary.BigEndian.Uint32(out), nil
}

func i2cWr(a, v uint32) error {
	_, err := smb.Xfer(accel, bus, slave, []scdsmbus.Msg{
		{Data: []byte{byte(a >> 16), byte(a >> 8), byte(a), byte(v >> 24), byte(v >> 16), byte(v >> 8), byte(v)}},
	})
	return err
}

func rd(a uint32) uint32 {
	v, err := i2cRd(a)
	if err != nil {
		logf("  rd 0x%05x: %v", a, err)
	}
	return v
}

func wr(a, v uint32) {
	if err := i2cWr(a, v); err != nil {
		logf("  wr 0x%05x <= 0x%08x: %v", a, v, err)
	}
}

func ms(n int) { time.Sleep(time.Duration(n) * time.Millisecond) }

// --- PCI config space through sysfs ---------------------------------------

func cfgPath(slot string) string { return "/sys/bus/pci/devices/" + slot + "/config" }

func cfgRd(slot string, off int64, n int) (uint32, error) {
	f, err := os.Open(cfgPath(slot))
	if err != nil {
		return 0, err
	}
	defer f.Close()
	b := make([]byte, 4)
	if _, err := f.ReadAt(b[:n], off); err != nil {
		return 0, err
	}
	return binary.LittleEndian.Uint32(b), nil
}

func cfgWr(slot string, off int64, n int, v uint32) error {
	f, err := os.OpenFile(cfgPath(slot), os.O_WRONLY, 0)
	if err != nil {
		return err
	}
	defer f.Close()
	b := make([]byte, 4)
	binary.LittleEndian.PutUint32(b, v)
	_, err = f.WriteAt(b[:n], off)
	return err
}

// pcieCap finds the PCI Express capability.
func pcieCap(slot string) int64 {
	p, err := cfgRd(slot, 0x34, 1)
	if err != nil {
		return 0
	}
	for i := 0; p != 0 && i < 48; i++ {
		id, _ := cfgRd(slot, int64(p), 1)
		if id&0xff == 0x10 {
			return int64(p)
		}
		nx, _ := cfgRd(slot, int64(p)+1, 1)
		p = nx & 0xff
	}
	return 0
}

func linkSta() (uint32, bool) {
	c := pcieCap(rootPort)
	if c == 0 {
		return 0, false
	}
	v, _ := cfgRd(rootPort, c+0x12, 2)
	return v & 0xffff, v&0x2000 != 0
}

// --- watchdog --------------------------------------------------------------

func wdArm(s int) {
	hi := scd.Read32(wdReg) & (0x1fff << 16)
	scd.Write32(wdReg, 1<<31|2<<29|hi|uint32(s*100))
	logf("watchdog armed: 0x%08x (%d s, power-cycle)", scd.Read32(wdReg), s)
}
func wdPet()    { scd.Write32(wdReg, scd.Read32(wdReg)) }
func wdDisarm() { scd.Write32(wdReg, scd.Read32(wdReg)&^uint32(1<<31)); logf("watchdog disarmed") }

// --- bring-up --------------------------------------------------------------

func state(tag string) {
	logf("%s: PIN_STRAP=0x%08x SOFT_RESET=0x%08x BOOT_CTRL=0x%08x FATAL_COUNT=0x%08x",
		tag, rd(0x1C021), rd(0x00009), rd(0x1C022), rd(0x00008))
}

// pcie is the PCIe bring-up the SPI-booted chip needs: normal operating mode,
// then the PCIe SerDes and core. EdgeNOS fm6000_i2c_bringup.c pcie(), with
// SOFT_RESET written absolutely (0x17 then 0x16: JSS and PCIe out, MSB, FIBM
// and EPL left held), exactly as there.
func pcie() {
	wr(0x1C03A, 0x88800000)
	ms(1)
	wr(0x1C03A, 0x88008000)
	ms(1)
	wr(0x1C03A, 0x80000040)
	wr(0x1C03B, 0xFFFFFFFF)
	wr(0x1C045, 0x3)
	ms(2)
	wr(0x00009, 0x17)
	wr(0x0F000, 0x0)
	ms(1)
	wr(0x00004, 0x1)
	wr(0x00009, 0x16)
	wr(0x0F002, 0x4)
	wr(0x0F001, 0x0)
	wr(0x0F001, 0x121FE0A)
	wr(0x01400, 0x0)
	wr(0x01002, 0x2000000)
	wr(0x01418, 0x35)
	wr(0x0140C, 0xFFFFFFFF)
	wr(0x0140D, 0xFFFFFFFF)
	wr(0x01435, 0xF121F34)
	wr(0x1C002, 0x3FFF)
	wr(0x0141D, 0x1C01F)
}

func pulse() {
	logf("reset 0x4000 before pulse: 0x%08x", scd.Read32(0x4000))
	scd.Write32(0x4000, 0x106)
	ms(10)
	scd.Write32(0x4010, 0x106)
	logf("reset 0x4000 after pulse: 0x%08x", scd.Read32(0x4000))
}

// restoreEndpoint puts BAR0 and COMMAND back after the chip's reset cleared
// its config space, from the resource the kernel assigned at enumeration.
func restoreEndpoint() (uint64, bool) {
	f, err := os.ReadFile("/sys/bus/pci/devices/" + asicSlot + "/resource")
	if err != nil {
		return 0, false
	}
	var start, end, flags uint64
	fmt.Sscanf(string(f), "0x%x 0x%x 0x%x", &start, &end, &flags)
	if start == 0 {
		return 0, false
	}
	id, _ := cfgRd(asicSlot, 0, 4)
	b0, _ := cfgRd(asicSlot, 0x10, 4)
	cmd, _ := cfgRd(asicSlot, 0x04, 2)
	logf("endpoint before restore: id=0x%08x BAR0=0x%08x CMD=0x%04x (kernel resource 0x%x)", id, b0, cmd, start)
	if id == 0xffffffff {
		return start, false
	}
	cfgWr(asicSlot, 0x10, 4, uint32(start)|(b0&0xf))
	cfgWr(asicSlot, 0x14, 4, uint32(start>>32))
	cfgWr(asicSlot, 0x04, 2, (cmd&0xffff)|0x6)
	b0, _ = cfgRd(asicSlot, 0x10, 4)
	cmd, _ = cfgRd(asicSlot, 0x04, 2)
	logf("endpoint after restore: BAR0=0x%08x CMD=0x%04x", b0, cmd&0xffff)
	return start, true
}

func bringup(args []string) {
	fs := flag.NewFlagSet("bringup", flag.ExitOnError)
	doPulse := fs.Bool("pulse", false, "pulse the SCD reset first")
	skipPCIe := fs.Bool("no-pcie", false, "skip the PCIe register writes")
	noBar := fs.Bool("no-bar0", false, "stop before the BAR0 read")
	fs.Parse(args)

	ls, up := linkSta()
	logf("start: root port LnkSta=0x%04x DLLLA=%v", ls, up)
	state("start")
	if *doPulse {
		pulse()
		for i := 0; i < 20; i++ {
			if v, err := i2cRd(0x1C022); err == nil && v&0x20 != 0 {
				logf("EepromLoadDone after %d s", i)
				break
			}
			time.Sleep(time.Second)
		}
		state("after pulse")
	}
	if !*skipPCIe {
		pcie()
		state("after pcie()")
	}
	for i := 0; i < 10; i++ {
		ms(1000)
		ls, up = linkSta()
		if up {
			break
		}
	}
	logf("link: LnkSta=0x%04x DLLLA=%v", ls, up)
	if !up {
		state("no link")
		return
	}
	if _, err := os.Stat("/sys/bus/pci/devices/" + asicSlot); err != nil {
		os.WriteFile("/sys/bus/pci/rescan", []byte("1"), 0o200)
		ms(2000)
	}
	start, ok := restoreEndpoint()
	if !ok {
		logf("endpoint not answering config reads; not touching BAR0")
		return
	}
	state("pre-BAR0 (i2c)")
	if *noBar {
		return
	}
	wdArm(60)
	m := mapFile("/dev/mem", int64(start), 0x80000)
	logf("BAR0 READ PIN_STRAP next (watchdog will power-cycle if this hangs)")
	v := (&bar{m}).Read32(0x1C021 << 2)
	logf("*** BAR0 PIN_STRAP = 0x%08x ***", v)
	wdPet()
	logf("BAR0 SOFT_RESET = 0x%08x BOOT_CTRL = 0x%08x", (&bar{m}).Read32(0x9<<2), (&bar{m}).Read32(0x1C022<<2))
	wdDisarm()
}

func main() {
	if len(os.Args) < 2 {
		die("usage: fm6000i2c rd <word> | wr <word> <val> | bringup [-pulse] [-no-pcie] [-no-bar0]")
	}
	scd = &bar{mapFile("/sys/bus/pci/devices/"+scdSlot+"/resource0", 0, 0x10000)}
	smb = scdsmbus.New(scd)
	num := func(s string) uint32 {
		v, err := strconv.ParseUint(s, 0, 32)
		if err != nil {
			die("bad number %q", s)
		}
		return uint32(v)
	}
	switch os.Args[1] {
	case "rd":
		for _, a := range os.Args[2:] {
			v, err := i2cRd(num(a))
			if err != nil {
				fmt.Printf("0x%05x: %v\n", num(a), err)
				continue
			}
			fmt.Printf("0x%05x = 0x%08x  resp=%x\n", num(a), v, scdsmbus.LastResp)
		}
	case "wr":
		if len(os.Args) != 4 {
			die("wr <word> <val>")
		}
		if err := i2cWr(num(os.Args[2]), num(os.Args[3])); err != nil {
			die("%v", err)
		}
	case "bringup":
		bringup(os.Args[2:])
	case "bar0list":
		// bar0list <file>: read every word address listed (hex, one per
		// line, first field) over BAR0 under the watchdog; print "addr value".
		if len(os.Args) < 3 {
			die("bar0list <file>")
		}
		f, err := os.ReadFile("/sys/bus/pci/devices/" + asicSlot + "/resource")
		if err != nil {
			die("%v", err)
		}
		var start uint64
		fmt.Sscanf(string(f), "0x%x", &start)
		list, err := os.ReadFile(os.Args[2])
		if err != nil {
			die("%v", err)
		}
		wdArm(60)
		m := &bar{mapFile("/dev/mem", int64(start), 0x2000000)}
		for _, line := range strings.Split(string(list), "\n") {
			fs := strings.Fields(line)
			if len(fs) == 0 {
				continue
			}
			w, err := strconv.ParseUint(fs[0], 16, 32)
			if err != nil || (w >= 0x2000 && w < 0x4000) {
				continue // ESCHED reads take the chip off the bus
			}
			fmt.Printf("%05x %08x\n", w, m.Read32(int(w)<<2))
			wdPet()
		}
		wdDisarm()
	case "bar0":
		// bar0 <word> [val]: one BAR0 access under the watchdog.
		if len(os.Args) < 3 {
			die("bar0 <word> [val]")
		}
		f, err := os.ReadFile("/sys/bus/pci/devices/" + asicSlot + "/resource")
		if err != nil {
			die("%v", err)
		}
		var start uint64
		fmt.Sscanf(string(f), "0x%x", &start)
		w := num(os.Args[2])
		wdArm(60)
		m := &bar{mapFile("/dev/mem", int64(start), 0x2000000)}
		if len(os.Args) > 3 {
			m.Write32(int(w)<<2, num(os.Args[3]))
			// Write only: some blocks (ESCHED) take the chip off the bus on
			// a read. Liveness is checked separately on PIN_STRAP.
			logf("BAR0 0x%06x <= 0x%08x; PIN_STRAP=0x%08x", w, num(os.Args[3]), m.Read32(0x1C021<<2))
		} else {
			logf("BAR0 0x%06x = 0x%08x", w, m.Read32(int(w)<<2))
		}
		wdDisarm()
	default:
		die("unknown command %q", os.Args[1])
	}
}
