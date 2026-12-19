/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"fmt"
	"net/netip"
	"strings"

	"connectrpc.com/connect"

	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

// VXLANClient is the optional VXLAN/EVPN extension implemented by
// *nosdclient.Client.
type VXLANClient interface {
	VXLAN() (switchapi.VXLANConfig, error)
	SetVTEP(ip string) error
	AddVNI(vni, vid int, vrf string, l3 bool) error
	DelVNI(vni int) error
}

// VXLANHandler implements mgmtv1connect.VXLANServiceHandler.
type VXLANHandler struct {
	sw any
}

// NewVXLANHandler returns a VXLANService handler backed by sw (returning
// CodeUnimplemented when sw does not implement VXLANClient).
func NewVXLANHandler(sw any) *VXLANHandler {
	return &VXLANHandler{sw: sw}
}

func (h *VXLANHandler) client() (VXLANClient, error) {
	if h.sw == nil {
		return nil, fmt.Errorf("datapath unavailable: %w", ErrUnavailable)
	}
	c, ok := h.sw.(VXLANClient)
	if !ok {
		return nil, switchapi.Unsupported("VXLAN")
	}
	return c, nil
}

func validateVNI(vni int) error {
	if vni < 1 || vni > 16777215 {
		return fmt.Errorf("vni %d is outside 1..16777215: %w", vni, ErrInvalidArgument)
	}
	return nil
}

func (h *VXLANHandler) GetVXLAN(
	_ context.Context,
	_ *connect.Request[mgmtv1.GetVXLANRequest],
) (*connect.Response[mgmtv1.GetVXLANResponse], error) {
	c, err := h.client()
	if err != nil {
		return nil, ToConnectError(err)
	}
	cfg, err := c.VXLAN()
	if err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	vnis := make([]*mgmtv1.VXLANVNI, 0, len(cfg.VNIs))
	for _, v := range cfg.VNIs {
		vnis = append(vnis, &mgmtv1.VXLANVNI{
			Vni:   int32(v.VNI),
			Vid:   int32(v.VID),
			Vrf:   v.VRF,
			L3:    v.L3,
			Peers: int32(v.Peers),
			Macs:  v.MACs,
		})
	}
	return connect.NewResponse(&mgmtv1.GetVXLANResponse{
		Vtep: cfg.VTEP,
		Vnis: vnis,
	}), nil
}

func (h *VXLANHandler) SetVTEP(
	_ context.Context,
	req *connect.Request[mgmtv1.SetVTEPRequest],
) (*connect.Response[mgmtv1.SetVTEPResponse], error) {
	c, err := h.client()
	if err != nil {
		return nil, ToConnectError(err)
	}
	addr, err := netip.ParseAddr(strings.TrimSpace(req.Msg.GetIpv4()))
	if err != nil || !addr.Is4() {
		return nil, ToConnectError(fmt.Errorf("vtep %q is not an IPv4 address: %w", req.Msg.GetIpv4(), ErrInvalidArgument))
	}
	if err := c.SetVTEP(addr.String()); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.SetVTEPResponse{}), nil
}

func (h *VXLANHandler) AddVNI(
	_ context.Context,
	req *connect.Request[mgmtv1.AddVNIRequest],
) (*connect.Response[mgmtv1.AddVNIResponse], error) {
	c, err := h.client()
	if err != nil {
		return nil, ToConnectError(err)
	}
	vni := int(req.Msg.GetVni())
	if err := validateVNI(vni); err != nil {
		return nil, ToConnectError(err)
	}
	vid := int(req.Msg.GetVid())
	if err := validateVID("vid", vid); err != nil {
		return nil, ToConnectError(err)
	}
	vrf := strings.TrimSpace(req.Msg.GetVrf())
	if err := c.AddVNI(vni, vid, vrf, vrf != ""); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.AddVNIResponse{}), nil
}

func (h *VXLANHandler) DeleteVNI(
	_ context.Context,
	req *connect.Request[mgmtv1.DeleteVNIRequest],
) (*connect.Response[mgmtv1.DeleteVNIResponse], error) {
	c, err := h.client()
	if err != nil {
		return nil, ToConnectError(err)
	}
	vni := int(req.Msg.GetVni())
	if err := validateVNI(vni); err != nil {
		return nil, ToConnectError(err)
	}
	if err := c.DelVNI(vni); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.DeleteVNIResponse{}), nil
}
