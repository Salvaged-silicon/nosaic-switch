/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"net/http/httptest"
	"path/filepath"
	"testing"
	"time"

	"connectrpc.com/connect"

	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1"
	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1/mgmtv1connect"
	nosdclient "github.com/salvaged-silicon/nosaic-switch/internal/nosd/client"
	"github.com/salvaged-silicon/nosaic-switch/internal/nosd/mem"
	nosdserver "github.com/salvaged-silicon/nosaic-switch/internal/nosd/server"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

type fakeLLDPPartialSwitch struct {
	switchapi.Switch
	fdbEntries    []switchapi.FDBEntry
	fdbPartial    bool
	nbrs          []nosdclient.LLDPNeighbor
	lldpCfg       nosdclient.LLDPConfig
	lastIface     string
	lastEnable    bool
	breakoutCalls map[string]string
}

func (f *fakeLLDPPartialSwitch) SetPortBreakout(name, mode string) error {
	if f.breakoutCalls == nil {
		f.breakoutCalls = map[string]string{}
	}
	f.breakoutCalls[name] = mode
	return nil
}

func (f *fakeLLDPPartialSwitch) FDBPartial() ([]switchapi.FDBEntry, bool, error) {
	return f.fdbEntries, f.fdbPartial, nil
}

func (f *fakeLLDPPartialSwitch) LLDP() ([]nosdclient.LLDPNeighbor, error) {
	return f.nbrs, nil
}

func (f *fakeLLDPPartialSwitch) LLDPConfig() (nosdclient.LLDPConfig, error) {
	return f.lldpCfg, nil
}

func (f *fakeLLDPPartialSwitch) SetLLDP(iface string, enabled bool) error {
	f.lastIface = iface
	f.lastEnable = enabled
	if iface == "" {
		f.lldpCfg.Enabled = enabled
	}
	return nil
}

func authReq[T any](msg *T, tok string) *connect.Request[T] {
	r := connect.NewRequest(msg)
	r.Header().Set("Authorization", "Bearer "+tok)
	return r
}

