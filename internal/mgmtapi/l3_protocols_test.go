/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"net/http/httptest"
	"path/filepath"
	"testing"

	"connectrpc.com/connect"

	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1"
	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1/mgmtv1connect"
	"github.com/salvaged-silicon/nosaic-switch/internal/nosd/mem"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

type fakeL3ProtoSwitch struct {
	switchapi.Switch
	routesPartial bool
	vtep          string
	vnis          map[int]switchapi.VXLANVNI
}

func (f *fakeL3ProtoSwitch) RoutesPartial() ([]switchapi.Route, bool, error) {
	rs, err := f.Switch.Routes()
	return rs, f.routesPartial, err
}

func (f *fakeL3ProtoSwitch) VXLAN() (switchapi.VXLANConfig, error) {
	out := switchapi.VXLANConfig{VTEP: f.vtep}
	for _, v := range f.vnis {
		out.VNIs = append(out.VNIs, v)
	}
	return out, nil
}

func (f *fakeL3ProtoSwitch) SetVTEP(ip string) error {
	f.vtep = ip
	return nil
}

func (f *fakeL3ProtoSwitch) AddVNI(vni, vid int, vrf string, l3 bool) error {
	if f.vnis == nil {
		f.vnis = map[int]switchapi.VXLANVNI{}
	}
	f.vnis[vni] = switchapi.VXLANVNI{VNI: vni, VID: vid, VRF: vrf, L3: l3, Peers: 2, MACs: 42}
	return nil
}

func (f *fakeL3ProtoSwitch) DelVNI(vni int) error {
	delete(f.vnis, vni)
	return nil
}

