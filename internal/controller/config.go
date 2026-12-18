/* SPDX-License-Identifier: Apache-2.0 */

// Package controller implements NOSaic's embedded StateDB and Go reconciler
// (`nosaic serve`), separating Startup, Running, and Observed switch state
// and replacing the periodic shell-based network-reconcile loop on Go-capable
// architectures.
package controller

import (
	"fmt"
	"net/netip"
	"strconv"
	"strings"

	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

// Config is the complete declarative configuration parsed from network.conf.
type Config struct {
	VRFs          []VRFConfig
	Ifaces        []IfaceConfig
	Routes        []RouteConfig
	MACAging      *int
	LACPSysPrio   *int
	LAGs          []LAGConfig
	MLAG          *MLAGConfig
	STP           *STPConfig
	STPPorts      []STPPortConfig
	VLANs         []int
	SVIs          []int
	Switchports   []SwitchportConfig
	GatewayMAC    string
	Gateways      []GatewayConfig
	Interfaces    []PortConfig
	LLDPGlobal    *bool
	LLDPPorts     []LLDPPortConfig
	VXLANVTEP     string
	VXLANVNIs     []VXLANVNIConfig
	LocalSettings map[string]string // persisted key=value settings from `api`/`gnmi` lines ("" => unset)
}

type VRFConfig struct {
	Name  string
	Table int
}

type IfaceConfig struct {
	Name string
	CIDR string
	MTU  int
	MAC  string // explicit MAC or "auto"
	VRF  string
}

type RouteConfig struct {
	Dst   string
	Via   string
	Dev   string
	VRF   string
	Table int
}

type LAGConfig struct {
	Name    string
	LACP    bool
	Members []string
	MLAG    int
	Options switchapi.LAGOptions
}

type MLAGConfig struct {
	Enabled       bool
	PeerLink      string
	PeerAddress   string
	Priority      int
	HelloMs       int
	DeadMs        int
	SettleMs      int
	HeartbeatPort int
	ReloadDelay   int
}

type STPConfig struct {
	Enabled      bool
	Priority     int
	HelloTime    int
	ForwardDelay int
	MaxAge       int
}

type STPPortConfig struct {
	Port      string
	Edge      bool
	BPDUGuard bool
	RootGuard bool
	Cost      int
	Priority  int
}

type SwitchportConfig struct {
	Port         string
	Mode         string // "access", "trunk", "tunnel", "none"
	Access       int
	Tagged       []int
	Native       int
	TPID         int
	TunnelID     int
	TunnelAccess int
}

type GatewayConfig struct {
	SVI    string
	Prefix string
}

type PortConfig struct {
	Name    string
	AdminUp *bool
	MTU     int
}

type LLDPPortConfig struct {
	Name    string
	Enabled bool
}

type VXLANVNIConfig struct {
	VNI int
	VID int
	VRF string
	L3  bool
}

// Clone returns a deep copy of Config so Startup and Running states never alias.
func (c *Config) Clone() *Config {
	if c == nil {
		return &Config{}
	}
	cp := *c
	cp.VRFs = append([]VRFConfig(nil), c.VRFs...)
	cp.Ifaces = append([]IfaceConfig(nil), c.Ifaces...)
	cp.Routes = append([]RouteConfig(nil), c.Routes...)
	if c.MACAging != nil {
		v := *c.MACAging
		cp.MACAging = &v
	}
	if c.LACPSysPrio != nil {
		v := *c.LACPSysPrio
		cp.LACPSysPrio = &v
	}
	cp.LAGs = make([]LAGConfig, len(c.LAGs))
	for i, g := range c.LAGs {
		g.Members = append([]string(nil), g.Members...)
		cp.LAGs[i] = g
	}
	if c.MLAG != nil {
		m := *c.MLAG
		cp.MLAG = &m
	}
	if c.STP != nil {
		s := *c.STP
		cp.STP = &s
	}
	cp.STPPorts = append([]STPPortConfig(nil), c.STPPorts...)
	cp.VLANs = append([]int(nil), c.VLANs...)
	cp.SVIs = append([]int(nil), c.SVIs...)
	cp.Switchports = make([]SwitchportConfig, len(c.Switchports))
	for i, sp := range c.Switchports {
		sp.Tagged = append([]int(nil), sp.Tagged...)
		cp.Switchports[i] = sp
	}
	cp.Gateways = append([]GatewayConfig(nil), c.Gateways...)
	cp.Interfaces = make([]PortConfig, len(c.Interfaces))
	for i, pc := range c.Interfaces {
		if pc.AdminUp != nil {
			v := *pc.AdminUp
			pc.AdminUp = &v
		}
		cp.Interfaces[i] = pc
	}
	if c.LLDPGlobal != nil {
		v := *c.LLDPGlobal
		cp.LLDPGlobal = &v
	}
	cp.LLDPPorts = append([]LLDPPortConfig(nil), c.LLDPPorts...)
	cp.VXLANVNIs = append([]VXLANVNIConfig(nil), c.VXLANVNIs...)
	if len(c.LocalSettings) > 0 {
		cp.LocalSettings = make(map[string]string, len(c.LocalSettings))
		for k, v := range c.LocalSettings {
			cp.LocalSettings[k] = v
		}
	}
	return &cp
}

// ParseNetworkConf parses a NOSaic network.conf file into a typed Config.
// Unrecognized or malformed lines produce non-fatal warnings rather than
// aborting boot-time convergence.
func ParseNetworkConf(text string) (*Config, []string) {
	cfg := &Config{}
	var warns []string
	seenVLAN := map[int]bool{}
	seenSVI := map[int]bool{}

	for lineno, raw := range strings.Split(text, "\n") {
		line := strings.TrimSpace(raw)
		if line == "" || strings.HasPrefix(line, "#") {
			continue
		}
		fields := strings.Fields(line)
		kind := fields[0]

		switch kind {
		case "vrf":
			if len(fields) == 4 && fields[2] == "table" {
				tbl, err := strconv.Atoi(fields[3])
				if err == nil && tbl > 0 {
					cfg.VRFs = append(cfg.VRFs, VRFConfig{Name: fields[1], Table: tbl})
					continue
				}
			}
			warns = append(warns, fmt.Sprintf("line %d: malformed vrf directive %q", lineno+1, line))

		case "iface":
			if len(fields) < 3 {
				warns = append(warns, fmt.Sprintf("line %d: malformed iface directive %q", lineno+1, line))
				continue
			}
			ic := IfaceConfig{Name: fields[1], CIDR: fields[2]}
			for i := 3; i+1 < len(fields); i += 2 {
				switch fields[i] {
				case "mtu":
					ic.MTU, _ = strconv.Atoi(fields[i+1])
				case "mac":
					ic.MAC = fields[i+1]
				case "vrf":
					ic.VRF = fields[i+1]
				}
			}
			cfg.Ifaces = append(cfg.Ifaces, ic)

		case "route":
			if len(fields) < 4 || fields[2] != "via" {
				warns = append(warns, fmt.Sprintf("line %d: malformed route directive %q", lineno+1, line))
				continue
			}
			rc := RouteConfig{Dst: fields[1], Via: fields[3]}
			for i := 4; i+1 < len(fields); i += 2 {
				switch fields[i] {
				case "dev":
					rc.Dev = fields[i+1]
				case "table":
					rc.Table, _ = strconv.Atoi(fields[i+1])
				case "vrf":
					rc.VRF = fields[i+1]
					resolved := false
					for _, v := range cfg.VRFs {
						if v.Name == rc.VRF {
							rc.Table = v.Table
							resolved = true
							break
						}
					}
					if !resolved {
						warns = append(warns, fmt.Sprintf("line %d: route references unknown vrf %q", lineno+1, rc.VRF))
					}
				}
			}
			cfg.Routes = append(cfg.Routes, rc)

		case "mac":
			if len(fields) == 3 && fields[1] == "aging" {
				if sec, err := strconv.Atoi(fields[2]); err == nil && sec >= 0 {
					cfg.MACAging = &sec
					continue
				}
			}
			warns = append(warns, fmt.Sprintf("line %d: malformed mac directive %q", lineno+1, line))

		case "lacp":
			if len(fields) == 3 && fields[1] == "system-priority" {
				if p, err := strconv.Atoi(fields[2]); err == nil && p > 0 {
					cfg.LACPSysPrio = &p
					continue
				}
			}
			warns = append(warns, fmt.Sprintf("line %d: malformed lacp directive %q", lineno+1, line))

		case "lag":
			if len(fields) < 4 || (fields[2] != "lacp" && fields[2] != "static") {
				warns = append(warns, fmt.Sprintf("line %d: malformed lag directive %q", lineno+1, line))
				continue
			}
			lc := LAGConfig{
				Name:    fields[1],
				LACP:    fields[2] == "lacp",
				Members: strings.Split(fields[3], ","),
			}
			for i := 4; i+1 < len(fields); i += 2 {
				switch fields[i] {
				case "mlag":
					lc.MLAG, _ = strconv.Atoi(fields[i+1])
				case "rate":
					lc.Options.Rate = fields[i+1]
				case "mode":
					lc.Options.Passive = fields[i+1] == "passive"
				case "port-priority":
					lc.Options.PortPriority, _ = strconv.Atoi(fields[i+1])
				}
			}
			cfg.LAGs = append(cfg.LAGs, lc)

		case "mlag":
			if len(fields) < 2 {
				warns = append(warns, fmt.Sprintf("line %d: malformed mlag directive %q", lineno+1, line))
				continue
			}
			mc := &MLAGConfig{Enabled: fields[1] == "on"}
			for i := 2; i+1 < len(fields); i += 2 {
				switch fields[i] {
				case "peer-link":
					mc.PeerLink = fields[i+1]
				case "peer-address":
					mc.PeerAddress = fields[i+1]
				case "priority":
					mc.Priority, _ = strconv.Atoi(fields[i+1])
				case "hello":
					mc.HelloMs, _ = strconv.Atoi(fields[i+1])
				case "dead", "hold":
					mc.DeadMs, _ = strconv.Atoi(fields[i+1])
				case "settle":
					mc.SettleMs, _ = strconv.Atoi(fields[i+1])
				case "port", "heartbeat-port":
					mc.HeartbeatPort, _ = strconv.Atoi(fields[i+1])
				case "reload-delay":
					mc.ReloadDelay, _ = strconv.Atoi(fields[i+1])
				}
			}
			cfg.MLAG = mc

		case "stp":
			if len(fields) < 2 {
				warns = append(warns, fmt.Sprintf("line %d: malformed stp directive %q", lineno+1, line))
				continue
			}
			if fields[1] == "port" {
				if len(fields) < 3 {
					warns = append(warns, fmt.Sprintf("line %d: malformed stp port directive %q", lineno+1, line))
					continue
				}
				sp := STPPortConfig{Port: fields[2]}
				for i := 3; i < len(fields); i++ {
					switch fields[i] {
					case "edge":
						sp.Edge = true
					case "bpdu-guard":
						sp.BPDUGuard = true
					case "root-guard":
						sp.RootGuard = true
					case "cost":
						if i+1 < len(fields) {
							i++
							sp.Cost, _ = strconv.Atoi(fields[i])
						}
					case "priority":
						if i+1 < len(fields) {
							i++
							sp.Priority, _ = strconv.Atoi(fields[i])
						}
					}
				}
				cfg.STPPorts = append(cfg.STPPorts, sp)
			} else {
				sc := &STPConfig{Enabled: fields[1] == "on"}
				for i := 2; i+1 < len(fields); i += 2 {
					switch fields[i] {
					case "priority":
						sc.Priority, _ = strconv.Atoi(fields[i+1])
					case "hello":
						sc.HelloTime, _ = strconv.Atoi(fields[i+1])
					case "forward-delay":
						sc.ForwardDelay, _ = strconv.Atoi(fields[i+1])
					case "max-age":
						sc.MaxAge, _ = strconv.Atoi(fields[i+1])
					}
				}
				cfg.STP = sc
			}

		case "vlan":
			if len(fields) == 2 {
				if vid, err := strconv.Atoi(fields[1]); err == nil && vid >= 1 && vid <= 4094 {
					if !seenVLAN[vid] {
						seenVLAN[vid] = true
						cfg.VLANs = append(cfg.VLANs, vid)
					}
					continue
				}
			}
			warns = append(warns, fmt.Sprintf("line %d: malformed vlan directive %q", lineno+1, line))

		case "svi":
			if len(fields) == 2 {
				if vid, err := strconv.Atoi(fields[1]); err == nil && vid >= 1 && vid <= 4094 {
					if !seenSVI[vid] {
						seenSVI[vid] = true
						cfg.SVIs = append(cfg.SVIs, vid)
					}
					continue
				}
			}
			warns = append(warns, fmt.Sprintf("line %d: malformed svi directive %q", lineno+1, line))

		case "switchport":
			if len(fields) < 3 {
				warns = append(warns, fmt.Sprintf("line %d: malformed switchport directive %q", lineno+1, line))
				continue
			}
			sp := SwitchportConfig{Port: fields[1], Mode: fields[2]}
			switch sp.Mode {
			case "access":
				if len(fields) == 4 {
					sp.Access, _ = strconv.Atoi(fields[3])
				}
			case "tunnel":
				if len(fields) >= 4 {
					sp.TunnelID, _ = strconv.Atoi(fields[3])
					if len(fields) == 6 && fields[4] == "access" {
						sp.TunnelAccess, _ = strconv.Atoi(fields[5])
					}
				}
			case "trunk":
				if len(fields) >= 4 {
					for _, s := range strings.Split(fields[3], ",") {
						if vid, err := strconv.Atoi(s); err == nil && vid >= 1 && vid <= 4094 {
							sp.Tagged = append(sp.Tagged, vid)
						}
					}
					for i := 4; i+1 < len(fields); i += 2 {
						switch fields[i] {
						case "native":
							sp.Native, _ = strconv.Atoi(fields[i+1])
						case "tpid":
							if t, err := strconv.ParseInt(fields[i+1], 0, 32); err == nil {
								sp.TPID = int(t)
							}
						}
					}
				}
			case "none":
			default:
				warns = append(warns, fmt.Sprintf("line %d: unknown switchport mode %q", lineno+1, sp.Mode))
				continue
			}
			cfg.Switchports = append(cfg.Switchports, sp)

		case "gateway":
			if len(fields) == 3 && fields[1] == "mac" {
				cfg.GatewayMAC = fields[2]
			} else if len(fields) == 4 && fields[1] == "add" {
				cfg.Gateways = append(cfg.Gateways, GatewayConfig{SVI: fields[2], Prefix: fields[3]})
			} else if len(fields) == 3 {
				cfg.Gateways = append(cfg.Gateways, GatewayConfig{SVI: fields[1], Prefix: fields[2]})
			} else {
				warns = append(warns, fmt.Sprintf("line %d: malformed gateway directive %q", lineno+1, line))
			}

		case "interface":
			if len(fields) == 3 && (fields[2] == "up" || fields[2] == "down") {
				up := fields[2] == "up"
				cfg.Interfaces = append(cfg.Interfaces, PortConfig{Name: fields[1], AdminUp: &up})
			} else if len(fields) == 4 && fields[2] == "mtu" {
				if mtu, err := strconv.Atoi(fields[3]); err == nil && mtu >= 68 {
					cfg.Interfaces = append(cfg.Interfaces, PortConfig{Name: fields[1], MTU: mtu})
					continue
				}
				warns = append(warns, fmt.Sprintf("line %d: invalid mtu in %q", lineno+1, line))
			} else {
				warns = append(warns, fmt.Sprintf("line %d: malformed interface directive %q", lineno+1, line))
			}

		case "lldp":
			if len(fields) == 2 && (fields[1] == "on" || fields[1] == "off") {
				on := fields[1] == "on"
				cfg.LLDPGlobal = &on
			} else if len(fields) == 3 && (fields[2] == "on" || fields[2] == "off") {
				cfg.LLDPPorts = append(cfg.LLDPPorts, LLDPPortConfig{Name: fields[1], Enabled: fields[2] == "on"})
			} else {
				warns = append(warns, fmt.Sprintf("line %d: malformed lldp directive %q", lineno+1, line))
			}

		case "vxlan":
			if len(fields) == 3 && fields[1] == "vtep" {
				if addr, err := netip.ParseAddr(fields[2]); err == nil && addr.Is4() {
					cfg.VXLANVTEP = addr.String()
					continue
				}
				warns = append(warns, fmt.Sprintf("line %d: invalid vxlan vtep %q", lineno+1, line))
			} else if len(fields) >= 5 && fields[1] == "vni" {
				vni, err := strconv.Atoi(fields[2])
				if err != nil || vni < 1 || vni > 16777215 {
					warns = append(warns, fmt.Sprintf("line %d: invalid vni %q", lineno+1, line))
					continue
				}
				vc := VXLANVNIConfig{VNI: vni}
				for i := 3; i+1 < len(fields); i += 2 {
					switch fields[i] {
					case "vlan":
						vc.VID, _ = strconv.Atoi(fields[i+1])
					case "vrf":
						vc.VRF = fields[i+1]
						vc.L3 = true
					}
				}
				if vc.VID < 1 || vc.VID > 4094 {
					warns = append(warns, fmt.Sprintf("line %d: missing/invalid vlan in %q", lineno+1, line))
					continue
				}
				cfg.VXLANVNIs = append(cfg.VXLANVNIs, vc)
			} else {
				warns = append(warns, fmt.Sprintf("line %d: malformed vxlan directive %q", lineno+1, line))
			}

		case "api", "gnmi":
			if err := parseLocalSettingDirective(cfg, kind, fields[1:]); err != nil {
				warns = append(warns, fmt.Sprintf("line %d: %v", lineno+1, err))
			}

		default:
			warns = append(warns, fmt.Sprintf("line %d: unknown directive %q", lineno+1, kind))
		}
	}
	return cfg, warns
}

func setLocalSetting(cfg *Config, key, val string) {
	if cfg.LocalSettings == nil {
		cfg.LocalSettings = map[string]string{}
	}
	cfg.LocalSettings[key] = val
}

func parseLocalSettingDirective(cfg *Config, prefix string, args []string) error {
	if len(args) == 0 {
		return fmt.Errorf("malformed %s directive", prefix)
	}
	switch args[0] {
	case "listen":
		if len(args) != 2 {
			return fmt.Errorf("%s listen expects <addr:port>|off", prefix)
		}
		if args[1] == "off" || args[1] == "none" {
			setLocalSetting(cfg, prefix+"_listen", "")
		} else {
			setLocalSetting(cfg, prefix+"_listen", args[1])
		}
		return nil
	case "vrf":
		if prefix != "api" || len(args) != 2 {
			return fmt.Errorf("%s vrf expects <name>|none", prefix)
		}
		if args[1] == "none" || args[1] == "off" {
			setLocalSetting(cfg, "api_vrf", "")
		} else {
			setLocalSetting(cfg, "api_vrf", args[1])
		}
		return nil
	case "tls":
		if len(args) == 5 && args[1] == "cert" && args[3] == "key" {
			setLocalSetting(cfg, prefix+"_tls_cert", args[2])
			setLocalSetting(cfg, prefix+"_tls_key", args[4])
			return nil
		}
		if prefix == "api" && len(args) == 3 && args[1] == "client-ca" {
			if args[2] == "none" || args[2] == "off" {
				setLocalSetting(cfg, "api_tls_client_ca", "")
			} else {
				setLocalSetting(cfg, "api_tls_client_ca", args[2])
			}
			return nil
		}
		return fmt.Errorf("malformed %s tls directive", prefix)
	case "insecure":
		if len(args) != 2 || (args[1] != "on" && args[1] != "off") {
			return fmt.Errorf("%s insecure expects on|off", prefix)
		}
		setLocalSetting(cfg, prefix+"_insecure", strconv.FormatBool(args[1] == "on"))
		return nil
	default:
		return fmt.Errorf("unknown %s subcommand %q", prefix, args[0])
	}
}