func TestL2ServicesCRUDRolesAndValidation(t *testing.T) {
	caps := mem.DefaultCaps()
	caps.Breakout = true
	base := mem.New(mem.Config{Ports: 6, Caps: caps})
	sw := &fakeLLDPPartialSwitch{
		Switch: base,
		fdbEntries: []switchapi.FDBEntry{
			{MAC: "02:00:00:00:00:01", VLAN: 10, Port: "swp1", Static: true},
		},
		fdbPartial: true,
		nbrs: []nosdclient.LLDPNeighbor{
			{Local: "swp1", Chassis: "00:11:22:33:44:55", Port: "eth1", SysName: "spine-01", Mgmt: "10.0.0.1", TTL: 120},
		},
		lldpCfg: nosdclient.LLDPConfig{Enabled: true, Eth0: true, Disabled: []string{"swp6"}},
	}

	tokens := NewTokenStore(filepath.Join(t.TempDir(), "tokens"))
	adminTok, _, err := tokens.Add("ops", RoleAdmin)
	if err != nil {
		t.Fatal(err)
	}
	viewerTok, _, err := tokens.Add("mon", RoleViewer)
	if err != nil {
		t.Fatal(err)
	}

	srv := NewServer(AuthConfig{Tokens: tokens})
	RegisterPhase1(srv, Phase1Deps{System: SystemDeps{Switch: sw}})
	ts := httptest.NewServer(srv.Handler())
	defer ts.Close()

	ctx := context.Background()
	portCli := mgmtv1connect.NewPortServiceClient(ts.Client(), ts.URL)
	vlanCli := mgmtv1connect.NewVLANServiceClient(ts.Client(), ts.URL)
	lagCli := mgmtv1connect.NewLAGServiceClient(ts.Client(), ts.URL)
	macCli := mgmtv1connect.NewMACServiceClient(ts.Client(), ts.URL)
	lldpCli := mgmtv1connect.NewLLDPServiceClient(ts.Client(), ts.URL)

	// --- Viewer refused on every write RPC ---
	writeChecks := []struct {
		name string
		call func() error
	}{
		{"SetPortAdmin", func() error {
			_, err := portCli.SetPortAdmin(ctx, authReq(&mgmtv1.SetPortAdminRequest{Name: "swp1", Up: true}, viewerTok))
			return err
		}},
		{"SetPortMTU", func() error {
			_, err := portCli.SetPortMTU(ctx, authReq(&mgmtv1.SetPortMTURequest{Name: "swp1", Mtu: 9000}, viewerTok))
			return err
		}},
		{"SetPortBreakout", func() error {
			_, err := portCli.SetPortBreakout(ctx, authReq(&mgmtv1.SetPortBreakoutRequest{Name: "swp1", Mode: "4x10g"}, viewerTok))
			return err
		}},
		{"AddVLAN", func() error {
			_, err := vlanCli.AddVLAN(ctx, authReq(&mgmtv1.AddVLANRequest{Vid: 10}, viewerTok))
			return err
		}},
		{"DeleteVLAN", func() error {
			_, err := vlanCli.DeleteVLAN(ctx, authReq(&mgmtv1.DeleteVLANRequest{Vid: 10}, viewerTok))
			return err
		}},
		{"SetPortVLAN", func() error {
			_, err := vlanCli.SetPortVLAN(ctx, authReq(&mgmtv1.SetPortVLANRequest{Port: "swp1", Vid: 10}, viewerTok))
			return err
		}},
		{"DeletePortVLAN", func() error {
			_, err := vlanCli.DeletePortVLAN(ctx, authReq(&mgmtv1.DeletePortVLANRequest{Port: "swp1", Vid: 10}, viewerTok))
			return err
		}},
		{"SetPortTunnel", func() error {
			_, err := vlanCli.SetPortTunnel(ctx, authReq(&mgmtv1.SetPortTunnelRequest{Port: "swp1", Svid: 100}, viewerTok))
			return err
		}},
		{"SetPortTPID", func() error {
			_, err := vlanCli.SetPortTPID(ctx, authReq(&mgmtv1.SetPortTPIDRequest{Port: "swp1", Tpid: 0x88a8}, viewerTok))
			return err
		}},
		{"AddSVI", func() error {
			_, err := vlanCli.AddSVI(ctx, authReq(&mgmtv1.AddSVIRequest{Vid: 10}, viewerTok))
			return err
		}},
		{"DeleteSVI", func() error {
			_, err := vlanCli.DeleteSVI(ctx, authReq(&mgmtv1.DeleteSVIRequest{Vid: 10}, viewerTok))
			return err
		}},
		{"AddLAG", func() error {
			_, err := lagCli.AddLAG(ctx, authReq(&mgmtv1.AddLAGRequest{Name: "po1", Lacp: true}, viewerTok))
			return err
		}},
		{"DeleteLAG", func() error {
			_, err := lagCli.DeleteLAG(ctx, authReq(&mgmtv1.DeleteLAGRequest{Name: "po1"}, viewerTok))
			return err
		}},
		{"SetLAGMembers", func() error {
			_, err := lagCli.SetLAGMembers(ctx, authReq(&mgmtv1.SetLAGMembersRequest{Name: "po1", Ports: []string{"swp3"}}, viewerTok))
			return err
		}},
		{"SetLAGOptions", func() error {
			_, err := lagCli.SetLAGOptions(ctx, authReq(&mgmtv1.SetLAGOptionsRequest{Name: "po1", Options: &mgmtv1.LAGOptions{Rate: "slow"}}, viewerTok))
			return err
		}},
		{"SetLACPSystemPriority", func() error {
			_, err := lagCli.SetLACPSystemPriority(ctx, authReq(&mgmtv1.SetLACPSystemPriorityRequest{Priority: 4096}, viewerTok))
			return err
		}},
		{"SetMACAging", func() error {
			_, err := macCli.SetMACAging(ctx, authReq(&mgmtv1.SetMACAgingRequest{Seconds: 600}, viewerTok))
			return err
		}},
		{"SetLLDP", func() error {
			_, err := lldpCli.SetLLDP(ctx, authReq(&mgmtv1.SetLLDPRequest{Enabled: false}, viewerTok))
			return err
		}},
	}
	for _, tc := range writeChecks {
		if err := tc.call(); connect.CodeOf(err) != connect.CodePermissionDenied {
			t.Fatalf("viewer %s: code = %v, want PermissionDenied", tc.name, connect.CodeOf(err))
		}
	}

	// --- Port writes ---
	if _, err := portCli.SetPortAdmin(ctx, authReq(&mgmtv1.SetPortAdminRequest{Name: "swp1", Up: true}, adminTok)); err != nil {
		t.Fatalf("SetPortAdmin: %v", err)
	}
	if _, err := portCli.SetPortMTU(ctx, authReq(&mgmtv1.SetPortMTURequest{Name: "swp1", Mtu: 9000}, adminTok)); err != nil {
		t.Fatalf("SetPortMTU: %v", err)
	}
	if _, err := portCli.SetPortMTU(ctx, authReq(&mgmtv1.SetPortMTURequest{Name: "swp1", Mtu: 0}, adminTok)); connect.CodeOf(err) != connect.CodeInvalidArgument {
		t.Fatalf("SetPortMTU(0) code = %v, want InvalidArgument", connect.CodeOf(err))
	}
	if _, err := portCli.SetPortBreakout(ctx, authReq(&mgmtv1.SetPortBreakoutRequest{Name: "swp1", Mode: "4x10g"}, adminTok)); err != nil {
		t.Fatalf("SetPortBreakout: %v", err)
	}
	if sw.breakoutCalls["swp1"] != "4x10g" {
		t.Fatalf("breakoutCalls[swp1] = %q, want 4x10g", sw.breakoutCalls["swp1"])
	}
	gotPort, err := portCli.GetPort(ctx, authReq(&mgmtv1.GetPortRequest{Name: "swp1"}, viewerTok))
	if err != nil || !gotPort.Msg.GetPort().GetAdminUp() || gotPort.Msg.GetPort().GetMtu() != 9000 {
		t.Fatalf("GetPort(swp1) = (%+v, %v)", gotPort.Msg.GetPort(), err)
	}

	// --- VLAN / SVI / QinQ CRUD ---
	if _, err := vlanCli.AddVLAN(ctx, authReq(&mgmtv1.AddVLANRequest{Vid: 0}, adminTok)); connect.CodeOf(err) != connect.CodeInvalidArgument {
		t.Fatalf("AddVLAN(0) code = %v, want InvalidArgument", connect.CodeOf(err))
	}
	for _, vid := range []int32{10, 100, 200} {
		if _, err := vlanCli.AddVLAN(ctx, authReq(&mgmtv1.AddVLANRequest{Vid: vid}, adminTok)); err != nil {
			t.Fatalf("AddVLAN(%d): %v", vid, err)
		}
	}
	if _, err := vlanCli.SetPortVLAN(ctx, authReq(&mgmtv1.SetPortVLANRequest{Port: "swp1", Vid: 10, Tagged: false}, adminTok)); err != nil {
		t.Fatalf("SetPortVLAN: %v", err)
	}
	if _, err := vlanCli.AddSVI(ctx, authReq(&mgmtv1.AddSVIRequest{Vid: 10}, adminTok)); err != nil {
		t.Fatalf("AddSVI: %v", err)
	}
	if _, err := vlanCli.SetPortTunnel(ctx, authReq(&mgmtv1.SetPortTunnelRequest{Port: "swp2", Svid: 100, Cvid: 200}, adminTok)); err != nil {
		t.Fatalf("SetPortTunnel: %v", err)
	}
	if _, err := vlanCli.SetPortTPID(ctx, authReq(&mgmtv1.SetPortTPIDRequest{Port: "swp1", Tpid: 0x88a8}, adminTok)); err != nil {
		t.Fatalf("SetPortTPID: %v", err)
	}
	vlansResp, err := vlanCli.ListVLANs(ctx, authReq(&mgmtv1.ListVLANsRequest{}, viewerTok))
	if err != nil || len(vlansResp.Msg.GetVlans()) != 3 {
		t.Fatalf("ListVLANs = (%d, %v), want 3", len(vlansResp.Msg.GetVlans()), err)
	}
	if _, err := vlanCli.DeleteSVI(ctx, authReq(&mgmtv1.DeleteSVIRequest{Vid: 10}, adminTok)); err != nil {
		t.Fatalf("DeleteSVI: %v", err)
	}
	if _, err := vlanCli.DeletePortVLAN(ctx, authReq(&mgmtv1.DeletePortVLANRequest{Port: "swp1", Vid: 10}, adminTok)); err != nil {
		t.Fatalf("DeletePortVLAN: %v", err)
	}
	if _, err := vlanCli.DeleteVLAN(ctx, authReq(&mgmtv1.DeleteVLANRequest{Vid: 10}, adminTok)); err != nil {
		t.Fatalf("DeleteVLAN: %v", err)
	}

	// --- LAG / LACP CRUD ---
	if _, err := lagCli.AddLAG(ctx, authReq(&mgmtv1.AddLAGRequest{Name: "po1", Lacp: true}, adminTok)); err != nil {
		t.Fatalf("AddLAG: %v", err)
	}
	if _, err := lagCli.SetLAGMembers(ctx, authReq(&mgmtv1.SetLAGMembersRequest{Name: "po1", Ports: []string{"swp3", "swp4"}}, adminTok)); err != nil {
		t.Fatalf("SetLAGMembers: %v", err)
	}
	if _, err := lagCli.SetLAGOptions(ctx, authReq(&mgmtv1.SetLAGOptionsRequest{
		Name:    "po1",
		Options: &mgmtv1.LAGOptions{Rate: "slow", Passive: true, PortPriority: 100},
	}, adminTok)); err != nil {
		t.Fatalf("SetLAGOptions: %v", err)
	}
	if _, err := lagCli.SetLACPSystemPriority(ctx, authReq(&mgmtv1.SetLACPSystemPriorityRequest{Priority: 4096}, adminTok)); err != nil {
		t.Fatalf("SetLACPSystemPriority: %v", err)
	}
	lagsResp, err := lagCli.ListLAGs(ctx, authReq(&mgmtv1.ListLAGsRequest{}, viewerTok))
	if err != nil || len(lagsResp.Msg.GetLags()) != 1 {
		t.Fatalf("ListLAGs = (%+v, %v)", lagsResp.Msg.GetLags(), err)
	}
	g := lagsResp.Msg.GetLags()[0]
	if g.GetName() != "po1" || !g.GetLacp() || len(g.GetMembers()) != 2 || g.GetOptions().GetRate() != "slow" || !g.GetOptions().GetPassive() || g.GetSystemPriority() != 4096 {
		t.Fatalf("unexpected LAG state: %+v", g)
	}
	if _, err := lagCli.DeleteLAG(ctx, authReq(&mgmtv1.DeleteLAGRequest{Name: "po1"}, adminTok)); err != nil {
		t.Fatalf("DeleteLAG: %v", err)
	}

	// --- MAC / FDB & Aging ---
	fdbResp, err := macCli.ListFDB(ctx, authReq(&mgmtv1.ListFDBRequest{}, viewerTok))
	if err != nil || !fdbResp.Msg.GetPartial() || len(fdbResp.Msg.GetEntries()) != 1 {
		t.Fatalf("ListFDB = (%+v, %v)", fdbResp.Msg, err)
	}
	if _, err := macCli.SetMACAging(ctx, authReq(&mgmtv1.SetMACAgingRequest{Seconds: 5}, adminTok)); connect.CodeOf(err) != connect.CodeInvalidArgument {
		t.Fatalf("SetMACAging(5) code = %v, want InvalidArgument", connect.CodeOf(err))
	}
	if _, err := macCli.SetMACAging(ctx, authReq(&mgmtv1.SetMACAgingRequest{Seconds: 600}, adminTok)); err != nil {
		t.Fatalf("SetMACAging(600): %v", err)
	}
	ageResp, err := macCli.GetMACAging(ctx, authReq(&mgmtv1.GetMACAgingRequest{}, viewerTok))
	if err != nil || ageResp.Msg.GetSeconds() != 600 {
		t.Fatalf("GetMACAging = (%+v, %v)", ageResp.Msg, err)
	}

	// --- LLDP ---
	nbrResp, err := lldpCli.ListLLDPNeighbors(ctx, authReq(&mgmtv1.ListLLDPNeighborsRequest{}, viewerTok))
	if err != nil || len(nbrResp.Msg.GetNeighbors()) != 1 || nbrResp.Msg.GetNeighbors()[0].GetSysName() != "spine-01" {
		t.Fatalf("ListLLDPNeighbors = (%+v, %v)", nbrResp.Msg, err)
	}
	cfgResp, err := lldpCli.GetLLDPConfig(ctx, authReq(&mgmtv1.GetLLDPConfigRequest{}, viewerTok))
	if err != nil || !cfgResp.Msg.GetEnabled() || !cfgResp.Msg.GetEth0() {
		t.Fatalf("GetLLDPConfig = (%+v, %v)", cfgResp.Msg, err)
	}
	if _, err := lldpCli.SetLLDP(ctx, authReq(&mgmtv1.SetLLDPRequest{Iface: "swp1", Enabled: false}, adminTok)); err != nil {
		t.Fatalf("SetLLDP: %v", err)
	}
	if sw.lastIface != "swp1" || sw.lastEnable {
		t.Fatalf("SetLLDP did not reach backend: iface=%q enabled=%v", sw.lastIface, sw.lastEnable)
	}
}

