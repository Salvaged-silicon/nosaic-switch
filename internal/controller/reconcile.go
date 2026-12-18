/* SPDX-License-Identifier: Apache-2.0 */

package controller

import (
	"context"
	"errors"
	"fmt"
	"io"
	"net/netip"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/salvaged-silicon/nosaic-switch/internal/config"
	"github.com/salvaged-silicon/nosaic-switch/internal/frr"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

// SwitchClient is the subset of switchapi.Switch the reconciler needs.
// Optional extensions (MLAG, Gateways, LLDP, VXLAN) are invoked when the
// concrete client implements them.
type SwitchClient interface {
	SetPortAdmin(name string, up bool) error
	SetPortMTU(name string, mtu int) error
	AddVLAN(vid int) error
	AddSVI(vid int) error
	SetPortVLAN(port string, vid int, tagged bool) error
	DelPortVLAN(port string, vid int) error
	VLANs() ([]switchapi.VLAN, error)
	SetPortTunnel(port string, svid, cvid int) error
	SetPortTPID(port string, tpid int) error
	AddLAG(name string, lacp bool) error
	SetLAGMembers(name string, members []string) error
	SetLAGOptions(name string, opts switchapi.LAGOptions) error
	SetLAGMLAG(name string, id int) error
	SetLACPSystemPriority(prio int) error
	SetMACAging(seconds int) error
	SetSTP(cfg switchapi.STPConfig) error
	SetSTPPort(port string, cfg switchapi.STPPortConfig) error
	SetMLAG(cfg switchapi.MLAGConfig) error
	SetVirtualMAC(mac string) error
	AddVirtualGateway(svi string, prefix netip.Prefix) error
}

// Optional extensions implemented by nosdclient.Client.
type lldpClient interface {
	SetLLDP(iface string, enabled bool) error
}

type vxlanClient interface {
	SetVTEP(ip string) error
	AddVNI(vni, vid int, vrf string, l3 bool) error
}

// NetOps abstracts Linux network stack operations so reconciliation is
// unit-testable without root privileges.
type NetOps interface {
	EnsureLoopbackUp() error
	EnsureVRF(name string, table int) error
	EnsureBridge(name, vrf string) error
	EnsureDummy(name, master string) error
	EnslaveAndUp(name, master string) error
	ConfigureIface(ic IfaceConfig) error
	EnsureRoute(rc RouteConfig) error
}

// ExecNetOps implements NetOps using standard `ip` commands.
type ExecNetOps struct{}

func runIP(args ...string) error {
	out, err := exec.Command("ip", args...).CombinedOutput()
	if err != nil {
		msg := strings.TrimSpace(string(out))
		if msg != "" {
			return fmt.Errorf("ip %s: %s", strings.Join(args, " "), msg)
		}
		return fmt.Errorf("ip %s: %w", strings.Join(args, " "), err)
	}
	return nil
}

func linkExists(name string) bool {
	return exec.Command("ip", "link", "show", name).Run() == nil
}

func (ExecNetOps) EnsureLoopbackUp() error {
	return runIP("link", "set", "dev", "lo", "up")
}

func (ExecNetOps) EnsureVRF(name string, table int) error {
	if !linkExists(name) {
		if err := runIP("link", "add", name, "type", "vrf", "table", strconv.Itoa(table)); err != nil {
			return err
		}
	}
	return runIP("link", "set", "dev", name, "up")
}

func (ExecNetOps) EnsureBridge(name, vrf string) error {
	if !linkExists(name) {
		if err := runIP("link", "add", name, "type", "bridge", "stp_state", "0"); err != nil {
			return err
		}
	}
	if vrf != "" {
		_ = runIP("link", "set", "dev", name, "master", vrf)
	}
	return runIP("link", "set", "dev", name, "up")
}

func (ExecNetOps) EnsureDummy(name, master string) error {
	if !linkExists(name) {
		if err := runIP("link", "add", name, "type", "dummy"); err != nil {
			return err
		}
	}
	if master != "" {
		_ = runIP("link", "set", "dev", name, "master", master)
	}
	return runIP("link", "set", "dev", name, "up")
}

func (ExecNetOps) EnslaveAndUp(name, master string) error {
	if !linkExists(name) {
		return nil
	}
	if master != "" {
		_ = runIP("link", "set", "dev", name, "master", master)
	}
	return runIP("link", "set", "dev", name, "up")
}

func (ExecNetOps) ConfigureIface(ic IfaceConfig) error {
	if !linkExists(ic.Name) {
		return fmt.Errorf("interface %s does not exist", ic.Name)
	}
	if ic.VRF != "" {
		_ = runIP("link", "set", "dev", ic.Name, "master", ic.VRF)
	}
	if ic.MTU > 0 {
		_ = runIP("link", "set", "dev", ic.Name, "mtu", strconv.Itoa(ic.MTU))
	}
	if ic.MAC != "" && ic.MAC != "auto" {
		_ = runIP("link", "set", "dev", ic.Name, "down")
		_ = runIP("link", "set", "dev", ic.Name, "address", ic.MAC)
	}
	if ic.CIDR != "" {
		// Ignore "File exists" when already configured.
		_ = runIP("addr", "replace", ic.CIDR, "dev", ic.Name)
	}
	return runIP("link", "set", "dev", ic.Name, "up")
}

func (ExecNetOps) EnsureRoute(rc RouteConfig) error {
	args := []string{"route", "replace", rc.Dst, "via", rc.Via}
	if rc.Dev != "" {
		args = append(args, "dev", rc.Dev)
	}
	if rc.Table > 0 {
		args = append(args, "table", strconv.Itoa(rc.Table))
	}
	return runIP(args...)
}

func (ExecNetOps) DelRoute(rc RouteConfig) error {
	args := []string{"route", "del", rc.Dst, "via", rc.Via}
	if rc.Dev != "" {
		args = append(args, "dev", rc.Dev)
	}
	if rc.Table > 0 {
		args = append(args, "table", strconv.Itoa(rc.Table))
	}
	return runIP(args...)
}

// ProcessProbe finds the current PID of the running nosd process (0 if down).
type ProcessProbe func() int

// ProcNosdPID scans /proc/[0-9]*/comm for nosd or nosd-*.
func ProcNosdPID() int {
	entries, err := os.ReadDir("/proc")
	if err != nil {
		return 0
	}
	for _, e := range entries {
		if !e.IsDir() {
			continue
		}
		pid, err := strconv.Atoi(e.Name())
		if err != nil || pid <= 0 {
			continue
		}
		b, err := os.ReadFile(filepath.Join("/proc", e.Name(), "comm"))
		if err != nil {
			continue
		}
		comm := strings.TrimSpace(string(b))
		if comm == "nosd" || strings.HasPrefix(comm, "nosd-") {
			return pid
		}
	}
	return 0
}

// Reconcile converges Linux netdevs, nosd ASIC state, and coupled FRR VRF/VNI
// bindings in dependency order. Non-fatal per-item failures are logged and
// returned as a joined error so partial failures never abort bringing up the
// rest of the switch (e.g. management eth0).
func Reconcile(ctx context.Context, sw SwitchClient, netOps NetOps, cfg *Config, log io.Writer) error {
	if cfg == nil {
		return nil
	}
	if log == nil {
		log = io.Discard
	}
	var errs []error
	record := func(what string, err error) {
		if err == nil || errors.Is(err, switchapi.ErrUnsupported) {
			return
		}
		fmt.Fprintf(log, "controller: %s: %v\n", what, err)
		errs = append(errs, fmt.Errorf("%s: %w", what, err))
	}

	// 1. Loopback + Linux VRFs first so enslaved interfaces and VRF routes work.
	if netOps != nil {
		record("lo up", netOps.EnsureLoopbackUp())
		for _, v := range cfg.VRFs {
			record("vrf "+v.Name, netOps.EnsureVRF(v.Name, v.Table))
		}
	}

	// 2. Datapath state (when nosd is connected).
	if sw != nil {
		if cfg.MACAging != nil {
			record("mac aging", sw.SetMACAging(*cfg.MACAging))
		}
		if cfg.LACPSysPrio != nil {
			record("lacp system-priority", sw.SetLACPSystemPriority(*cfg.LACPSysPrio))
		}
		for _, g := range cfg.LAGs {
			record("lag add "+g.Name, sw.AddLAG(g.Name, g.LACP))
			if len(g.Members) > 0 {
				record("lag members "+g.Name, sw.SetLAGMembers(g.Name, g.Members))
			}
			if g.LACP && (g.Options.Rate != "" || g.Options.Passive || g.Options.PortPriority > 0) {
				record("lag options "+g.Name, sw.SetLAGOptions(g.Name, g.Options))
			}
			if g.MLAG > 0 {
				record("lag mlag "+g.Name, sw.SetLAGMLAG(g.Name, g.MLAG))
			}
		}
		if cfg.MLAG != nil {
			record("mlag", sw.SetMLAG(switchapi.MLAGConfig{
				Enabled:       cfg.MLAG.Enabled,
				PeerLink:      cfg.MLAG.PeerLink,
				PeerAddress:   cfg.MLAG.PeerAddress,
				Priority:      cfg.MLAG.Priority,
				HelloMs:       cfg.MLAG.HelloMs,
				DeadMs:        cfg.MLAG.DeadMs,
				SettleMs:      cfg.MLAG.SettleMs,
				HeartbeatPort: cfg.MLAG.HeartbeatPort,
				ReloadDelay:   cfg.MLAG.ReloadDelay,
			}))
		}
		if cfg.STP != nil {
			record("stp", sw.SetSTP(switchapi.STPConfig{
				Enabled:      cfg.STP.Enabled,
				Priority:     cfg.STP.Priority,
				HelloTime:    cfg.STP.HelloTime,
				ForwardDelay: cfg.STP.ForwardDelay,
				MaxAge:       cfg.STP.MaxAge,
			}))
		}
		for _, sp := range cfg.STPPorts {
			record("stp port "+sp.Port, sw.SetSTPPort(sp.Port, switchapi.STPPortConfig{
				Edge:      sp.Edge,
				BPDUGuard: sp.BPDUGuard,
				RootGuard: sp.RootGuard,
				Cost:      sp.Cost,
				Priority:  sp.Priority,
			}))
		}
		for _, vid := range cfg.VLANs {
			record(fmt.Sprintf("vlan %d", vid), sw.AddVLAN(vid))
		}
		for _, vid := range cfg.SVIs {
			record(fmt.Sprintf("svi %d", vid), sw.AddSVI(vid))
		}
		for _, sp := range cfg.Switchports {
			record("switchport "+sp.Port, applySwitchport(sw, sp))
		}
		if cfg.GatewayMAC != "" {
			record("gateway mac", sw.SetVirtualMAC(cfg.GatewayMAC))
		}
		for _, gw := range cfg.Gateways {
			pfx, err := netip.ParsePrefix(gw.Prefix)
			if err != nil {
				record("gateway "+gw.SVI, fmt.Errorf("invalid prefix %q: %w", gw.Prefix, err))
				continue
			}
			record("gateway "+gw.SVI, sw.AddVirtualGateway(gw.SVI, pfx))
		}
		for _, pc := range cfg.Interfaces {
			if pc.AdminUp != nil {
				record("interface admin "+pc.Name, sw.SetPortAdmin(pc.Name, *pc.AdminUp))
			}
			if pc.MTU > 0 {
				record("interface mtu "+pc.Name, sw.SetPortMTU(pc.Name, pc.MTU))
			}
		}
		if lc, ok := sw.(lldpClient); ok {
			if cfg.LLDPGlobal != nil {
				record("lldp global", lc.SetLLDP("", *cfg.LLDPGlobal))
			}
			for _, lp := range cfg.LLDPPorts {
				record("lldp "+lp.Name, lc.SetLLDP(lp.Name, lp.Enabled))
			}
		}
		if vc, ok := sw.(vxlanClient); ok {
			if cfg.VXLANVTEP != "" {
				record("vxlan vtep", vc.SetVTEP(cfg.VXLANVTEP))
			}
			for _, v := range cfg.VXLANVNIs {
				br := fmt.Sprintf("br%d", v.VID)
				vx := fmt.Sprintf("vxlan%d", v.VNI)
				if netOps != nil && cfg.VXLANVTEP != "" {
					record("bridge "+br, netOps.EnsureBridge(br, v.VRF))
					if !v.L3 {
						loc := fmt.Sprintf("vxloc%d", v.VID)
						record("dummy "+loc, netOps.EnsureDummy(loc, br))
					}
				}
				record(fmt.Sprintf("vxlan vni %d", v.VNI), vc.AddVNI(v.VNI, v.VID, v.VRF, v.L3))
				if netOps != nil && cfg.VXLANVTEP != "" {
					record("enslave "+vx, netOps.EnslaveAndUp(vx, br))
				}
				if v.L3 && v.VRF != "" && frr.Available() {
					_ = frr.Configure(
						fmt.Sprintf("vrf %s", v.VRF),
						fmt.Sprintf("vni %d", v.VNI),
						"exit-vrf",
					)
				}
			}
		}
	}

	// 3. Linux interfaces & routes (including eth0, lo, SVIs, VRF bridges).
	if netOps != nil {
		for _, ic := range cfg.Ifaces {
			if ctx.Err() != nil {
				return ctx.Err()
			}
			record("iface "+ic.Name, netOps.ConfigureIface(ic))
		}
		for _, rc := range cfg.Routes {
			if ctx.Err() != nil {
				return ctx.Err()
			}
			record("route "+rc.Dst, netOps.EnsureRoute(rc))
		}
	}

	return errors.Join(errs...)
}

func applySwitchport(sw SwitchClient, sp SwitchportConfig) error {
	if sp.Mode == "tunnel" {
		return sw.SetPortTunnel(sp.Port, sp.TunnelID, sp.TunnelAccess)
	}
	want := map[int]bool{} // vid -> tagged
	switch sp.Mode {
	case "access":
		if sp.Access > 0 {
			want[sp.Access] = false
		}
	case "trunk":
		for _, vid := range sp.Tagged {
			want[vid] = true
		}
		if sp.Native > 0 {
			want[sp.Native] = false
		}
	case "none":
	}

	if vlans, err := sw.VLANs(); err == nil {
		for _, v := range vlans {
			in := false
			for _, m := range v.Members {
				if m.Port == sp.Port {
					in = true
					break
				}
			}
			if in {
				if _, keep := want[v.VID]; !keep {
					_ = sw.DelPortVLAN(sp.Port, v.VID)
				}
			}
		}
	}
	for vid, tagged := range want {
		if err := sw.SetPortVLAN(sp.Port, vid, tagged); err != nil {
			return err
		}
	}
	if sp.TPID > 0 {
		if err := sw.SetPortTPID(sp.Port, sp.TPID); err != nil && !errors.Is(err, switchapi.ErrUnsupported) {
			return err
		}
	}
	return nil
}

// Options configures a Controller loop.
type Options struct {
	ConfigPath    string
	FRRConfigPath string
	ControlSocket string
	DialSwitch    func() (SwitchClient, io.Closer, error)
	NetOps        NetOps
	ProbeNosd     ProcessProbe
	ReadFRR       func() (string, error)
	ApplyFRR      func(target string) ([]string, error)
	SaveFRR       func(dst string) error
	SetSetting    func(name string, value *string) error
	PollEvery     time.Duration
	SelfHealEvery time.Duration
	Log           io.Writer
}

type confirmSnapshot struct {
	cfg     *Config
	netText string
	frrText string
}

// Controller manages the StateDB, Unix control socket, commit-confirm timer,
// and reconciles Running state on startup, on nosd restarts, and on periodic
// self-heal checks.
type Controller struct {
	DB           *StateDB
	opts         Options
	txMu         sync.Mutex
	confirmTimer *time.Timer
	confirmSnap  *confirmSnapshot
	confirmToken uint64
}

// New creates a Controller with sensible defaults.
func New(opts Options) *Controller {
	if opts.NetOps == nil {
		opts.NetOps = ExecNetOps{}
	}
	if opts.ProbeNosd == nil {
		opts.ProbeNosd = ProcNosdPID
	}
	if opts.ReadFRR == nil {
		opts.ReadFRR = func() (string, error) {
			if !frr.Available() {
				return "", nil
			}
			return frr.RunningConfig()
		}
	}
	if opts.ApplyFRR == nil {
		opts.ApplyFRR = func(target string) ([]string, error) {
			if !frr.Available() {
				return nil, nil
			}
			return frr.ApplyHitless(target)
		}
	}
	if opts.SaveFRR == nil {
		opts.SaveFRR = func(dst string) error {
			if !frr.Available() {
				return nil
			}
			return frr.SaveConfig(dst)
		}
	}
	if opts.SetSetting == nil {
		opts.SetSetting = config.Set
	}
	if opts.PollEvery <= 0 {
		opts.PollEvery = 5 * time.Second
	}
	if opts.SelfHealEvery <= 0 {
		opts.SelfHealEvery = 30 * time.Second
	}
	if opts.Log == nil {
		opts.Log = os.Stdout
	}
	return &Controller{
		DB:   NewStateDB(),
		opts: opts,
	}
}

// LoadFromDisk reads ConfigPath (and optional FRRConfigPath) into Startup + Running state.
func (c *Controller) LoadFromDisk() error {
	b, err := os.ReadFile(c.opts.ConfigPath)
	if err != nil {
		return err
	}
	text := string(b)
	cfg, warns := ParseNetworkConf(text)
	for _, w := range warns {
		fmt.Fprintf(c.opts.Log, "controller: %s: %s\n", c.opts.ConfigPath, w)
	}
	c.DB.LoadStartupText(cfg, text)
	if c.opts.FRRConfigPath != "" {
		if fb, ferr := os.ReadFile(c.opts.FRRConfigPath); ferr == nil {
			c.DB.LoadFRRStartup(string(fb))
		}
	}
	return nil
}

// ReconcileOnce dials nosd (when DialSwitch is configured) and applies Running
// state once. A failed dial is treated as a reconcile failure rather than
// silently skipping ASIC configuration.
func (c *Controller) ReconcileOnce(ctx context.Context) error {
	var sw SwitchClient
	var closer io.Closer
	pid := c.opts.ProbeNosd()
	if c.opts.DialSwitch != nil {
		var err error
		sw, closer, err = c.opts.DialSwitch()
		if err != nil {
			dialErr := fmt.Errorf("dial nosd: %w", err)
			fmt.Fprintf(c.opts.Log, "controller: %v\n", dialErr)
			c.DB.MarkConverged(pid, dialErr)
			return dialErr
		}
		if closer != nil {
			defer closer.Close()
		}
	}
	running := c.DB.Running()
	err := c.reconcileConfig(ctx, sw, nil, running)
	c.DB.MarkConverged(pid, err)
	return err
}

// reconcileConfig runs datapath/Linux Reconcile plus persisted LocalSettings
// (api/gnmi directives from network.conf) so every convergence path --
// ReconcileOnce, the Run()/waitAndConverge daemon loop, and live Apply/Rollback
// -- stays identical. When prevCfg is non-nil, keys removed from LocalSettings
// are unset so Apply and Rollback converge cleanly.
func (c *Controller) reconcileConfig(ctx context.Context, sw SwitchClient, prevCfg, nextCfg *Config) error {
	err := Reconcile(ctx, sw, c.opts.NetOps, nextCfg, c.opts.Log)
	if c.opts.SetSetting == nil {
		return err
	}
	merged := map[string]string{}
	if prevCfg != nil {
		for k := range prevCfg.LocalSettings {
			merged[k] = "" // removed -> unset unless re-added below
		}
	}
	if nextCfg != nil {
		for k, v := range nextCfg.LocalSettings {
			merged[k] = v
		}
	}
	if len(merged) > 0 {
		if serr := applyLocalSettings(merged, c.opts.SetSetting); serr != nil {
			err = errors.Join(err, serr)
		}
	}
	return err
}

func applyLocalSettings(settings map[string]string, set func(string, *string) error) error {
	keys := make([]string, 0, len(settings))
	for k := range settings {
		keys = append(keys, k)
	}
	sort.Strings(keys)
	var errs []error
	for _, k := range keys {
		v := settings[k]
		var ptr *string
		if v != "" {
			val := v
			ptr = &val
		}
		if err := set(k, ptr); err != nil {
			errs = append(errs, fmt.Errorf("setting %s: %w", k, err))
		}
	}
	return errors.Join(errs...)
}

// Run performs initial convergence, watches for nosd restarts (replaying
// Running state when nosd's PID changes), and runs a periodic self-heal pass
// (level-triggered Linux VRFs/ifaces/routes + silent ASIC reset detection).
func (c *Controller) Run(ctx context.Context) error {
	if c.opts.ConfigPath != "" {
		if err := c.LoadFromDisk(); err != nil && !os.IsNotExist(err) {
			fmt.Fprintf(c.opts.Log, "controller: load %s: %v\n", c.opts.ConfigPath, err)
		}
	}

	// Bring up Linux-only interfaces (eth0, lo, VRFs) immediately even if nosd
	// is still initializing its ASIC.
	if err := Reconcile(ctx, nil, c.opts.NetOps, c.DB.Running(), c.opts.Log); err != nil {
		fmt.Fprintf(c.opts.Log, "controller: early linux pass: %v\n", err)
	}

	// Wait for nosd to accept connections, then do initial full pass.
	lastPID := 0
	c.waitAndConverge(ctx, &lastPID)

	pollTick := time.NewTicker(c.opts.PollEvery)
	defer pollTick.Stop()
	healTick := time.NewTicker(c.opts.SelfHealEvery)
	defer healTick.Stop()
	for {
		select {
		case <-ctx.Done():
			return nil
		case <-pollTick.C:
			curPID := c.opts.ProbeNosd()
			if curPID == 0 || curPID == lastPID {
				continue
			}
			fmt.Fprintf(c.opts.Log, "controller: nosd restarted (pid %d -> %d), replaying running state\n", lastPID, curPID)
			c.waitAndConverge(ctx, &lastPID)
		case <-healTick.C:
			c.selfHealPass(ctx, &lastPID)
		}
	}
}

// selfHealPass keeps Linux kernel state (VRFs/ifaces/routes) level-triggered
// and detects silent ASIC resets (e.g. FM6000 self-reset while nosd keeps its
// PID) by checking whether configured VLANs vanished from the datapath.
func (c *Controller) selfHealPass(ctx context.Context, lastPID *int) {
	c.txMu.Lock()
	cfg := c.DB.Running()
	if err := Reconcile(ctx, nil, c.opts.NetOps, cfg, c.opts.Log); err != nil {
		fmt.Fprintf(c.opts.Log, "controller: self-heal linux pass: %v\n", err)
	}
	needReplay := false
	if c.opts.DialSwitch != nil && len(cfg.VLANs) > 0 {
		if sw, closer, err := c.opts.DialSwitch(); err == nil {
			vlans, verr := sw.VLANs()
			if closer != nil {
				_ = closer.Close()
			}
			if verr == nil && len(vlans) == 0 {
				needReplay = true
			}
		}
	}
	c.txMu.Unlock()
	if needReplay {
		fmt.Fprintf(c.opts.Log, "controller: datapath lost configured VLANs (silent ASIC reset), replaying running state\n")
		c.waitAndConverge(ctx, lastPID)
	}
}

func (c *Controller) waitAndConverge(ctx context.Context, lastPID *int) {
	for {
		if ctx.Err() != nil {
			return
		}
		if c.opts.DialSwitch == nil {
			c.txMu.Lock()
			_ = c.ReconcileOnce(ctx)
			*lastPID = c.opts.ProbeNosd()
			c.txMu.Unlock()
			return
		}
		c.txMu.Lock()
		sw, closer, err := c.opts.DialSwitch()
		if err == nil {
			pid := c.opts.ProbeNosd()
			rerr := c.reconcileConfig(ctx, sw, nil, c.DB.Running())
			if closer != nil {
				_ = closer.Close()
			}
			c.DB.MarkConverged(pid, rerr)
			*lastPID = pid
			c.txMu.Unlock()
			return
		}
		c.txMu.Unlock()
		select {
		case <-ctx.Done():
			return
		case <-time.After(1 * time.Second):
		}
	}
}
