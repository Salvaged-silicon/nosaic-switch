/* SPDX-License-Identifier: Apache-2.0 */

// Package frr drives FRR's vtysh CLI from Go for BGP, EVPN, BFD, and unified
// frr.conf persistence without requiring Python or mgmtd-only backends.
package frr

import (
	"bytes"
	"encoding/json"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strings"
)

// Available reports whether vtysh is installed on this system.
func Available() bool {
	_, err := exec.LookPath("vtysh")
	return err == nil
}

// Exec runs one or more vtysh commands (`vtysh -c cmd1 -c cmd2 ...`) and
// returns combined stdout/stderr on failure or stdout on success.
func Exec(cmds ...string) (string, error) {
	if len(cmds) == 0 {
		return "", nil
	}
	args := make([]string, 0, len(cmds)*2)
	for _, c := range cmds {
		args = append(args, "-c", c)
	}
	cmd := exec.Command("vtysh", args...)
	var out, errBuf bytes.Buffer
	cmd.Stdout = &out
	cmd.Stderr = &errBuf
	if err := cmd.Run(); err != nil {
		msg := strings.TrimSpace(errBuf.String())
		if msg == "" {
			msg = strings.TrimSpace(out.String())
		}
		if msg != "" {
			return out.String(), fmt.Errorf("vtysh: %s", msg)
		}
		return out.String(), fmt.Errorf("vtysh: %w", err)
	}
	return out.String(), nil
}

// Configure applies configuration lines inside `configure terminal ... end`.
func Configure(lines ...string) error {
	cmds := make([]string, 0, len(lines)+2)
	cmds = append(cmds, "configure terminal")
	cmds = append(cmds, lines...)
	cmds = append(cmds, "end")
	out, err := Exec(cmds...)
	if err != nil {
		return err
	}
	for _, line := range strings.Split(out, "\n") {
		t := strings.TrimSpace(line)
		if strings.HasPrefix(t, "% ") {
			return fmt.Errorf("vtysh: %s", strings.TrimPrefix(t, "% "))
		}
	}
	return nil
}

// RunningConfig returns FRR's current integrated running configuration.
func RunningConfig() (string, error) {
	return Exec("show running-config")
}

// SaveConfig writes FRR's running config via `write memory` and atomically
// persists it to dst (typically /mnt/data/config/frr.conf).
func SaveConfig(dst string) error {
	if _, err := Exec("write memory"); err != nil {
		return err
	}
	data, err := os.ReadFile("/etc/frr/frr.conf")
	if err != nil {
		// Fall back to `show running-config` if /etc/frr/frr.conf isn't readable.
		s, rerr := RunningConfig()
		if rerr != nil {
			return err
		}
		data = []byte(s)
	}
	if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
		return err
	}
	if prev, err := os.ReadFile(dst); err == nil {
		_ = os.WriteFile(dst+".bak", prev, 0o640)
	}
	tmp := dst + ".tmp"
	if err := os.WriteFile(tmp, data, 0o640); err != nil {
		return err
	}
	if err := os.Rename(tmp, dst); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	return nil
}

// CleanConfigLines strips FRR comments (`!`), banner headers, and blank lines.
func CleanConfigLines(text string) []string {
	var out []string
	for _, raw := range strings.Split(text, "\n") {
		s := strings.TrimRight(raw, " \t\r")
		trim := strings.TrimSpace(s)
		if trim == "" || strings.HasPrefix(trim, "!") ||
			strings.HasPrefix(trim, "Building configuration") ||
			strings.HasPrefix(trim, "Current configuration:") ||
			trim == "end" {
			continue
		}
		out = append(out, s)
	}
	return out
}

// DiffConfig returns a readable line diff between saved and running FRR configs,
// or "" if they match after ignoring comments and banners.
func DiffConfig(saved, running string) string {
	sLines := CleanConfigLines(saved)
	rLines := CleanConfigLines(running)
	sCount := map[string]int{}
	rCount := map[string]int{}
	for _, l := range sLines {
		sCount[l]++
	}
	for _, l := range rLines {
		rCount[l]++
	}
	var out []string
	seenS := map[string]int{}
	for _, l := range sLines {
		seenS[l]++
		if seenS[l] > rCount[l] {
			out = append(out, "- "+l)
		}
	}
	seenR := map[string]int{}
	for _, l := range rLines {
		seenR[l]++
		if seenR[l] > sCount[l] {
			out = append(out, "+ "+l)
		}
	}
	if len(out) == 0 {
		return ""
	}
	return strings.Join(out, "\n") + "\n"
}

// BGPPeer is a decoded neighbor row from `show bgp ... summary json`.
type BGPPeer struct {
	Neighbor string `json:"neighbor"`
	RemoteAS uint32 `json:"remoteAs"`
	MsgRcvd  uint64 `json:"msgRcvd"`
	MsgSent  uint64 `json:"msgSent"`
	UpDown   string `json:"peerUptime"`
	State    string `json:"state"`
	PfxRcd   int    `json:"pfxRcd"`
	PfxSnt   int    `json:"pfxSnt"`
}

// BGPSummary is the decoded summary for one BGP address family.
type BGPSummary struct {
	RouterID string    `json:"routerId"`
	LocalAS  uint32    `json:"as"`
	Peers    []BGPPeer `json:"peers"`
}

