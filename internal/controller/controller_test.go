/* SPDX-License-Identifier: Apache-2.0 */

package controller

import (
	"bytes"
	"context"
	"errors"
	"io"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/salvaged-silicon/nosaic-switch/internal/nosd/mem"
)

type fakeNetOps struct {
	mu      sync.Mutex
	loUp    int
	vrfs    []VRFConfig
	bridges []string
	dummies []string
	ifaces  []IfaceConfig
	routes  []RouteConfig
}

func (f *fakeNetOps) EnsureLoopbackUp() error {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.loUp++
	return nil
}

func (f *fakeNetOps) EnsureVRF(name string, table int) error {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.vrfs = append(f.vrfs, VRFConfig{Name: name, Table: table})
	return nil
}

func (f *fakeNetOps) EnsureBridge(name, _ string) error {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.bridges = append(f.bridges, name)
	return nil
}

func (f *fakeNetOps) EnsureDummy(name, _ string) error {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.dummies = append(f.dummies, name)
	return nil
}

func (f *fakeNetOps) EnslaveAndUp(_, _ string) error { return nil }

func (f *fakeNetOps) ConfigureIface(ic IfaceConfig) error {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.ifaces = append(f.ifaces, ic)
	return nil
}

func (f *fakeNetOps) EnsureRoute(rc RouteConfig) error {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.routes = append(f.routes, rc)
	return nil
}

func TestParseNetworkConf(t *testing.T) {
	raw := `
# Example switch config
vrf mgmt table 1001
vrf tenant-a table 100
iface eth0 10.60.186.43/16 vrf mgmt
iface lo 10.255.0.1/32
route default via 10.60.0.1 dev eth0 table 1001
mac aging 600
lacp system-priority 16384
lag po1 lacp swp31,swp32
lag po11 lacp swp1 mlag 11 rate slow mode passive port-priority 128
mlag on peer-link po1 peer-address 10.60.186.42 priority 1000 reload-delay 60
stp on priority 57344
stp port po11 edge bpdu-guard
vlan 700
vlan 1201
svi 700
switchport po1 trunk 700,1201
switchport swp5 access 700
gateway mac 00:00:5e:00:01:05
gateway add vlan700 10.70.0.1/24
interface swp7 down
interface swp1 mtu 9000
lldp eth0 on
vxlan vtep 10.255.0.1
vxlan vni 10700 vlan 700
vxlan vni 50100 vrf tenant-a vlan 1400
bogus line here
`
	cfg, warns := ParseNetworkConf(raw)
	if len(warns) != 1 {
		t.Fatalf("expected 1 warning for bogus line, got %d: %v", len(warns), warns)
	}
	if len(cfg.VRFs) != 2 || cfg.VRFs[1].Name != "tenant-a" || cfg.VRFs[1].Table != 100 {
		t.Fatalf("unexpected VRFs: %+v", cfg.VRFs)
	}
	if len(cfg.Ifaces) != 2 || cfg.Ifaces[0].VRF != "mgmt" {
		t.Fatalf("unexpected Ifaces: %+v", cfg.Ifaces)
	}
	if len(cfg.Routes) != 1 || cfg.Routes[0].Table != 1001 {
		t.Fatalf("unexpected Routes: %+v", cfg.Routes)
	}
	if cfg.MACAging == nil || *cfg.MACAging != 600 {
		t.Fatalf("unexpected MACAging: %v", cfg.MACAging)
	}
	if len(cfg.LAGs) != 2 || cfg.LAGs[1].MLAG != 11 || !cfg.LAGs[1].Options.Passive {
		t.Fatalf("unexpected LAGs: %+v", cfg.LAGs)
	}
	if cfg.MLAG == nil || !cfg.MLAG.Enabled || cfg.MLAG.ReloadDelay != 60 {
		t.Fatalf("unexpected MLAG: %+v", cfg.MLAG)
	}
	if cfg.STP == nil || !cfg.STP.Enabled || cfg.STP.Priority != 57344 || len(cfg.STPPorts) != 1 || !cfg.STPPorts[0].BPDUGuard {
		t.Fatalf("unexpected STP: %+v %+v", cfg.STP, cfg.STPPorts)
	}
	if len(cfg.VLANs) != 2 || len(cfg.SVIs) != 1 || len(cfg.Switchports) != 2 {
		t.Fatalf("unexpected VLAN/SVI/Switchports: %+v %+v %+v", cfg.VLANs, cfg.SVIs, cfg.Switchports)
	}
	if cfg.GatewayMAC != "00:00:5e:00:01:05" || len(cfg.Gateways) != 1 {
		t.Fatalf("unexpected Gateways: %q %+v", cfg.GatewayMAC, cfg.Gateways)
	}
	if len(cfg.Interfaces) != 2 || cfg.Interfaces[0].AdminUp == nil || *cfg.Interfaces[0].AdminUp || cfg.Interfaces[1].MTU != 9000 {
		t.Fatalf("unexpected Interfaces: %+v", cfg.Interfaces)
	}
	if len(cfg.LLDPPorts) != 1 || !cfg.LLDPPorts[0].Enabled {
		t.Fatalf("unexpected LLDP: %+v", cfg.LLDPPorts)
	}
	if cfg.VXLANVTEP != "10.255.0.1" || len(cfg.VXLANVNIs) != 2 || !cfg.VXLANVNIs[1].L3 {
		t.Fatalf("unexpected VXLAN: %q %+v", cfg.VXLANVTEP, cfg.VXLANVNIs)
	}
}