// Verify unsupported features on virt-like caps (QinQ=false, Breakout=false,
// no LLDP) return connect.CodeUnimplemented across a real nosd Unix socket.
func TestL2UnsupportedCapsOverNosdSocket(t *testing.T) {
	caps := mem.DefaultCaps()
	caps.QinQ = false
	caps.Breakout = false
	caps.MACAging = false
	caps.L2Learning = false
	caps.LACP = false
	sw := mem.New(mem.Config{Ports: 4, Caps: caps})
	sock := filepath.Join(t.TempDir(), "nosd.sock")
	go func() { _ = nosdserver.New(sw, nil).Listen(sock) }()

	var c *nosdclient.Client
	deadline := time.Now().Add(5 * time.Second)
	for {
		var err error
		c, err = nosdclient.Dial(sock)
		if err == nil {
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("nosd did not start: %v", err)
		}
		time.Sleep(10 * time.Millisecond)
	}
	defer c.Close()

	srv := NewServer(AuthConfig{Insecure: true})
	RegisterPhase1(srv, Phase1Deps{System: SystemDeps{Switch: c}})
	ts := httptest.NewServer(srv.Handler())
	defer ts.Close()

	ctx := context.Background()
	portCli := mgmtv1connect.NewPortServiceClient(ts.Client(), ts.URL)
	vlanCli := mgmtv1connect.NewVLANServiceClient(ts.Client(), ts.URL)
	lagCli := mgmtv1connect.NewLAGServiceClient(ts.Client(), ts.URL)

	if _, err := vlanCli.AddVLAN(ctx, connect.NewRequest(&mgmtv1.AddVLANRequest{Vid: 100})); err != nil {
		t.Fatalf("AddVLAN(100): %v", err)
	}
	if _, err := vlanCli.SetPortTunnel(ctx, connect.NewRequest(&mgmtv1.SetPortTunnelRequest{Port: "swp1", Svid: 100})); connect.CodeOf(err) != connect.CodeUnimplemented {
		t.Fatalf("SetPortTunnel with QinQ=false: code = %v, want Unimplemented", connect.CodeOf(err))
	}
	if _, err := vlanCli.SetPortTPID(ctx, connect.NewRequest(&mgmtv1.SetPortTPIDRequest{Port: "swp1", Tpid: 0x88a8})); connect.CodeOf(err) != connect.CodeUnimplemented {
		t.Fatalf("SetPortTPID with QinQ=false: code = %v, want Unimplemented", connect.CodeOf(err))
	}
	if _, err := portCli.SetPortBreakout(ctx, connect.NewRequest(&mgmtv1.SetPortBreakoutRequest{Name: "swp1", Mode: "4x10g"})); connect.CodeOf(err) != connect.CodeUnimplemented {
		t.Fatalf("SetPortBreakout with Breakout=false: code = %v, want Unimplemented", connect.CodeOf(err))
	}

	// Static LAG round-trip over Unix socket (LACP=false still allows static LAGs,
	// while LACP system priority, MAC aging, and FDB return Unimplemented).
	macCli := mgmtv1connect.NewMACServiceClient(ts.Client(), ts.URL)
	if _, err := macCli.GetMACAging(ctx, connect.NewRequest(&mgmtv1.GetMACAgingRequest{})); connect.CodeOf(err) != connect.CodeUnimplemented {
		t.Fatalf("GetMACAging with MACAging=false: code = %v, want Unimplemented", connect.CodeOf(err))
	}
	if _, err := macCli.SetMACAging(ctx, connect.NewRequest(&mgmtv1.SetMACAgingRequest{Seconds: 300})); connect.CodeOf(err) != connect.CodeUnimplemented {
		t.Fatalf("SetMACAging with MACAging=false: code = %v, want Unimplemented", connect.CodeOf(err))
	}
	if _, err := macCli.ListFDB(ctx, connect.NewRequest(&mgmtv1.ListFDBRequest{})); connect.CodeOf(err) != connect.CodeUnimplemented {
		t.Fatalf("ListFDB with L2Learning=false: code = %v, want Unimplemented", connect.CodeOf(err))
	}
	if _, err := lagCli.SetLACPSystemPriority(ctx, connect.NewRequest(&mgmtv1.SetLACPSystemPriorityRequest{Priority: 4096})); connect.CodeOf(err) != connect.CodeUnimplemented {
		t.Fatalf("SetLACPSystemPriority with LACP=false: code = %v, want Unimplemented", connect.CodeOf(err))
	}

	if _, err := lagCli.AddLAG(ctx, connect.NewRequest(&mgmtv1.AddLAGRequest{Name: "po1", Lacp: false})); err != nil {
		t.Fatalf("AddLAG over socket: %v", err)
	}
	if _, err := lagCli.SetLAGMembers(ctx, connect.NewRequest(&mgmtv1.SetLAGMembersRequest{Name: "po1", Ports: []string{"swp2", "swp3"}})); err != nil {
		t.Fatalf("SetLAGMembers over socket: %v", err)
	}
	got, err := lagCli.ListLAGs(ctx, connect.NewRequest(&mgmtv1.ListLAGsRequest{}))
	if err != nil || len(got.Msg.GetLags()) != 1 || len(got.Msg.GetLags()[0].GetMembers()) != 2 {
		t.Fatalf("ListLAGs over socket = (%+v, %v)", got.Msg, err)
	}

	// Plain mem switch without LLDP extension returns Unimplemented on LLDPService.
	srvMem := NewServer(AuthConfig{Insecure: true})
	RegisterPhase1(srvMem, Phase1Deps{System: SystemDeps{Switch: sw}})
	tsMem := httptest.NewServer(srvMem.Handler())
	defer tsMem.Close()
	lldpCli := mgmtv1connect.NewLLDPServiceClient(tsMem.Client(), tsMem.URL)
	if _, err := lldpCli.ListLLDPNeighbors(ctx, connect.NewRequest(&mgmtv1.ListLLDPNeighborsRequest{})); connect.CodeOf(err) != connect.CodeUnimplemented {
		t.Fatalf("LLDP on mem switch: code = %v, want Unimplemented", connect.CodeOf(err))
	}
}
