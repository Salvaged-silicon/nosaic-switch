package main

import (
	"fmt"
	"os"
	"text/tabwriter"

	"github.com/salvaged-silicon/nosaic-switch/internal/controller"
	"github.com/salvaged-silicon/nosaic-switch/internal/frr"
	nosdclient "github.com/salvaged-silicon/nosaic-switch/internal/nosd/client"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
	"github.com/salvaged-silicon/nosaic-switch/internal/verify"
)

// verify ports and verify routes: what Linux believes, set against what the
// chip holds, read back from the chip. The same comparison and the same
// verdicts as the C CLI's cli/asic.c, so the answer does not depend on which
// switch it is asked on.

func procHex(h string) uint32 { return verify.ProcHex(h) }

func verifyPorts(c *nosdclient.Client) error {
	ps, err := c.ASICPorts()
	if err != nil {
		return err
	}
	checks, bad := verify.CheckPorts(ps, nil)
	fmt.Printf("%-7s %-30s %-42s %s\n", "port", "linux", "asic", "")
	for _, ch := range checks {
		p := ch.Port
		ls := ch.Linux
		state := "down"
		switch {
		case !ls.Present:
			state = "ABS"
		case ls.Up:
			state = "up"
		}
		addr := ls.Addr
		if addr == "" {
			addr = "-"
		}
		lin := fmt.Sprintf("%-4s mtu%-5d %-18s", state, ls.MTU, addr)
		link := map[int]string{1: "up", 0: "DOWN"}[p.Link]
		if link == "" {
			link = "?"
		}
		cpu := map[int]string{1: "yes", 0: "NO"}[p.CPUMember]
		if cpu == "" {
			cpu = "?"
		}
		asic := fmt.Sprintf("link=%-4s vlan=%-5d stp=%-7s cpu=%-3s", link, p.PVID, verify.STPName(p.STP), cpu)
		fmt.Printf("%-7s %-30s %-42s %s\n", p.Name, lin, asic, ch.Verdict)
	}
	fmt.Printf("\n%d port(s). \"linux\" is what the kernel has; \"asic\" is read back from the chip.\n", len(ps))
	if bad > 0 {
		return fmt.Errorf("%d disagree in a way that stops traffic", bad)
	}
	return nil
}

func verifyRoutes(c *nosdclient.Client) error {
	chip, partial, err := c.ASICRoutes()
	if err != nil {
		return err
	}
	sum, err := verify.CheckRoutes(chip, "")
	if err != nil {
		return err
	}

	fmt.Printf("%-22s %-18s %-14s %s\n", "prefix", "linux", "asic", "")
	for _, r := range sum.Checks {
		fmt.Printf("%-22s %-18s %-14s %s\n", r.Prefix, r.Via, r.ASICState, r.Verdict)
	}
	fmt.Printf("\n%d prefix(es). \"linux\" is the kernel's routing table; \"asic\" is read back from the chip's own forwarding table.\n", len(sum.Checks))
	if sum.Attached > 0 {
		fmt.Printf("%d directly attached prefix(es), which the chip covers with host entries rather than routes.\n", sum.Attached)
	}
	if sum.OnlyASIC > 0 {
		fmt.Printf("%d route(s) the chip has and the kernel does not.\n", sum.OnlyASIC)
	}
	if partial {
		fmt.Println("The chip's table was only partly readable, so absences here are not conclusive.")
	}
	fmt.Println("IPv6 and per-nexthop detail are not compared: /proc/net/route carries neither.")
	if sum.Missing > 0 {
		return fmt.Errorf("%d route(s) the kernel has and the chip does not, and should", sum.Missing)
	}
	return nil
}

// verifyState cross-checks Desired state (from nosaicd's StateDB or saved
// network.conf) against hardware ASIC state (nosd) and FRR EVPN state.
func verifyState(c *nosdclient.Client) error {
	var netText string
	if _, err := os.Stat(controlSocketPath()); err == nil {
		if b, err := controller.Dial(controlSocketPath()).Running(); err == nil && b.NetworkConf != "" {
			netText = b.NetworkConf
		}
	}
	if netText == "" {
		if b, err := os.ReadFile(savedNetworkConfPath()); err == nil {
			netText = string(b)
		} else if b, err := os.ReadFile("/etc/nosaic/network.conf"); err == nil {
			netText = string(b)
		}
	}
	desired, _ := controller.ParseNetworkConf(netText)

	vlans, err := c.VLANs()
	if err != nil {
		return fmt.Errorf("reading VLANs from nosd: %w", err)
	}
	var vxlanCfg *switchapi.VXLANConfig
	if vx, verr := c.VXLAN(); verr == nil {
		vxlanCfg = &vx
	}
	var frrVNIs []frr.EVPNVNI
	if frr.Available() {
		if out, ferr := frr.Exec("show evpn vni json"); ferr == nil {
			if parsed, perr := frr.ParseEVPNVNIs([]byte(out)); perr == nil {
				frrVNIs = parsed
			}
		}
	}

	drifts := controller.VerifyDrift(desired, vlans, vxlanCfg, frrVNIs)
	if len(drifts) == 0 {
		fmt.Println("state verified clean (desired <-> asic <-> frr)")
		return nil
	}
	w := tabwriter.NewWriter(os.Stdout, 0, 0, 2, ' ', 0)
	fmt.Fprintln(w, "PLANE\tOBJECT\tEXPECTED\tACTUAL")
	for _, d := range drifts {
		fmt.Fprintf(w, "%s\t%s\t%s\t%s\n", d.Plane, d.Object, d.Expected, d.Actual)
	}
	w.Flush()
	return fmt.Errorf("%d drift(s) between desired state and switch planes", len(drifts))
}
