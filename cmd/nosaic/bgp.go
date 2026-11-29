/* SPDX-License-Identifier: Apache-2.0 */

package main

import (
	"fmt"
	"net/netip"
	"strconv"
	"strings"
	"text/tabwriter"

	"github.com/salvaged-silicon/nosaic-switch/internal/frr"
)

// detectLocalASN queries FRR's running BGP summary or running-config for the
// configured default-VRF BGP AS number.
func detectLocalASN() (uint32, error) {
	if out, err := frr.Exec("show bgp summary json"); err == nil {
		if sum, err := frr.ParseBGPSummary([]byte(out)); err == nil && sum.LocalAS > 0 {
			return sum.LocalAS, nil
		}
	}
	if out, err := frr.RunningConfig(); err == nil {
		for _, line := range strings.Split(out, "\n") {
			fields := strings.Fields(line)
			if len(fields) == 3 && fields[0] == "router" && fields[1] == "bgp" {
				if n, err := strconv.ParseUint(fields[2], 10, 32); err == nil && n > 0 {
					return uint32(n), nil
				}
			}
		}
	}
	return 0, fmt.Errorf("no local BGP ASN configured; run `nosaic bgp asn <asn>` first")
}

func bgpCmd(args []string) error {
	usage := fmt.Errorf("usage:\n" +
		"  nosaic bgp asn <asn> [router-id <ipv4>]\n" +
		"  nosaic bgp neighbor <ip|iface> remote-as <asn|external|internal> [update-source <ip|iface>] [ebgp-multihop <n>] [bfd]\n" +
		"  nosaic bgp neighbor <ip|iface> evpn on|off\n" +
		"  nosaic bgp neighbor <ip|iface> del\n" +
		"  nosaic bgp evpn advertise-all-vni on|off\n" +
		"  nosaic bgp vrf <vrf> vni <vni>\n" +
		"  nosaic bgp vrf <vrf> advertise ipv4|ipv6 unicast on|off\n" +
		"  nosaic bgp vrf <vrf> redistribute connected|static on|off\n" +
		"  nosaic bgp clear [*|<neighbor>]")
	if len(args) < 1 {
		return usage
	}
	if !frr.Available() {
		return fmt.Errorf("vtysh not found; FRR is not installed")
	}

	switch args[0] {
	case "asn":
		if len(args) != 2 && len(args) != 4 {
			return usage
		}
		asn, err := strconv.ParseUint(args[1], 10, 32)
		if err != nil || asn == 0 {
			return fmt.Errorf("invalid BGP ASN %q", args[1])
		}
		lines := []string{
			fmt.Sprintf("router bgp %d", asn),
			"no bgp ebgp-requires-policy",
		}
		if len(args) == 4 {
			if args[2] != "router-id" {
				return usage
			}
			addr, err := netip.ParseAddr(args[3])
			if err != nil || !addr.Is4() {
				return fmt.Errorf("router-id %q is not an IPv4 address", args[3])
			}
			lines = append(lines, fmt.Sprintf("bgp router-id %s", addr.String()))
		}
		return frr.Configure(lines...)

	case "neighbor":
		if len(args) < 3 {
			return usage
		}
		asn, err := detectLocalASN()
		if err != nil {
			return err
		}
		peer := args[1]
		switch args[2] {
		case "del":
			if len(args) != 3 {
				return usage
			}
			return frr.Configure(
				fmt.Sprintf("router bgp %d", asn),
				fmt.Sprintf("no neighbor %s", peer),
			)
		case "evpn":
			if len(args) != 4 || (args[3] != "on" && args[3] != "off") {
				return usage
			}
			if args[3] == "on" {
				return frr.Configure(
					"route-map NOSAIC-ALLOW-ALL permit 10",
					"exit",
					fmt.Sprintf("router bgp %d", asn),
					"address-family l2vpn evpn",
					fmt.Sprintf("neighbor %s activate", peer),
					fmt.Sprintf("neighbor %s route-map NOSAIC-ALLOW-ALL in", peer),
					fmt.Sprintf("neighbor %s route-map NOSAIC-ALLOW-ALL out", peer),
					"advertise-all-vni",
					"autort rfc8365-compatible",
					"exit-address-family",
				)
			}
			return frr.Configure(
				fmt.Sprintf("router bgp %d", asn),
				"address-family l2vpn evpn",
				fmt.Sprintf("no neighbor %s activate", peer),
				"exit-address-family",
			)
		case "remote-as":
			if len(args) < 4 {
				return usage
			}
			lines := []string{
				fmt.Sprintf("router bgp %d", asn),
				fmt.Sprintf("neighbor %s remote-as %s", peer, args[3]),
			}
			for i := 4; i < len(args); i++ {
				switch args[i] {
				case "update-source":
					if i+1 >= len(args) {
						return usage
					}
					i++
					lines = append(lines, fmt.Sprintf("neighbor %s update-source %s", peer, args[i]))
				case "ebgp-multihop":
					if i+1 >= len(args) {
						return usage
					}
					i++
					hops, err := strconv.Atoi(args[i])
					if err != nil || hops < 1 || hops > 255 {
						return fmt.Errorf("invalid ebgp-multihop %q", args[i])
					}
					lines = append(lines, fmt.Sprintf("neighbor %s ebgp-multihop %d", peer, hops))
				case "bfd":
					lines = append(lines, fmt.Sprintf("neighbor %s bfd", peer))
				default:
					return usage
				}
			}
			return frr.Configure(lines...)
		default:
			return usage
		}

	case "evpn":
		if len(args) != 3 || args[1] != "advertise-all-vni" || (args[2] != "on" && args[2] != "off") {
			return usage
		}
		asn, err := detectLocalASN()
		if err != nil {
			return err
		}
		cmd := "advertise-all-vni"
		if args[2] == "off" {
			cmd = "no advertise-all-vni"
		}
		return frr.Configure(
			fmt.Sprintf("router bgp %d", asn),
			"address-family l2vpn evpn",
			cmd,
			"exit-address-family",
		)

	case "vrf":
		if len(args) < 4 {
			return usage
		}
		vrfName := args[1]
		switch args[2] {
		case "vni":
			if len(args) != 4 {
				return usage
			}
			vni, err := parseVNI(args[3])
			if err != nil {
				return err
			}
			return frr.Configure(
				fmt.Sprintf("vrf %s", vrfName),
				fmt.Sprintf("vni %d", vni),
				"exit-vrf",
			)
		case "advertise":
			if len(args) != 6 || (args[3] != "ipv4" && args[3] != "ipv6") ||
				args[4] != "unicast" || (args[5] != "on" && args[5] != "off") {
				return usage
			}
			asn, err := detectLocalASN()
			if err != nil {
				return err
			}
			cmd := fmt.Sprintf("advertise %s unicast", args[3])
			if args[5] == "off" {
				cmd = "no " + cmd
			}
			return frr.Configure(
				fmt.Sprintf("router bgp %d vrf %s", asn, vrfName),
				"address-family l2vpn evpn",
				cmd,
				"exit-address-family",
			)
		case "redistribute":
			if len(args) != 5 || (args[3] != "connected" && args[3] != "static") ||
				(args[4] != "on" && args[4] != "off") {
				return usage
			}
			asn, err := detectLocalASN()
			if err != nil {
				return err
			}
			cmd := fmt.Sprintf("redistribute %s", args[3])
			if args[4] == "off" {
				cmd = "no " + cmd
			}
			return frr.Configure(
				fmt.Sprintf("router bgp %d vrf %s", asn, vrfName),
				"address-family ipv4 unicast",
				cmd,
				"exit-address-family",
			)
		default:
			return usage
		}

	case "clear":
		target := "*"
		if len(args) == 2 {
			target = args[1]
		} else if len(args) > 2 {
			return usage
		}
		_, err := frr.Exec(fmt.Sprintf("clear bgp %s", target))
		return err

	default:
		return usage
	}
}