func TestL3AndProtocolServicesCRUDRolesAndValidation(t *testing.T) {
	base := mem.New(mem.Config{Ports: 6, Caps: mem.DefaultCaps()})
	sw := &fakeL3ProtoSwitch{Switch: base, routesPartial: true}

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
	vlanCli := mgmtv1connect.NewVLANServiceClient(ts.Client(), ts.URL)
	lagCli := mgmtv1connect.NewLAGServiceClient(ts.Client(), ts.URL)
	stpCli := mgmtv1connect.NewSTPServiceClient(ts.Client(), ts.URL)
	mlagCli := mgmtv1connect.NewMLAGServiceClient(ts.Client(), ts.URL)
	gwCli := mgmtv1connect.NewGatewayServiceClient(ts.Client(), ts.URL)
	routeCli := mgmtv1connect.NewRouteServiceClient(ts.Client(), ts.URL)
	aclCli := mgmtv1connect.NewACLServiceClient(ts.Client(), ts.URL)
	vxlanCli := mgmtv1connect.NewVXLANServiceClient(ts.Client(), ts.URL)

	// --- Viewer refused on every write RPC ---
	writeChecks := []struct {
		name string
		call func() error
	}{
		{"SetSTP", func() error {
			_, err := stpCli.SetSTP(ctx, authReq(&mgmtv1.SetSTPRequest{Config: &mgmtv1.STPConfig{Enabled: true}}, viewerTok))
			return err
		}},
		{"SetSTPPort", func() error {
			_, err := stpCli.SetSTPPort(ctx, authReq(&mgmtv1.SetSTPPortRequest{Name: "swp1", Config: &mgmtv1.STPPortConfig{Edge: true}}, viewerTok))
			return err
		}},
		{"SetMLAG", func() error {
			_, err := mlagCli.SetMLAG(ctx, authReq(&mgmtv1.SetMLAGRequest{Config: &mgmtv1.MLAGConfig{Enabled: true, PeerLink: "po1"}}, viewerTok))
			return err
		}},
		{"SetLAGMLAG", func() error {
			_, err := mlagCli.SetLAGMLAG(ctx, authReq(&mgmtv1.SetLAGMLAGRequest{Name: "po2", Id: 10}, viewerTok))
			return err
		}},
		{"SetVirtualMAC", func() error {
			_, err := gwCli.SetVirtualMAC(ctx, authReq(&mgmtv1.SetVirtualMACRequest{Mac: "00:00:5e:00:01:02"}, viewerTok))
			return err
		}},
		{"AddVirtualGateway", func() error {
			_, err := gwCli.AddVirtualGateway(ctx, authReq(&mgmtv1.AddVirtualGatewayRequest{Svi: "vlan10", Address: "10.0.10.1/24"}, viewerTok))
			return err
		}},
		{"DeleteVirtualGateway", func() error {
			_, err := gwCli.DeleteVirtualGateway(ctx, authReq(&mgmtv1.DeleteVirtualGatewayRequest{Svi: "vlan10", Address: "10.0.10.1/24"}, viewerTok))
			return err
		}},
		{"AddAddress", func() error {
			_, err := routeCli.AddAddress(ctx, authReq(&mgmtv1.AddAddressRequest{Port: "swp1", Prefix: "10.0.0.1/24"}, viewerTok))
			return err
		}},
		{"DeleteAddress", func() error {
			_, err := routeCli.DeleteAddress(ctx, authReq(&mgmtv1.DeleteAddressRequest{Port: "swp1", Prefix: "10.0.0.1/24"}, viewerTok))
			return err
		}},
		{"AddRoute", func() error {
			_, err := routeCli.AddRoute(ctx, authReq(&mgmtv1.AddRouteRequest{Route: &mgmtv1.Route{Prefix: "192.0.2.0/24", NextHops: []*mgmtv1.NextHop{{Via: "10.0.0.2", Port: "swp1"}}}}, viewerTok))
			return err
		}},
		{"DeleteRoute", func() error {
			_, err := routeCli.DeleteRoute(ctx, authReq(&mgmtv1.DeleteRouteRequest{Prefix: "192.0.2.0/24"}, viewerTok))
			return err
		}},
		{"SetACL", func() error {
			_, err := aclCli.SetACL(ctx, authReq(&mgmtv1.SetACLRequest{Seq: 10, Rule: "deny proto tcp dport 23"}, viewerTok))
			return err
		}},
		{"DeleteACL", func() error {
			_, err := aclCli.DeleteACL(ctx, authReq(&mgmtv1.DeleteACLRequest{Seq: 10}, viewerTok))
			return err
		}},
		{"SetVTEP", func() error {
			_, err := vxlanCli.SetVTEP(ctx, authReq(&mgmtv1.SetVTEPRequest{Ipv4: "10.255.0.1"}, viewerTok))
			return err
		}},
		{"AddVNI", func() error {
			_, err := vxlanCli.AddVNI(ctx, authReq(&mgmtv1.AddVNIRequest{Vni: 10010, Vid: 10}, viewerTok))
			return err
		}},
		{"DeleteVNI", func() error {
			_, err := vxlanCli.DeleteVNI(ctx, authReq(&mgmtv1.DeleteVNIRequest{Vni: 10010}, viewerTok))
			return err
		}},
	}
	for _, tc := range writeChecks {
		if err := tc.call(); connect.CodeOf(err) != connect.CodePermissionDenied {
			t.Fatalf("viewer %s: code = %v, want PermissionDenied", tc.name, connect.CodeOf(err))
		}
	}

	// Setup prerequisite VLAN 10 + SVI + LAGs po1 (peer-link) and po2 (MLAG 7).
	if _, err := vlanCli.AddVLAN(ctx, authReq(&mgmtv1.AddVLANRequest{Vid: 10}, adminTok)); err != nil {
		t.Fatal(err)
	}
	if _, err := vlanCli.SetPortVLAN(ctx, authReq(&mgmtv1.SetPortVLANRequest{Port: "swp5", Vid: 10}, adminTok)); err != nil {
		t.Fatal(err)
	}
	if _, err := vlanCli.AddSVI(ctx, authReq(&mgmtv1.AddSVIRequest{Vid: 10}, adminTok)); err != nil {
		t.Fatal(err)
	}
	if _, err := lagCli.AddLAG(ctx, authReq(&mgmtv1.AddLAGRequest{Name: "po1", Lacp: true}, adminTok)); err != nil {
		t.Fatal(err)
	}
	if _, err := lagCli.SetLAGMembers(ctx, authReq(&mgmtv1.SetLAGMembersRequest{Name: "po1", Ports: []string{"swp3"}}, adminTok)); err != nil {
		t.Fatal(err)
	}
	if _, err := lagCli.AddLAG(ctx, authReq(&mgmtv1.AddLAGRequest{Name: "po2", Lacp: true}, adminTok)); err != nil {
		t.Fatal(err)
	}
	if _, err := lagCli.SetLAGMembers(ctx, authReq(&mgmtv1.SetLAGMembersRequest{Name: "po2", Ports: []string{"swp4"}}, adminTok)); err != nil {
		t.Fatal(err)
	}

	// --- STP ---
	if _, err := stpCli.SetSTP(ctx, authReq(&mgmtv1.SetSTPRequest{Config: &mgmtv1.STPConfig{Enabled: true, Priority: 123}}, adminTok)); connect.CodeOf(err) != connect.CodeInvalidArgument {
		t.Fatalf("invalid STP priority code = %v, want InvalidArgument", connect.CodeOf(err))
	}
	if _, err := stpCli.SetSTP(ctx, authReq(&mgmtv1.SetSTPRequest{Config: &mgmtv1.STPConfig{Enabled: true, MaxAge: 999999}}, adminTok)); connect.CodeOf(err) != connect.CodeInvalidArgument {
		t.Fatalf("out-of-range STP max_age code = %v, want InvalidArgument", connect.CodeOf(err))
	}
	if _, err := stpCli.SetSTP(ctx, authReq(&mgmtv1.SetSTPRequest{Config: &mgmtv1.STPConfig{Enabled: true, HelloTime: 10, MaxAge: 6}}, adminTok)); connect.CodeOf(err) != connect.CodeInvalidArgument {
		t.Fatalf("cross-timer invalid STP (hello=10, max_age=6) code = %v, want InvalidArgument", connect.CodeOf(err))
	}
	if _, err := stpCli.SetSTP(ctx, authReq(&mgmtv1.SetSTPRequest{
		Config: &mgmtv1.STPConfig{Enabled: true, Priority: 4096, HelloTime: 2, ForwardDelay: 15, MaxAge: 20},
	}, adminTok)); err != nil {
		t.Fatalf("SetSTP: %v", err)
	}
	if _, err := stpCli.SetSTPPort(ctx, authReq(&mgmtv1.SetSTPPortRequest{
		Name:   "swp5",
		Config: &mgmtv1.STPPortConfig{Edge: true, Cost: 2000, Priority: 64, BpduGuard: true},
	}, adminTok)); err != nil {
		t.Fatalf("SetSTPPort: %v", err)
	}
	stpResp, err := stpCli.GetSTP(ctx, authReq(&mgmtv1.GetSTPRequest{}, viewerTok))
	if err != nil || !stpResp.Msg.GetStatus().GetEnabled() || stpResp.Msg.GetStatus().GetPriority() != 4096 {
		t.Fatalf("GetSTP = (%+v, %v)", stpResp.Msg.GetStatus(), err)
	}

	// --- MLAG ---
	if _, err := mlagCli.SetMLAG(ctx, authReq(&mgmtv1.SetMLAGRequest{Config: &mgmtv1.MLAGConfig{Enabled: true}}, adminTok)); connect.CodeOf(err) != connect.CodeInvalidArgument {
		t.Fatalf("enabled MLAG without peer_link code = %v, want InvalidArgument", connect.CodeOf(err))
	}
	if _, err := mlagCli.SetMLAG(ctx, authReq(&mgmtv1.SetMLAGRequest{Config: &mgmtv1.MLAGConfig{Enabled: true, PeerLink: "po1", HelloMs: 2000000000}}, adminTok)); connect.CodeOf(err) != connect.CodeInvalidArgument {
		t.Fatalf("out-of-range MLAG hello_ms code = %v, want InvalidArgument", connect.CodeOf(err))
	}
	if _, err := mlagCli.SetMLAG(ctx, authReq(&mgmtv1.SetMLAGRequest{
		Config: &mgmtv1.MLAGConfig{Enabled: true, PeerLink: "po1", PeerAddress: "10.10.0.2", Priority: 16384, ReloadDelay: 120},
	}, adminTok)); err != nil {
		t.Fatalf("SetMLAG: %v", err)
	}
	if _, err := mlagCli.SetLAGMLAG(ctx, authReq(&mgmtv1.SetLAGMLAGRequest{Name: "po2", Id: 7}, adminTok)); err != nil {
		t.Fatalf("SetLAGMLAG: %v", err)
	}
	mlagResp, err := mlagCli.GetMLAG(ctx, authReq(&mgmtv1.GetMLAGRequest{}, viewerTok))
	if err != nil || !mlagResp.Msg.GetStatus().GetEnabled() || mlagResp.Msg.GetStatus().GetPeerLink() != "po1" || mlagResp.Msg.GetStatus().GetReloadDelay() != 120 {
		t.Fatalf("GetMLAG = (%+v, %v)", mlagResp.Msg.GetStatus(), err)
	}

	// --- Virtual Gateway ---
	if _, err := gwCli.SetVirtualMAC(ctx, authReq(&mgmtv1.SetVirtualMACRequest{Mac: "00:00:5e:00:01:02"}, adminTok)); err != nil {
		t.Fatalf("SetVirtualMAC: %v", err)
	}
	if _, err := gwCli.AddVirtualGateway(ctx, authReq(&mgmtv1.AddVirtualGatewayRequest{Svi: "vlan10", Address: "bad"}, adminTok)); connect.CodeOf(err) != connect.CodeInvalidArgument {
		t.Fatalf("bad gateway address code = %v, want InvalidArgument", connect.CodeOf(err))
	}
	if _, err := gwCli.AddVirtualGateway(ctx, authReq(&mgmtv1.AddVirtualGatewayRequest{Svi: "vlan10", Address: "10.0.10.254/24"}, adminTok)); err != nil {
		t.Fatalf("AddVirtualGateway v4: %v", err)
	}
	if _, err := gwCli.AddVirtualGateway(ctx, authReq(&mgmtv1.AddVirtualGatewayRequest{Svi: "vlan10", Address: "2001:db8:10::fe/64"}, adminTok)); err != nil {
		t.Fatalf("AddVirtualGateway v6: %v", err)
	}
	gwResp, err := gwCli.ListVirtualGateways(ctx, authReq(&mgmtv1.ListVirtualGatewaysRequest{}, viewerTok))
	if err != nil || len(gwResp.Msg.GetGateways()) != 2 {
		t.Fatalf("ListVirtualGateways = (%+v, %v)", gwResp.Msg.GetGateways(), err)
	}
	if _, err := gwCli.DeleteVirtualGateway(ctx, authReq(&mgmtv1.DeleteVirtualGatewayRequest{Svi: "vlan10", Address: "10.0.10.254/24"}, adminTok)); err != nil {
		t.Fatalf("DeleteVirtualGateway: %v", err)
	}

	// --- Routes & Addresses ---
	if _, err := routeCli.AddAddress(ctx, authReq(&mgmtv1.AddAddressRequest{Port: "swp1", Prefix: "10.0.1.1/24"}, adminTok)); err != nil {
		t.Fatalf("AddAddress: %v", err)
	}
	if _, err := routeCli.AddRoute(ctx, authReq(&mgmtv1.AddRouteRequest{
		Route: &mgmtv1.Route{
			Prefix: "198.51.100.0/24",
			NextHops: []*mgmtv1.NextHop{
				{Via: "10.0.1.2", Port: "swp1"},
				{Via: "10.0.2.2", Port: "swp2"},
			},
		},
	}, adminTok)); err != nil {
		t.Fatalf("AddRoute ECMP: %v", err)
	}
	routesResp, err := routeCli.ListRoutes(ctx, authReq(&mgmtv1.ListRoutesRequest{}, viewerTok))
	if err != nil || !routesResp.Msg.GetPartial() || len(routesResp.Msg.GetRoutes()) != 1 || len(routesResp.Msg.GetRoutes()[0].GetNextHops()) != 2 {
		t.Fatalf("ListRoutes = (%+v, %v)", routesResp.Msg, err)
	}
	if _, err := routeCli.DeleteRoute(ctx, authReq(&mgmtv1.DeleteRouteRequest{Prefix: "198.51.100.0/24"}, adminTok)); err != nil {
		t.Fatalf("DeleteRoute: %v", err)
	}
	if _, err := routeCli.DeleteAddress(ctx, authReq(&mgmtv1.DeleteAddressRequest{Port: "swp1", Prefix: "10.0.1.1/24"}, adminTok)); err != nil {
		t.Fatalf("DeleteAddress: %v", err)
	}

	// --- ACL ---
	if _, err := aclCli.SetACL(ctx, authReq(&mgmtv1.SetACLRequest{Seq: 10, Rule: "bogus"}, adminTok)); connect.CodeOf(err) != connect.CodeInvalidArgument {
		t.Fatalf("invalid ACL rule code = %v, want InvalidArgument", connect.CodeOf(err))
	}
	if _, err := aclCli.SetACL(ctx, authReq(&mgmtv1.SetACLRequest{Seq: 10, Rule: "deny proto tcp dst 10.0.0.0/8 dport 23"}, adminTok)); err != nil {
		t.Fatalf("SetACL v4: %v", err)
	}
	if _, err := aclCli.SetACL(ctx, authReq(&mgmtv1.SetACLRequest{Seq: 20, Rule: "permit ipv6 proto icmpv6"}, adminTok)); err != nil {
		t.Fatalf("SetACL v6: %v", err)
	}
	aclsResp, err := aclCli.ListACLs(ctx, authReq(&mgmtv1.ListACLsRequest{}, viewerTok))
	if err != nil || !aclsResp.Msg.GetAvailable() || len(aclsResp.Msg.GetRules()) != 2 {
		t.Fatalf("ListACLs = (%+v, %v)", aclsResp.Msg, err)
	}
	if aclsResp.Msg.GetFree() != aclsResp.Msg.GetTotal()-1 || aclsResp.Msg.GetFree6() != aclsResp.Msg.GetTotal6()-1 {
		t.Fatalf("ACL free counts wrong: v4 %d/%d, v6 %d/%d",
			aclsResp.Msg.GetFree(), aclsResp.Msg.GetTotal(),
			aclsResp.Msg.GetFree6(), aclsResp.Msg.GetTotal6())
	}
	if _, err := aclCli.DeleteACL(ctx, authReq(&mgmtv1.DeleteACLRequest{Seq: 10}, adminTok)); err != nil {
		t.Fatalf("DeleteACL: %v", err)
	}

	// --- VXLAN ---
	if _, err := vxlanCli.SetVTEP(ctx, authReq(&mgmtv1.SetVTEPRequest{Ipv4: "2001:db8::1"}, adminTok)); connect.CodeOf(err) != connect.CodeInvalidArgument {
		t.Fatalf("IPv6 VTEP code = %v, want InvalidArgument", connect.CodeOf(err))
	}
	if _, err := vxlanCli.SetVTEP(ctx, authReq(&mgmtv1.SetVTEPRequest{Ipv4: "10.255.0.1"}, adminTok)); err != nil {
		t.Fatalf("SetVTEP: %v", err)
	}
	if _, err := vxlanCli.AddVNI(ctx, authReq(&mgmtv1.AddVNIRequest{Vni: 50010, Vid: 10}, adminTok)); err != nil {
		t.Fatalf("AddVNI L2: %v", err)
	}
	if _, err := vxlanCli.AddVNI(ctx, authReq(&mgmtv1.AddVNIRequest{Vni: 50100, Vid: 4001, Vrf: "tenant1"}, adminTok)); err != nil {
		t.Fatalf("AddVNI L3: %v", err)
	}
	vxResp, err := vxlanCli.GetVXLAN(ctx, authReq(&mgmtv1.GetVXLANRequest{}, viewerTok))
	if err != nil || vxResp.Msg.GetVtep() != "10.255.0.1" || len(vxResp.Msg.GetVnis()) != 2 {
		t.Fatalf("GetVXLAN = (%+v, %v)", vxResp.Msg, err)
	}
	if _, err := vxlanCli.DeleteVNI(ctx, authReq(&mgmtv1.DeleteVNIRequest{Vni: 50010}, adminTok)); err != nil {
		t.Fatalf("DeleteVNI: %v", err)
	}
}

