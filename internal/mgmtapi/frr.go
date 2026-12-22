/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"fmt"
	"strings"

	"connectrpc.com/connect"

	"github.com/salvaged-silicon/nosaic-switch/internal/frr"
	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1"
)

// FRRDeps abstracts vtysh execution so FRRService and SystemService.VerifyDrift
// are unit-testable without a live FRR installation. Nil fields default to
// internal/frr.
type FRRDeps struct {
	Available     func() bool
	Exec          func(cmds ...string) (string, error)
	RunningConfig func() (string, error)
	Configure     func(lines ...string) error
}

func (d FRRDeps) withDefaults() FRRDeps {
	if d.Available == nil {
		d.Available = frr.Available
	}
	if d.Exec == nil {
		d.Exec = frr.Exec
	}
	if d.RunningConfig == nil {
		d.RunningConfig = frr.RunningConfig
	}
	if d.Configure == nil {
		d.Configure = frr.Configure
	}
	return d
}

// FRRHandler implements mgmtv1connect.FRRServiceHandler.
type FRRHandler struct {
	deps FRRDeps
}

// NewFRRHandler returns an FRRService handler backed by deps.
func NewFRRHandler(deps FRRDeps) *FRRHandler {
	return &FRRHandler{deps: deps.withDefaults()}
}

func (h *FRRHandler) requireAvailable() error {
	if !h.deps.Available() {
		return fmt.Errorf("FRR (vtysh) is not installed on this image: %w", ErrFailedPrecondition)
	}
	return nil
}

func (h *FRRHandler) GetFRRConfig(
	_ context.Context,
	_ *connect.Request[mgmtv1.GetFRRConfigRequest],
) (*connect.Response[mgmtv1.GetFRRConfigResponse], error) {
	if err := h.requireAvailable(); err != nil {
		return nil, ToConnectError(err)
	}
	cfg, err := h.deps.RunningConfig()
	if err != nil {
		return nil, ToConnectError(err)
	}
	return connect.NewResponse(&mgmtv1.GetFRRConfigResponse{RunningConfig: cfg}), nil
}

func (h *FRRHandler) ConfigureFRR(
	_ context.Context,
	req *connect.Request[mgmtv1.ConfigureFRRRequest],
) (*connect.Response[mgmtv1.ConfigureFRRResponse], error) {
	if err := h.requireAvailable(); err != nil {
		return nil, ToConnectError(err)
	}
	raw := req.Msg.GetLines()
	if len(raw) == 0 {
		return nil, ToConnectError(fmt.Errorf("at least one configuration line is required: %w", ErrInvalidArgument))
	}
	lines := make([]string, 0, len(raw))
	for _, l := range raw {
		if strings.ContainsAny(l, "\r\n") {
			return nil, ToConnectError(fmt.Errorf("configuration line cannot contain a newline: %w", ErrInvalidArgument))
		}
		trimmed := strings.TrimSpace(l)
		if trimmed == "" {
			continue
		}
		lines = append(lines, trimmed)
	}
	if len(lines) == 0 {
		return nil, ToConnectError(fmt.Errorf("at least one non-empty configuration line is required: %w", ErrInvalidArgument))
	}
	if err := h.deps.Configure(lines...); err != nil {
		return nil, ToConnectError(err)
	}
	return connect.NewResponse(&mgmtv1.ConfigureFRRResponse{}), nil
}