func bfdCmd(args []string) error {
	usage := fmt.Errorf("usage:\n" +
		"  nosaic bfd profile <name> rx <ms> tx <ms> mult <n>\n" +
		"  nosaic bfd peer <ip> [iface <if>] [profile <name>]\n" +
		"  nosaic bfd peer <ip> del")
	if len(args) < 2 {
		return usage
	}
	if !frr.Available() {
		return fmt.Errorf("vtysh not found; FRR is not installed")
	}

	switch args[0] {
	case "profile":
		if len(args) != 8 || args[2] != "rx" || args[4] != "tx" || args[6] != "mult" {
			return usage
		}
		rx, err1 := strconv.Atoi(args[3])
		tx, err2 := strconv.Atoi(args[5])
		mult, err3 := strconv.Atoi(args[7])
		if err1 != nil || err2 != nil || err3 != nil || rx < 10 || tx < 10 || mult < 1 {
			return fmt.Errorf("invalid BFD timers (rx=%s tx=%s mult=%s)", args[3], args[5], args[7])
		}
		return frr.Configure(
			"bfd",
			fmt.Sprintf("profile %s", args[1]),
			fmt.Sprintf("receive-interval %d", rx),
			fmt.Sprintf("transmit-interval %d", tx),
			fmt.Sprintf("detect-multiplier %d", mult),
			"exit",
			"exit",
		)

	case "peer":
		addr, err := netip.ParseAddr(args[1])
		if err != nil {
			return fmt.Errorf("peer %q is not a valid IP address", args[1])
		}
		if len(args) == 3 && args[2] == "del" {
			return frr.Configure(
				"bfd",
				fmt.Sprintf("no peer %s", addr.String()),
				"exit",
			)
		}
		peerLine := fmt.Sprintf("peer %s", addr.String())
		var profile string
		for i := 2; i < len(args); i++ {
			switch args[i] {
			case "iface":
				if i+1 >= len(args) {
					return usage
				}
				i++
				peerLine += " interface " + args[i]
			case "profile":
				if i+1 >= len(args) {
					return usage
				}
				i++
				profile = args[i]
			default:
				return usage
			}
		}
		lines := []string{"bfd", peerLine}
		if profile != "" {
			lines = append(lines, fmt.Sprintf("profile %s", profile))
		}
		lines = append(lines, "exit", "exit")
		return frr.Configure(lines...)

	default:
		return usage
	}
}