type rawBGPFamily struct {
	RouterID string `json:"routerId"`
	AS       uint32 `json:"as"`
	Peers    map[string]struct {
		RemoteAS uint32 `json:"remoteAs"`
		MsgRcvd  uint64 `json:"msgRcvd"`
		MsgSent  uint64 `json:"msgSent"`
		Uptime   string `json:"peerUptime"`
		State    string `json:"state"`
		PfxRcd   int    `json:"pfxRcd"`
		PfxSnt   int    `json:"pfxSnt"`
	} `json:"peers"`
}

// ParseBGPSummary parses `show bgp [l2vpn evpn] summary json` output.
func ParseBGPSummary(data []byte) (*BGPSummary, error) {
	trimmed := bytes.TrimSpace(data)
	if len(trimmed) == 0 || trimmed[0] != '{' {
		return &BGPSummary{}, nil
	}
	var top map[string]json.RawMessage
	if err := json.Unmarshal(trimmed, &top); err != nil {
		return nil, err
	}
	var raw rawBGPFamily
	// `show bgp l2vpn evpn summary json` returns flat fields at top level;
	// `show bgp summary json` nests them under `ipv4Unicast` / `l2vpnEvpn`.
	if _, ok := top["peers"]; ok {
		if err := json.Unmarshal(trimmed, &raw); err != nil {
			return nil, err
		}
	} else {
		for _, k := range []string{"l2vpnEvpn", "ipv4Unicast", "ipv6Unicast"} {
			if sub, ok := top[k]; ok {
				if err := json.Unmarshal(sub, &raw); err != nil {
					return nil, err
				}
				break
			}
		}
	}
	res := &BGPSummary{
		RouterID: raw.RouterID,
		LocalAS:  raw.AS,
	}
	names := make([]string, 0, len(raw.Peers))
	for k := range raw.Peers {
		names = append(names, k)
	}
	sort.Strings(names)
	for _, k := range names {
		p := raw.Peers[k]
		res.Peers = append(res.Peers, BGPPeer{
			Neighbor: k,
			RemoteAS: p.RemoteAS,
			MsgRcvd:  p.MsgRcvd,
			MsgSent:  p.MsgSent,
			UpDown:   p.Uptime,
			State:    p.State,
			PfxRcd:   p.PfxRcd,
			PfxSnt:   p.PfxSnt,
		})
	}
	return res, nil
}

// EVPNVNI is a decoded entry from `show evpn vni json`.
type EVPNVNI struct {
	VNI         int    `json:"vni"`
	Type        string `json:"type"`
	VXLANIf     string `json:"vxlanIf"`
	NumMACs     int    `json:"numMacs"`
	NumARPs     int    `json:"numArpNd"`
	NumRemoteVT string `json:"numRemoteVteps"`
	TenantVRF   string `json:"tenantVrf"`
}

func jsonScalarToString(raw json.RawMessage) string {
	b := bytes.TrimSpace(raw)
	if len(b) == 0 || string(b) == "null" {
		return "-"
	}
	var s string
	if err := json.Unmarshal(b, &s); err == nil {
		return s
	}
	return string(b)
}

// ParseEVPNVNIs parses `show evpn vni json` output.
func ParseEVPNVNIs(data []byte) ([]EVPNVNI, error) {
	trimmed := bytes.TrimSpace(data)
	if len(trimmed) == 0 || trimmed[0] != '{' {
		return nil, nil
	}
	var m map[string]struct {
		VNI         int             `json:"vni"`
		Type        string          `json:"type"`
		VXLANIf     string          `json:"vxlanIf"`
		NumMACs     int             `json:"numMacs"`
		NumARPs     int             `json:"numArpNd"`
		NumRemoteVT json.RawMessage `json:"numRemoteVteps"`
		TenantVRF   string          `json:"tenantVrf"`
	}
	if err := json.Unmarshal(trimmed, &m); err != nil {
		return nil, err
	}
	out := make([]EVPNVNI, 0, len(m))
	for _, v := range m {
		out = append(out, EVPNVNI{
			VNI:         v.VNI,
			Type:        v.Type,
			VXLANIf:     v.VXLANIf,
			NumMACs:     v.NumMACs,
			NumARPs:     v.NumARPs,
			NumRemoteVT: jsonScalarToString(v.NumRemoteVT),
			TenantVRF:   v.TenantVRF,
		})
	}
	sort.Slice(out, func(i, j int) bool { return out[i].VNI < out[j].VNI })
	return out, nil
}

// BFDPeer is a decoded row from `show bfd peers json`.
type BFDPeer struct {
	Peer      string `json:"peer"`
	Interface string `json:"interface"`
	VRF       string `json:"vrf"`
	Status    string `json:"status"`
	Uptime    int64  `json:"uptime"`
	Multihop  bool   `json:"multihop"`
	RX        int    `json:"receive-interval"`
	TX        int    `json:"transmit-interval"`
	Mult      int    `json:"detect-multiplier"`
}

// ParseBFDPeers parses `show bfd peers json` output.
func ParseBFDPeers(data []byte) ([]BFDPeer, error) {
	trimmed := bytes.TrimSpace(data)
	if len(trimmed) == 0 || trimmed[0] != '[' {
		return nil, nil
	}
	var peers []BFDPeer
	if err := json.Unmarshal(trimmed, &peers); err != nil {
		return nil, err
	}
	sort.Slice(peers, func(i, j int) bool { return peers[i].Peer < peers[j].Peer })
	return peers, nil
}
