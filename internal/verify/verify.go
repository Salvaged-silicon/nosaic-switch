/* SPDX-License-Identifier: Apache-2.0 */

// Package verify compares what Linux believes is configured against what the
// switch chip holds, read back from the chip. Both the CLI (`nosaic verify`)
// and the management API (`SystemService.Verify*`) share this logic so they
// always report identical verdicts.
package verify

import (
	"bufio"
	"encoding/binary"
	"fmt"
	"net"
	"os"
	"strconv"
	"strings"

	nosdclient "github.com/salvaged-silicon/nosaic-switch/internal/nosd/client"
)

// STPName formats BCM_STG_STP_* state codes as reported by the ASIC.
func STPName(s int) string {
	switch s {
	case 0:
		return "disable"
	case 1:
		return "block"
	case 2:
		return "listen"
	case 3:
		return "learn"
	case 4:
		return "forward"
	}
	return "?"
}

// LinuxPort is the kernel's view of one front-panel netdev.
type LinuxPort struct {
	Present bool
	Up      bool
	MTU     int
	Addr    string
}

// LinuxState inspects the live Linux interface named name.
func LinuxState(name string) LinuxPort {
	ifi, err := net.InterfaceByName(name)
	if err != nil {
		return LinuxPort{}
	}
	lp := LinuxPort{Present: true, Up: ifi.Flags&net.FlagUp != 0, MTU: ifi.MTU}
	if addrs, err := ifi.Addrs(); err == nil {
		for _, a := range addrs {
			if n, ok := a.(*net.IPNet); ok && n.IP.To4() != nil {
				ones, _ := n.Mask.Size()
				lp.Addr = fmt.Sprintf("%s/%d", n.IP, ones)
				break
			}
		}
	}
	return lp
}

// PortCheck is the comparison result for one front-panel port.
type PortCheck struct {
	Port    nosdclient.ASICPort
	Linux   LinuxPort
	Verdict string
	Info    bool
	Problem bool
}

// CheckPorts evaluates Linux state against ASIC port state for every port in
// ps. If linuxFn is nil, LinuxState is used.
func CheckPorts(ps []nosdclient.ASICPort, linuxFn func(string) LinuxPort) ([]PortCheck, int) {
	if linuxFn == nil {
		linuxFn = LinuxState
	}
	out := make([]PortCheck, 0, len(ps))
	bad := 0
	for _, p := range ps {
		ls := linuxFn(p.Name)
		verdict, info := "", false
		blocked := p.STP >= 0 && p.STP != 4
		switch {
		case !ls.Present:
			verdict = "NO LINUX INTERFACE"
		case p.Enabled == 0:
			verdict = "PORT DISABLED IN THE CHIP"
		case p.LAG != "":
			verdict, info = "member of "+p.LAG, true
			if blocked {
				verdict += ", blocked by spanning tree"
			}
		case p.Switched != 0 && blocked:
			verdict, info = fmt.Sprintf("switched, vlan %d; blocked by spanning tree", p.PVID), true
		case p.Switched != 0:
			verdict, info = fmt.Sprintf("switched, vlan %d", p.PVID), true
		case p.CPUMember == 0:
			verdict = fmt.Sprintf("CPU NOT IN VLAN %d - nothing can reach Linux", p.PVID)
		case p.WantVLAN != 0 && p.PVID != p.WantVLAN:
			verdict = fmt.Sprintf("VLAN MISMATCH - chip has %d, daemon asked for %d", p.PVID, p.WantVLAN)
		case blocked:
			verdict = fmt.Sprintf("NOT FORWARDING - stp is %s in vlan %d", STPName(p.STP), p.PVID)
		case p.Link == 0 && ls.Up:
			verdict = "link down - cable or far end"
		case p.FrameMax > 0 && ls.MTU > 0 && p.FrameMax < ls.MTU:
			verdict = fmt.Sprintf("MTU %d exceeds what the chip will carry (%d)", ls.MTU, p.FrameMax)
		}
		problem := verdict != "" && !info && !strings.HasPrefix(verdict, "link down")
		if problem {
			bad++
		}
		out = append(out, PortCheck{
			Port:    p,
			Linux:   ls,
			Verdict: verdict,
			Info:    info,
			Problem: problem,
		})
	}
	return out, bad
}