func TestStateDBIsolation(t *testing.T) {
	db := NewStateDB()
	cfg, _ := ParseNetworkConf("vlan 100\n")
	db.LoadStartup(cfg)

	run := db.Running()
	run.VLANs = append(run.VLANs, 200)
	db.SetRunning(run)

	if len(db.Startup().VLANs) != 1 {
		t.Fatalf("startup mutated when running changed: %+v", db.Startup().VLANs)
	}
	if len(db.Running().VLANs) != 2 {
		t.Fatalf("running did not retain vlan 200: %+v", db.Running().VLANs)
	}
}

func newMemSwitch() *mem.Switch {
	return mem.New(mem.Config{Ports: 4, Caps: mem.DefaultCaps()})
}

func TestReconcileAgainstMemSwitch(t *testing.T) {
	sw := newMemSwitch()
	netOps := &fakeNetOps{}

	cfg, _ := ParseNetworkConf(`
vrf tenant-a table 100
iface eth0 10.0.0.1/24
route default via 10.0.0.254 dev eth0
mac aging 450
lag po1 lacp swp1,swp2
stp on priority 32768
vlan 100
vlan 200
svi 100
switchport po1 trunk 100,200
switchport swp3 access 100
interface swp3 mtu 9000
`)
	var log bytes.Buffer
	if err := Reconcile(context.Background(), sw, netOps, cfg, &log); err != nil {
		t.Fatalf("reconcile failed: %v\nlog:\n%s", err, log.String())
	}

	vlans, err := sw.VLANs()
	if err != nil {
		t.Fatal(err)
	}
	if len(vlans) != 2 {
		t.Fatalf("expected 2 VLANs, got %d", len(vlans))
	}
	st, err := sw.PortStatus("swp3")
	if err != nil || st.MTU != 9000 {
		t.Fatalf("expected swp3 MTU 9000, got %+v (err=%v)", st, err)
	}
	if netOps.loUp == 0 || len(netOps.vrfs) != 1 || len(netOps.ifaces) != 1 || len(netOps.routes) != 1 {
		t.Fatalf("unexpected netOps calls: %+v", netOps)
	}
}

