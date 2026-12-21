/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"encoding/binary"
	"fmt"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"connectrpc.com/connect"

	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1"
	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1/mgmtv1connect"
	nosdclient "github.com/salvaged-silicon/nosaic-switch/internal/nosd/client"
	"github.com/salvaged-silicon/nosaic-switch/internal/nosd/mem"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
	"github.com/salvaged-silicon/nosaic-switch/internal/verify"
)

type fakeVerifySwitch struct {
	switchapi.Switch
	asicPorts    []nosdclient.ASICPort
	asicRoutes   []nosdclient.ASICRoute
	routePartial bool
	vxlan        switchapi.VXLANConfig
}

func (f *fakeVerifySwitch) ASICPorts() ([]nosdclient.ASICPort, error) {
	return f.asicPorts, nil
}

func (f *fakeVerifySwitch) ASICRoutes() ([]nosdclient.ASICRoute, bool, error) {
	return f.asicRoutes, f.routePartial, nil
}

func (f *fakeVerifySwitch) VXLAN() (switchapi.VXLANConfig, error) {
	return f.vxlan, nil
}

func TestSystemVerifyPortsRoutesAndDrift(t *testing.T) {
	toHex := func(a, b, c, d byte) string {
		v := binary.NativeEndian.Uint32([]byte{a, b, c, d})
		return fmt.Sprintf("%08X", v)
	}
	procRoute := filepath.Join(t.TempDir(), "route")
	routeText := strings.Join([]string{
		"Iface\tDestination\tGateway\tFlags\tRefCnt\tUse\tMetric\tMask",
		fmt.Sprintf("swp1\t%s\t%s\t0003\t0\t0\t0\t%s", toHex(10, 0, 0, 0), toHex(0, 0, 0, 0), toHex(255, 255, 255, 0)),
		fmt.Sprintf("swp1\t%s\t%s\t0003\t0\t0\t0\t%s", toHex(192, 0, 2, 0), toHex(10, 0, 0, 2), toHex(255, 255, 255, 0)),
		fmt.Sprintf("swp2\t%s\t%s\t0003\t0\t0\t0\t%s", toHex(198, 51, 100, 0), toHex(10, 0, 1, 2), toHex(255, 255, 255, 0)),
	}, "\n") + "\n"
	if err := os.WriteFile(procRoute, []byte(routeText), 0o644); err != nil {
		t.Fatal(err)
	}

	base := mem.New(mem.Config{Ports: 2, Caps: mem.DefaultCaps()})
	if err := base.AddVLAN(10); err != nil {
		t.Fatal(err)
	}
	sw := &fakeVerifySwitch{
		Switch: base,
		asicPorts: []nosdclient.ASICPort{
			{Name: "swp1", Enabled: 1, Link: 1, PVID: 1001, WantVLAN: 1001, STP: 4, CPUMember: 1},
			{Name: "swp2", Enabled: 0, Link: 0, PVID: 1002, WantVLAN: 1002, STP: 4, CPUMember: 1},
		},
		asicRoutes: []nosdclient.ASICRoute{
			{Prefix: "192.0.2.0/24", ECMP: 1},
		},
		routePartial: true,
		vxlan:        switchapi.VXLANConfig{VTEP: "10.255.0.1"},
	}

	srv := NewServer(AuthConfig{Insecure: true})
	RegisterPhase1(srv, Phase1Deps{
		System: SystemDeps{
			Switch: sw,
			LinuxPortState: func(string) verify.LinuxPort {
				return verify.LinuxPort{Present: true, Up: true, MTU: 1500, Addr: "10.0.0.1/24"}
			},
			ProcNetRoutePath:   procRoute,
			RunningNetworkConf: func() (string, error) { return "vlan 10\nvlan 20\n", nil },
		},
		FRR: FRRDeps{Available: func() bool { return false }},
	})
	ts := httptest.NewServer(srv.Handler())
	defer ts.Close()

	ctx := context.Background()
	cli := mgmtv1connect.NewSystemServiceClient(ts.Client(), ts.URL)

	pResp, err := cli.VerifyPorts(ctx, connect.NewRequest(&mgmtv1.VerifyPortsRequest{}))
	if err != nil {
		t.Fatalf("VerifyPorts: %v", err)
	}
	if pResp.Msg.GetOk() || pResp.Msg.GetBadCount() != 1 || len(pResp.Msg.GetFindings()) != 2 {
		t.Fatalf("unexpected VerifyPorts: %+v", pResp.Msg)
	}

	rResp, err := cli.VerifyRoutes(ctx, connect.NewRequest(&mgmtv1.VerifyRoutesRequest{}))
	if err != nil {
		t.Fatalf("VerifyRoutes: %v", err)
	}
	if rResp.Msg.GetOk() || !rResp.Msg.GetPartial() || rResp.Msg.GetMissingCount() != 1 || rResp.Msg.GetAttachedCount() != 1 {
		t.Fatalf("unexpected VerifyRoutes: %+v", rResp.Msg)
	}

	dResp, err := cli.VerifyDrift(ctx, connect.NewRequest(&mgmtv1.VerifyDriftRequest{}))
	if err != nil {
		t.Fatalf("VerifyDrift: %v", err)
	}
	if dResp.Msg.GetOk() || len(dResp.Msg.GetDrifts()) != 1 || dResp.Msg.GetDrifts()[0].GetObject() != "vlan 20" {
		t.Fatalf("unexpected VerifyDrift: %+v", dResp.Msg)
	}

	// Malformed network.conf surfaces an error rather than silently treating
	// desired state as empty.
	srvBadNet := NewServer(AuthConfig{Insecure: true})
	RegisterPhase1(srvBadNet, Phase1Deps{
		System: SystemDeps{
			Switch:             sw,
			RunningNetworkConf: func() (string, error) { return "bogus_directive 123\n", nil },
		},
		FRR: FRRDeps{Available: func() bool { return false }},
	})
	tsBadNet := httptest.NewServer(srvBadNet.Handler())
	defer tsBadNet.Close()
	badNetCli := mgmtv1connect.NewSystemServiceClient(tsBadNet.Client(), tsBadNet.URL)
	if _, err := badNetCli.VerifyDrift(ctx, connect.NewRequest(&mgmtv1.VerifyDriftRequest{})); connect.CodeOf(err) != connect.CodeFailedPrecondition {
		t.Fatalf("VerifyDrift with malformed network.conf: code = %v, want FailedPrecondition", connect.CodeOf(err))
	}

	// FRR exec error surfaces instead of falsely reporting every VNI missing.
	srvBadFRR := NewServer(AuthConfig{Insecure: true})
	RegisterPhase1(srvBadFRR, Phase1Deps{
		System: SystemDeps{
			Switch:             sw,
			RunningNetworkConf: func() (string, error) { return "vlan 10\n", nil },
		},
		FRR: FRRDeps{
			Available: func() bool { return true },
			Exec:      func(...string) (string, error) { return "", fmt.Errorf("vtysh socket error") },
		},
	})
	tsBadFRR := httptest.NewServer(srvBadFRR.Handler())
	defer tsBadFRR.Close()
	badFRRCli := mgmtv1connect.NewSystemServiceClient(tsBadFRR.Client(), tsBadFRR.URL)
	if _, err := badFRRCli.VerifyDrift(ctx, connect.NewRequest(&mgmtv1.VerifyDriftRequest{})); err == nil {
		t.Fatal("VerifyDrift with failing FRR.Exec should return an error, not false drift")
	}

	// Plain mem switch without ASICPorts/ASICRoutes returns CodeUnimplemented.
	srvMem := NewServer(AuthConfig{Insecure: true})
	RegisterPhase1(srvMem, Phase1Deps{System: SystemDeps{Switch: base}})
	tsMem := httptest.NewServer(srvMem.Handler())
	defer tsMem.Close()
	memCli := mgmtv1connect.NewSystemServiceClient(tsMem.Client(), tsMem.URL)
	if _, err := memCli.VerifyPorts(ctx, connect.NewRequest(&mgmtv1.VerifyPortsRequest{})); connect.CodeOf(err) != connect.CodeUnimplemented {
		t.Fatalf("mem VerifyPorts code = %v, want Unimplemented", connect.CodeOf(err))
	}
	if _, err := memCli.VerifyRoutes(ctx, connect.NewRequest(&mgmtv1.VerifyRoutesRequest{})); connect.CodeOf(err) != connect.CodeUnimplemented {
		t.Fatalf("mem VerifyRoutes code = %v, want Unimplemented", connect.CodeOf(err))
	}
}