// Verify unsupported features on virt-like caps (MLAG=false, VirtualGateway=false,
// ECMP=false) return connect.CodeUnimplemented over a real nosd Unix socket,
// while STP, single-path routes, and ACLs round-trip accurately.
func TestL3ProtocolsUnsupportedCapsOverNosdSocket(t *testing.T) {
	caps := mem.DefaultCaps()
	caps.MLAG = false
	caps.VirtualGateway = false
	caps.VirtualGateway6 = false
	caps.ECMP = false
	caps.MaxECMP = 1
	sw := mem.New(mem.Config{Ports: 4, Caps: caps})
	c := startTestNosd(t, sw)

	srv := NewServer(AuthConfig{Insecure: true})
	RegisterPhase1(srv, Phase1Deps{System: SystemDeps{Switch: c}})
	ts := httptest.NewServer(srv.Handler())
	defer ts.Close()

	ctx := context.Background()
	mlagCli := mgmtv1connect.NewMLAGServiceClient(ts.Client(), ts.URL)
	gwCli := mgmtv1connect.NewGatewayServiceClient(ts.Client(), ts.URL)
	routeCli := mgmtv1connect.NewRouteServiceClient(ts.Client(), ts.URL)
	aclCli := mgmtv1connect.NewACLServiceClient(ts.Client(), ts.URL)
	stpCli := mgmtv1connect.NewSTPServiceClient(ts.Client(), ts.URL)

	// MLAG unsupported -> CodeUnimplemented.
	if _, err := mlagCli.GetMLAG(ctx, connect.NewRequest(&mgmtv1.GetMLAGRequest{})); connect.CodeOf(err) != connect.CodeUnimplemented {
		t.Fatalf("GetMLAG with MLAG=false: code = %v, want Unimplemented", connect.CodeOf(err))
	}
	if _, err := mlagCli.SetMLAG(ctx, connect.NewRequest(&mgmtv1.SetMLAGRequest{Config: &mgmtv1.MLAGConfig{Enabled: true, PeerLink: "po1"}})); connect.CodeOf(err) != connect.CodeUnimplemented {
		t.Fatalf("SetMLAG with MLAG=false: code = %v, want Unimplemented", connect.CodeOf(err))
	}

	// Virtual Gateway unsupported -> CodeUnimplemented.
	if _, err := gwCli.ListVirtualGateways(ctx, connect.NewRequest(&mgmtv1.ListVirtualGatewaysRequest{})); connect.CodeOf(err) != connect.CodeUnimplemented {
		t.Fatalf("ListVirtualGateways with VirtualGateway=false: code = %v, want Unimplemented", connect.CodeOf(err))
	}
	if _, err := gwCli.SetVirtualMAC(ctx, connect.NewRequest(&mgmtv1.SetVirtualMACRequest{Mac: "00:00:5e:00:01:02"})); connect.CodeOf(err) != connect.CodeUnimplemented {
		t.Fatalf("SetVirtualMAC with VirtualGateway=false: code = %v, want Unimplemented", connect.CodeOf(err))
	}

	// Multipath ECMP route refused as Unimplemented; single-path route succeeds.
	if _, err := routeCli.AddRoute(ctx, connect.NewRequest(&mgmtv1.AddRouteRequest{
		Route: &mgmtv1.Route{
			Prefix: "198.51.100.0/24",
			NextHops: []*mgmtv1.NextHop{
				{Via: "10.0.0.2", Port: "swp1"},
				{Via: "10.0.0.3", Port: "swp2"},
			},
		},
	})); connect.CodeOf(err) != connect.CodeUnimplemented {
		t.Fatalf("ECMP AddRoute with ECMP=false: code = %v, want Unimplemented", connect.CodeOf(err))
	}
	if _, err := routeCli.AddRoute(ctx, connect.NewRequest(&mgmtv1.AddRouteRequest{
		Route: &mgmtv1.Route{
			Prefix:   "192.0.2.0/24",
			NextHops: []*mgmtv1.NextHop{{Via: "10.0.0.2", Port: "swp1"}},
		},
	})); err != nil {
		t.Fatalf("single-path AddRoute over socket: %v", err)
	}

	// ACL + STP round-trip over Unix socket (exercises nosdclient.ACLList()).
	if _, err := aclCli.SetACL(ctx, connect.NewRequest(&mgmtv1.SetACLRequest{Seq: 10, Rule: "deny proto tcp dport 23"})); err != nil {
		t.Fatalf("SetACL over socket: %v", err)
	}
	acls, err := aclCli.ListACLs(ctx, connect.NewRequest(&mgmtv1.ListACLsRequest{}))
	if err != nil || len(acls.Msg.GetRules()) != 1 || !acls.Msg.GetRules()[0].GetInstalled() || !acls.Msg.GetRules()[0].GetParsed() {
		t.Fatalf("ListACLs over socket = (%+v, %v)", acls.Msg, err)
	}
	if _, err := stpCli.SetSTP(ctx, connect.NewRequest(&mgmtv1.SetSTPRequest{Config: &mgmtv1.STPConfig{Enabled: true, Priority: 8192}})); err != nil {
		t.Fatalf("SetSTP over socket: %v", err)
	}
	stp, err := stpCli.GetSTP(ctx, connect.NewRequest(&mgmtv1.GetSTPRequest{}))
	if err != nil || !stp.Msg.GetStatus().GetEnabled() || stp.Msg.GetStatus().GetPriority() != 8192 {
		t.Fatalf("GetSTP over socket = (%+v, %v)", stp.Msg, err)
	}

	// Plain mem switch without VXLANClient returns Unimplemented.
	srvMem := NewServer(AuthConfig{Insecure: true})
	RegisterPhase1(srvMem, Phase1Deps{System: SystemDeps{Switch: sw}})
	tsMem := httptest.NewServer(srvMem.Handler())
	defer tsMem.Close()
	vxCli := mgmtv1connect.NewVXLANServiceClient(tsMem.Client(), tsMem.URL)
	if _, err := vxCli.GetVXLAN(ctx, connect.NewRequest(&mgmtv1.GetVXLANRequest{})); connect.CodeOf(err) != connect.CodeUnimplemented {
		t.Fatalf("VXLAN on mem switch: code = %v, want Unimplemented", connect.CodeOf(err))
	}
}