func TestControllerReplaysRunningOnNosdRestart(t *testing.T) {
	dir := t.TempDir()
	confPath := filepath.Join(dir, "network.conf")
	if err := os.WriteFile(confPath, []byte("vlan 100\nswitchport swp1 access 100\n"), 0o644); err != nil {
		t.Fatal(err)
	}

	var curPID atomic.Int32
	curPID.Store(100)
	var swMu sync.Mutex
	curSw := newMemSwitch()

	netOps := &fakeNetOps{}
	var log bytes.Buffer
	ctrl := New(Options{
		ConfigPath: confPath,
		DialSwitch: func() (SwitchClient, io.Closer, error) {
			swMu.Lock()
			defer swMu.Unlock()
			return curSw, nil, nil
		},
		NetOps:    netOps,
		ProbeNosd: func() int { return int(curPID.Load()) },
		PollEvery: 20 * time.Millisecond,
		Log:       &log,
	})

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	done := make(chan error, 1)
	go func() { done <- ctrl.Run(ctx) }()

	// Wait for initial convergence on PID 100.
	deadline := time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		if ctrl.DB.Status().Reconciles >= 1 {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	if st := ctrl.DB.Status(); !st.Converged || st.LastNosdPID != 100 {
		t.Fatalf("initial convergence failed: %+v", st)
	}

	// Simulate an unsaved live edit in Running state; wait multiple poll ticks
	// and confirm no redundant reconcile fires while nosd PID stays 100.
	run := ctrl.DB.Running()
	run.VLANs = append(run.VLANs, 200)
	ctrl.DB.SetRunning(run)
	time.Sleep(80 * time.Millisecond)
	if got := ctrl.DB.Status().Reconciles; got != 1 {
		t.Fatalf("expected 1 reconcile while nosd stayed healthy, got %d", got)
	}

	// Simulate nosd crash & restart with a fresh blank switch and new PID 200.
	swMu.Lock()
	curSw = newMemSwitch()
	swMu.Unlock()
	curPID.Store(200)

	deadline = time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		if ctrl.DB.Status().LastNosdPID == 200 {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	if st := ctrl.DB.Status(); st.LastNosdPID != 200 || st.Reconciles != 2 {
		t.Fatalf("expected replay on nosd restart (pid 200, reconciles 2), got %+v", st)
	}

	// Verify the fresh restarted nosd received Running state (both VLAN 100 and unsaved VLAN 200).
	swMu.Lock()
	vlans, err := curSw.VLANs()
	swMu.Unlock()
	if err != nil || len(vlans) != 2 {
		t.Fatalf("expected restarted nosd to have 2 VLANs (100+200), got %+v (err=%v)", vlans, err)
	}

	cancel()
	<-done
}

func TestRouteVRFResolutionAndTunnelAndErrors(t *testing.T) {
	// 1. route ... vrf <name> resolves table from preceding vrf directive.
	cfg, warns := ParseNetworkConf(`
vrf mgmt table 1001
route default via 10.10.32.1 vrf mgmt
vlan 200
switchport swp1 tunnel 200
`)
	if len(warns) != 0 {
		t.Fatalf("unexpected warnings: %v", warns)
	}
	if len(cfg.Routes) != 1 || cfg.Routes[0].VRF != "mgmt" || cfg.Routes[0].Table != 1001 {
		t.Fatalf("route vrf mgmt did not resolve table 1001: %+v", cfg.Routes)
	}

	// 2. QinQ tunnel switchport uses (port, svid, cvid) parameter order cleanly.
	sw := newMemSwitch()
	if err := Reconcile(context.Background(), sw, &fakeNetOps{}, cfg, io.Discard); err != nil {
		t.Fatalf("reconcile with switchport tunnel failed: %v", err)
	}

	// 3. Malformed gateway prefix is recorded as an error, not silently dropped.
	badGW, _ := ParseNetworkConf("gateway add vlan10 10.0.0.1/330\n")
	if err := Reconcile(context.Background(), sw, &fakeNetOps{}, badGW, io.Discard); err == nil || !strings.Contains(err.Error(), "invalid prefix") {
		t.Fatalf("expected malformed gateway prefix error, got: %v", err)
	}

	// 4. ReconcileOnce propagates DialSwitch failure and marks Converged=false.
	ctrl := New(Options{
		DialSwitch: func() (SwitchClient, io.Closer, error) {
			return nil, nil, errors.New("nosd socket refused")
		},
		NetOps:    &fakeNetOps{},
		ProbeNosd: func() int { return 0 },
		Log:       io.Discard,
	})
	ctrl.DB.LoadStartup(cfg)
	if err := ctrl.ReconcileOnce(context.Background()); err == nil || !strings.Contains(err.Error(), "nosd socket refused") {
		t.Fatalf("expected DialSwitch error from ReconcileOnce, got: %v", err)
	}
	if st := ctrl.DB.Status(); st.Converged {
		t.Fatalf("expected Converged=false after DialSwitch error, got %+v", st)
	}
}

func TestParseAndApplyLocalSettings(t *testing.T) {
	cfg, warns := ParseNetworkConf(`
api listen 0.0.0.0:8443
api vrf mgmt
api tls cert /mnt/data/secrets/api/server.crt key /mnt/data/secrets/api/server.key
api tls client-ca /mnt/data/secrets/api/ca.crt
api insecure off
gnmi listen 0.0.0.0:9339
`)
	if len(warns) != 0 {
		t.Fatalf("unexpected warnings: %v", warns)
	}
	applied := map[string]string{}
	ctrl := New(Options{
		NetOps:    &fakeNetOps{},
		ProbeNosd: func() int { return 0 },
		SetSetting: func(name string, val *string) error {
			if val == nil {
				applied[name] = "<unset>"
			} else {
				applied[name] = *val
			}
			return nil
		},
		Log: io.Discard,
	})
	ctrl.DB.LoadStartup(cfg)
	if err := ctrl.ReconcileOnce(context.Background()); err != nil {
		t.Fatalf("ReconcileOnce: %v", err)
	}
	want := map[string]string{
		"api_listen":        "0.0.0.0:8443",
		"api_vrf":           "mgmt",
		"api_tls_cert":      "/mnt/data/secrets/api/server.crt",
		"api_tls_key":       "/mnt/data/secrets/api/server.key",
		"api_tls_client_ca": "/mnt/data/secrets/api/ca.crt",
		"api_insecure":      "false",
		"gnmi_listen":       "0.0.0.0:9339",
	}
	for k, w := range want {
		if applied[k] != w {
			t.Errorf("setting %s = %q, want %q", k, applied[k], w)
		}
	}

	// Verify the real daemon convergence path (waitAndConverge with DialSwitch)
	// and live Apply() both apply LocalSettings and unset removed keys.
	applied = map[string]string{}
	sw := newMemSwitch()
	daemonCtrl := New(Options{
		DialSwitch: func() (SwitchClient, io.Closer, error) { return sw, nil, nil },
		NetOps:     &fakeNetOps{},
		ProbeNosd:  func() int { return 1234 },
		SetSetting: func(name string, val *string) error {
			if val == nil {
				applied[name] = "<unset>"
			} else {
				applied[name] = *val
			}
			return nil
		},
		Log: io.Discard,
	})
	daemonCtrl.DB.LoadStartup(cfg)
	lastPID := 0
	daemonCtrl.waitAndConverge(context.Background(), &lastPID)
	if applied["api_listen"] != "0.0.0.0:8443" || applied["api_vrf"] != "mgmt" {
		t.Fatalf("waitAndConverge did not apply LocalSettings: %+v", applied)
	}

	// Live Apply removing api vrf and updating api listen must update listen and unset vrf.
	applied = map[string]string{}
	if _, err := daemonCtrl.Apply(context.Background(), ApplyRequest{
		NetworkConf: "api listen 0.0.0.0:9443\n",
	}); err != nil {
		t.Fatalf("Apply: %v", err)
	}
	if applied["api_listen"] != "0.0.0.0:9443" || applied["api_vrf"] != "<unset>" {
		t.Fatalf("Apply did not update/unset LocalSettings: %+v", applied)
	}
}