func TestFRRServicePresentAndAbsent(t *testing.T) {
	tokens := NewTokenStore(filepath.Join(t.TempDir(), "tokens"))
	adminTok, _, err := tokens.Add("ops", RoleAdmin)
	if err != nil {
		t.Fatal(err)
	}
	viewerTok, _, err := tokens.Add("mon", RoleViewer)
	if err != nil {
		t.Fatal(err)
	}

	// 1. FRR absent (minimal profile without vtysh) -> FailedPrecondition.
	srvAbsent := NewServer(AuthConfig{Tokens: tokens})
	RegisterFRR(srvAbsent, FRRDeps{Available: func() bool { return false }})
	tsAbsent := httptest.NewServer(srvAbsent.Handler())
	defer tsAbsent.Close()

	ctx := context.Background()
	absentCli := mgmtv1connect.NewFRRServiceClient(tsAbsent.Client(), tsAbsent.URL)
	if _, err := absentCli.GetFRRConfig(ctx, authReq(&mgmtv1.GetFRRConfigRequest{}, viewerTok)); connect.CodeOf(err) != connect.CodeFailedPrecondition {
		t.Fatalf("FRR absent GetFRRConfig code = %v, want FailedPrecondition", connect.CodeOf(err))
	}
	if _, err := absentCli.ConfigureFRR(ctx, authReq(&mgmtv1.ConfigureFRRRequest{Lines: []string{"router bgp 65001"}}, adminTok)); connect.CodeOf(err) != connect.CodeFailedPrecondition {
		t.Fatalf("FRR absent ConfigureFRR code = %v, want FailedPrecondition", connect.CodeOf(err))
	}
	if _, err := absentCli.GetBGPSummary(ctx, authReq(&mgmtv1.GetBGPSummaryRequest{}, viewerTok)); connect.CodeOf(err) != connect.CodeFailedPrecondition {
		t.Fatalf("FRR absent GetBGPSummary code = %v, want FailedPrecondition", connect.CodeOf(err))
	}
	if _, err := absentCli.ListEVPNVNIs(ctx, authReq(&mgmtv1.ListEVPNVNIsRequest{}, viewerTok)); connect.CodeOf(err) != connect.CodeFailedPrecondition {
		t.Fatalf("FRR absent ListEVPNVNIs code = %v, want FailedPrecondition", connect.CodeOf(err))
	}
	if _, err := absentCli.ListBFDPeers(ctx, authReq(&mgmtv1.ListBFDPeersRequest{}, viewerTok)); connect.CodeOf(err) != connect.CodeFailedPrecondition {
		t.Fatalf("FRR absent ListBFDPeers code = %v, want FailedPrecondition", connect.CodeOf(err))
	}

	// 2. FRR present (mocked vtysh outputs).
	var configured []string
	srv := NewServer(AuthConfig{Tokens: tokens})
	RegisterFRR(srv, FRRDeps{
		Available:     func() bool { return true },
		RunningConfig: func() (string, error) { return "router bgp 65001\n bgp router-id 10.255.0.1\n", nil },
		Configure: func(lines ...string) error {
			configured = append([]string(nil), lines...)
			return nil
		},
		Exec: func(cmds ...string) (string, error) {
			switch cmds[0] {
			case "show bgp ipv4 unicast summary json", "show bgp summary json":
				return `{"ipv4Unicast":{"routerId":"10.255.0.1","as":65001,"peers":{"10.0.0.2":{"remoteAs":65002,"msgRcvd":10,"msgSent":12,"peerUptime":"01:02:03","state":"Established","pfxRcd":42,"pfxSnt":10}}}}`, nil
			case "show evpn vni json":
				return `{"50010":{"vni":50010,"type":"L2","vxlanIf":"vxlan50010","numMacs":5,"numArpNd":2,"numRemoteVteps":1,"tenantVrf":"default"}}`, nil
			case "show bfd peers json":
				return `[{"peer":"10.0.0.2","interface":"swp1","vrf":"default","status":"up","uptime":300,"multihop":false,"receive-interval":300,"transmit-interval":300,"detect-multiplier":3}]`, nil
			default:
				return "", fmt.Errorf("unexpected vtysh command: %v", cmds)
			}
		},
	})
	ts := httptest.NewServer(srv.Handler())
	defer ts.Close()
	cli := mgmtv1connect.NewFRRServiceClient(ts.Client(), ts.URL)

	// Viewer cannot call ConfigureFRR.
	if _, err := cli.ConfigureFRR(ctx, authReq(&mgmtv1.ConfigureFRRRequest{Lines: []string{"router bgp 65001"}}, viewerTok)); connect.CodeOf(err) != connect.CodePermissionDenied {
		t.Fatalf("viewer ConfigureFRR code = %v, want PermissionDenied", connect.CodeOf(err))
	}
	// Newline injection rejected.
	if _, err := cli.ConfigureFRR(ctx, authReq(&mgmtv1.ConfigureFRRRequest{Lines: []string{"router bgp 65001\nend"}}, adminTok)); connect.CodeOf(err) != connect.CodeInvalidArgument {
		t.Fatalf("newline ConfigureFRR code = %v, want InvalidArgument", connect.CodeOf(err))
	}
	// Admin ConfigureFRR succeeds.
	if _, err := cli.ConfigureFRR(ctx, authReq(&mgmtv1.ConfigureFRRRequest{Lines: []string{"router bgp 65001", "bgp router-id 10.255.0.1"}}, adminTok)); err != nil {
		t.Fatalf("ConfigureFRR: %v", err)
	}
	if len(configured) != 2 {
		t.Fatalf("configured lines = %v, want 2", configured)
	}

	cfgResp, err := cli.GetFRRConfig(ctx, authReq(&mgmtv1.GetFRRConfigRequest{}, viewerTok))
	if err != nil || !strings.Contains(cfgResp.Msg.GetRunningConfig(), "router bgp 65001") {
		t.Fatalf("GetFRRConfig = (%+v, %v)", cfgResp.Msg, err)
	}

	if _, err := cli.GetBGPSummary(ctx, authReq(&mgmtv1.GetBGPSummaryRequest{AddressFamily: " IPV4X "}, viewerTok)); connect.CodeOf(err) != connect.CodeInvalidArgument || !strings.Contains(err.Error(), `" IPV4X "`) {
		t.Fatalf("bad address_family err = %v, want InvalidArgument echoing raw value", err)
	}
	bgpResp, err := cli.GetBGPSummary(ctx, authReq(&mgmtv1.GetBGPSummaryRequest{AddressFamily: "ipv4"}, viewerTok))
	if err != nil || bgpResp.Msg.GetLocalAs() != 65001 || len(bgpResp.Msg.GetPeers()) != 1 || bgpResp.Msg.GetPeers()[0].GetState() != "Established" {
		t.Fatalf("GetBGPSummary = (%+v, %v)", bgpResp.Msg, err)
	}

	evpnResp, err := cli.ListEVPNVNIs(ctx, authReq(&mgmtv1.ListEVPNVNIsRequest{}, viewerTok))
	if err != nil || len(evpnResp.Msg.GetVnis()) != 1 || evpnResp.Msg.GetVnis()[0].GetVni() != 50010 {
		t.Fatalf("ListEVPNVNIs = (%+v, %v)", evpnResp.Msg, err)
	}

	bfdResp, err := cli.ListBFDPeers(ctx, authReq(&mgmtv1.ListBFDPeersRequest{}, viewerTok))
	if err != nil || len(bfdResp.Msg.GetPeers()) != 1 || bfdResp.Msg.GetPeers()[0].GetStatus() != "up" {
		t.Fatalf("ListBFDPeers = (%+v, %v)", bfdResp.Msg, err)
	}
}