type fakeUnparsedACLSwitch struct {
	switchapi.Switch
	entries []switchapi.ACLEntry
}

func (f *fakeUnparsedACLSwitch) ACLs() ([]switchapi.ACLEntry, error) {
	return f.entries, nil
}

func TestListACLsUnparsedRuleFamilyAndFreeCount(t *testing.T) {
	caps := mem.DefaultCaps()
	caps.ACLEntries = 100
	base := mem.New(mem.Config{Ports: 2, Caps: caps})
	sw := &fakeUnparsedACLSwitch{
		Switch: base,
		entries: []switchapi.ACLEntry{
			{Seq: 10, Text: "corrupt rule", Parsed: false, Installed: false, Error: "parse error"},
			{Seq: 20, Text: "legacy installed", Parsed: false, Installed: true},
		},
	}

	srv := NewServer(AuthConfig{Insecure: true})
	RegisterPhase1(srv, Phase1Deps{System: SystemDeps{Switch: sw}})
	ts := httptest.NewServer(srv.Handler())
	defer ts.Close()

	cli := mgmtv1connect.NewACLServiceClient(ts.Client(), ts.URL)
	resp, err := cli.ListACLs(context.Background(), connect.NewRequest(&mgmtv1.ListACLsRequest{}))
	if err != nil {
		t.Fatalf("ListACLs: %v", err)
	}
	if len(resp.Msg.GetRules()) != 2 {
		t.Fatalf("got %d rules, want 2", len(resp.Msg.GetRules()))
	}
	for _, r := range resp.Msg.GetRules() {
		if r.GetParsed() || r.GetFamily() != 0 {
			t.Fatalf("unparsed rule should report parsed=false family=0: %+v", r)
		}
	}
	if resp.Msg.GetFree() != 99 {
		t.Fatalf("free = %d, want 99 (installed unparsed rule must count toward headroom)", resp.Msg.GetFree())
	}
}