// ProcHex decodes one hex IPv4 word from /proc/net/route using the host's
// native byte order (matching how the kernel prints it on both little-endian
// and big-endian architectures).
func ProcHex(h string) uint32 {
	v, _ := strconv.ParseUint(h, 16, 32)
	var b [4]byte
	binary.NativeEndian.PutUint32(b[:], uint32(v))
	return binary.BigEndian.Uint32(b[:])
}

// RouteCheck is the comparison result for one IPv4 prefix.
type RouteCheck struct {
	Prefix    string
	Via       string
	InLinux   bool
	InASIC    bool
	ECMP      bool
	Attached  bool
	ASICState string
	Verdict   string
	Missing   bool
	OnlyASIC  bool
}

type rtRow struct {
	prefix, via                     string
	inLinux, inASIC, ecmp, attached bool
}

func readLinuxRoutes(procPath string, rows map[string]*rtRow, order *[]string) error {
	if procPath == "" {
		procPath = "/proc/net/route"
	}
	f, err := os.Open(procPath)
	if err != nil {
		return err
	}
	defer f.Close()
	sc := bufio.NewScanner(f)
	sc.Scan() // header
	for sc.Scan() {
		fs := strings.Fields(sc.Text())
		if len(fs) < 8 {
			continue
		}
		d, g, m := ProcHex(fs[1]), ProcHex(fs[2]), ProcHex(fs[7])
		bits := 0
		for m&0x80000000 != 0 {
			bits++
			m <<= 1
		}
		p := fmt.Sprintf("%d.%d.%d.%d/%d", d>>24, d>>16&0xff, d>>8&0xff, d&0xff, bits)
		r := rows[p]
		if r == nil {
			r = &rtRow{prefix: p}
			rows[p] = r
			*order = append(*order, p)
		}
		r.inLinux = true
		if g == 0 {
			r.attached = true
		}
		if r.via == "" {
			r.via = fs[0]
		}
	}
	return sc.Err()
}

// RouteSummary aggregates CheckRoutes results.
type RouteSummary struct {
	Checks   []RouteCheck
	Missing  int
	OnlyASIC int
	Attached int
}

// CheckRoutes compares /proc/net/route (or procPath when non-empty) against
// the ASIC routes read back from nosd.
func CheckRoutes(chip []nosdclient.ASICRoute, procPath string) (RouteSummary, error) {
	rows := map[string]*rtRow{}
	var order []string
	if err := readLinuxRoutes(procPath, rows, &order); err != nil {
		return RouteSummary{}, err
	}
	for _, r := range chip {
		row := rows[r.Prefix]
		if row == nil {
			row = &rtRow{prefix: r.Prefix}
			rows[r.Prefix] = row
			order = append(order, r.Prefix)
		}
		row.inASIC = true
		row.ecmp = r.ECMP != 0
	}

	var sum RouteSummary
	sum.Checks = make([]RouteCheck, 0, len(order))
	for _, p := range order {
		r := rows[p]
		verdict := ""
		missing, onlyASIC := false, false
		switch {
		case r.inLinux && !r.inASIC && r.attached:
			verdict = "directly attached - covered by host entries"
			sum.Attached++
		case r.inLinux && !r.inASIC:
			verdict = "NOT IN HARDWARE - forwarded by the CPU, if at all"
			sum.Missing++
			missing = true
		case !r.inLinux && r.inASIC:
			verdict = "in the chip only - stale, or not yet withdrawn"
			sum.OnlyASIC++
			onlyASIC = true
		}
		via := "-"
		if r.inLinux {
			via = r.via
		}
		asic := "MISSING"
		switch {
		case r.inASIC && r.ecmp:
			asic = "present ecmp"
		case r.inASIC:
			asic = "present"
		case r.attached:
			asic = "-"
		}
		sum.Checks = append(sum.Checks, RouteCheck{
			Prefix:    p,
			Via:       via,
			InLinux:   r.inLinux,
			InASIC:    r.inASIC,
			ECMP:      r.ecmp,
			Attached:  r.attached,
			ASICState: asic,
			Verdict:   verdict,
			Missing:   missing,
			OnlyASIC:  onlyASIC,
		})
	}
	return sum, nil
}