func showBGPCmd(w *tabwriter.Writer, rest []string) error {
	if !frr.Available() {
		return fmt.Errorf("vtysh not found; FRR is not installed")
	}
	sub := "summary"
	if len(rest) > 0 {
		sub = rest[0]
	}
	switch sub {
	case "summary", "evpn":
		cmd := "show bgp l2vpn evpn summary json"
		if sub == "summary" {
			// Prefer EVPN summary if present, fall back to IPv4 unicast.
			out, err := frr.Exec("show bgp l2vpn evpn summary json")
			if err == nil {
				if sum, perr := frr.ParseBGPSummary([]byte(out)); perr == nil && (sum.LocalAS > 0 || len(sum.Peers) > 0) {
					return renderBGPSummary(w, "l2vpn evpn", sum)
				}
			}
			cmd = "show bgp summary json"
		}
		out, err := frr.Exec(cmd)
		if err != nil {
			return err
		}
		sum, err := frr.ParseBGPSummary([]byte(out))
		if err != nil {
			return err
		}
		return renderBGPSummary(w, sub, sum)
	default:
		return fmt.Errorf("usage: nosaic show bgp [summary|evpn]")
	}
}

func renderBGPSummary(w *tabwriter.Writer, af string, sum *frr.BGPSummary) error {
	if sum.LocalAS == 0 && len(sum.Peers) == 0 {
		fmt.Fprintln(w, "BGP not configured")
		return nil
	}
	fmt.Fprintf(w, "router-id\t%s\n", sum.RouterID)
	fmt.Fprintf(w, "local-as\t%d\n", sum.LocalAS)
	fmt.Fprintf(w, "family\t%s\n", af)
	if len(sum.Peers) == 0 {
		fmt.Fprintln(w, "no BGP neighbors")
		return nil
	}
	fmt.Fprintln(w)
	fmt.Fprintln(w, "NEIGHBOR\tAS\tSTATE\tUP/DOWN\tPFX-RCD\tPFX-SNT")
	for _, p := range sum.Peers {
		up := p.UpDown
		if up == "" {
			up = "never"
		}
		fmt.Fprintf(w, "%s\t%d\t%s\t%s\t%d\t%d\n",
			p.Neighbor, p.RemoteAS, p.State, up, p.PfxRcd, p.PfxSnt)
	}
	return nil
}

func showEVPNCmd(w *tabwriter.Writer) error {
	if !frr.Available() {
		return fmt.Errorf("vtysh not found; FRR is not installed")
	}
	out, err := frr.Exec("show evpn vni json")
	if err != nil {
		return err
	}
	vnis, err := frr.ParseEVPNVNIs([]byte(out))
	if err != nil {
		return err
	}
	if len(vnis) == 0 {
		fmt.Fprintln(w, "no EVPN VNIs")
		return nil
	}
	fmt.Fprintln(w, "VNI\tTYPE\tIFACE\tVRF\tMACS\tARPS\tREMOTE-VTEPS")
	for _, v := range vnis {
		vrf := v.TenantVRF
		if vrf == "" {
			vrf = "-"
		}
		fmt.Fprintf(w, "%d\t%s\t%s\t%s\t%d\t%d\t%s\n",
			v.VNI, v.Type, v.VXLANIf, vrf, v.NumMACs, v.NumARPs, v.NumRemoteVT)
	}
	return nil
}

func showBFDCmd(w *tabwriter.Writer) error {
	if !frr.Available() {
		return fmt.Errorf("vtysh not found; FRR is not installed")
	}
	out, err := frr.Exec("show bfd peers json")
	if err != nil {
		return err
	}
	peers, err := frr.ParseBFDPeers([]byte(out))
	if err != nil {
		return err
	}
	if len(peers) == 0 {
		fmt.Fprintln(w, "no BFD peers")
		return nil
	}
	fmt.Fprintln(w, "PEER\tIFACE\tVRF\tSTATUS\tRX(ms)\tTX(ms)\tMULT")
	for _, p := range peers {
		iface := p.Interface
		if iface == "" {
			iface = "-"
		}
		fmt.Fprintf(w, "%s\t%s\t%s\t%s\t%d\t%d\t%d\n",
			p.Peer, iface, p.VRF, p.Status, p.RX, p.TX, p.Mult)
	}
	return nil
}