func (h *FRRHandler) GetBGPSummary(
	_ context.Context,
	req *connect.Request[mgmtv1.GetBGPSummaryRequest],
) (*connect.Response[mgmtv1.GetBGPSummaryResponse], error) {
	if err := h.requireAvailable(); err != nil {
		return nil, ToConnectError(err)
	}
	af := strings.ToLower(strings.TrimSpace(req.Msg.GetAddressFamily()))
	var cmd string
	switch af {
	case "":
		cmd = "show bgp summary json"
	case "ipv4", "ipv4-unicast":
		cmd = "show bgp ipv4 unicast summary json"
	case "ipv6", "ipv6-unicast":
		cmd = "show bgp ipv6 unicast summary json"
	case "evpn", "l2vpn-evpn":
		cmd = "show bgp l2vpn evpn summary json"
	default:
		return nil, ToConnectError(fmt.Errorf("unknown address_family %q (expected ipv4, ipv6, or evpn): %w", req.Msg.GetAddressFamily(), ErrInvalidArgument))
	}
	out, err := h.deps.Exec(cmd)
	if err != nil {
		return nil, ToConnectError(err)
	}
	sum, err := frr.ParseBGPSummary([]byte(out))
	if err != nil {
		return nil, ToConnectError(err)
	}
	peers := make([]*mgmtv1.BGPPeer, 0, len(sum.Peers))
	for _, p := range sum.Peers {
		peers = append(peers, &mgmtv1.BGPPeer{
			Neighbor: p.Neighbor,
			RemoteAs: p.RemoteAS,
			MsgRcvd:  p.MsgRcvd,
			MsgSent:  p.MsgSent,
			UpDown:   p.UpDown,
			State:    p.State,
			PfxRcd:   int32(p.PfxRcd),
			PfxSnt:   int32(p.PfxSnt),
		})
	}
	return connect.NewResponse(&mgmtv1.GetBGPSummaryResponse{
		RouterId: sum.RouterID,
		LocalAs:  sum.LocalAS,
		Peers:    peers,
	}), nil
}

func (h *FRRHandler) ListEVPNVNIs(
	_ context.Context,
	_ *connect.Request[mgmtv1.ListEVPNVNIsRequest],
) (*connect.Response[mgmtv1.ListEVPNVNIsResponse], error) {
	if err := h.requireAvailable(); err != nil {
		return nil, ToConnectError(err)
	}
	out, err := h.deps.Exec("show evpn vni json")
	if err != nil {
		return nil, ToConnectError(err)
	}
	vnis, err := frr.ParseEVPNVNIs([]byte(out))
	if err != nil {
		return nil, ToConnectError(err)
	}
	res := make([]*mgmtv1.EVPNVNI, 0, len(vnis))
	for _, v := range vnis {
		res = append(res, &mgmtv1.EVPNVNI{
			Vni:            int32(v.VNI),
			Type:           v.Type,
			VxlanIf:        v.VXLANIf,
			NumMacs:        int32(v.NumMACs),
			NumArps:        int32(v.NumARPs),
			NumRemoteVteps: v.NumRemoteVT,
			TenantVrf:      v.TenantVRF,
		})
	}
	return connect.NewResponse(&mgmtv1.ListEVPNVNIsResponse{Vnis: res}), nil
}

func (h *FRRHandler) ListBFDPeers(
	_ context.Context,
	_ *connect.Request[mgmtv1.ListBFDPeersRequest],
) (*connect.Response[mgmtv1.ListBFDPeersResponse], error) {
	if err := h.requireAvailable(); err != nil {
		return nil, ToConnectError(err)
	}
	out, err := h.deps.Exec("show bfd peers json")
	if err != nil {
		return nil, ToConnectError(err)
	}
	peers, err := frr.ParseBFDPeers([]byte(out))
	if err != nil {
		return nil, ToConnectError(err)
	}
	res := make([]*mgmtv1.BFDPeer, 0, len(peers))
	for _, p := range peers {
		res = append(res, &mgmtv1.BFDPeer{
			Peer:             p.Peer,
			Iface:            p.Interface,
			Vrf:              p.VRF,
			Status:           p.Status,
			Uptime:           p.Uptime,
			Multihop:         p.Multihop,
			RxMs:             int32(p.RX),
			TxMs:             int32(p.TX),
			DetectMultiplier: int32(p.Mult),
		})
	}
	return connect.NewResponse(&mgmtv1.ListBFDPeersResponse{Peers: res}), nil
}
