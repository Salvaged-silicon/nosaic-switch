/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"fmt"
	"strings"

	"connectrpc.com/connect"

	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

// VLANHandler implements mgmtv1connect.VLANServiceHandler against switchapi.
type VLANHandler struct {
	sw switchapi.Switch
}

// NewVLANHandler returns a VLANService handler backed by sw.
func NewVLANHandler(sw switchapi.Switch) *VLANHandler {
	return &VLANHandler{sw: sw}
}

func validateVID(label string, vid int) error {
	if vid < 1 || vid > 4094 {
		return fmt.Errorf("%s %d is outside 1..4094: %w", label, vid, ErrInvalidArgument)
	}
	return nil
}

func (h *VLANHandler) ListVLANs(
	_ context.Context,
	_ *connect.Request[mgmtv1.ListVLANsRequest],
) (*connect.Response[mgmtv1.ListVLANsResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	vlans, err := h.sw.VLANs()
	if err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	out := make([]*mgmtv1.VLAN, 0, len(vlans))
	for _, v := range vlans {
		members := make([]*mgmtv1.VLANMember, 0, len(v.Members))
		for _, m := range v.Members {
			members = append(members, &mgmtv1.VLANMember{
				Port:   m.Port,
				Tagged: m.Tagged,
				Tunnel: m.Tunnel,
				Svid:   int32(m.SVID),
				Tpid:   int32(m.TPID),
			})
		}
		out = append(out, &mgmtv1.VLAN{
			Vid:     int32(v.VID),
			Svi:     v.SVI,
			Members: members,
		})
	}
	return connect.NewResponse(&mgmtv1.ListVLANsResponse{Vlans: out}), nil
}

func (h *VLANHandler) AddVLAN(
	_ context.Context,
	req *connect.Request[mgmtv1.AddVLANRequest],
) (*connect.Response[mgmtv1.AddVLANResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	vid := int(req.Msg.GetVid())
	if err := validateVID("vid", vid); err != nil {
		return nil, ToConnectError(err)
	}
	if err := h.sw.AddVLAN(vid); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.AddVLANResponse{}), nil
}

func (h *VLANHandler) DeleteVLAN(
	_ context.Context,
	req *connect.Request[mgmtv1.DeleteVLANRequest],
) (*connect.Response[mgmtv1.DeleteVLANResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	vid := int(req.Msg.GetVid())
	if err := validateVID("vid", vid); err != nil {
		return nil, ToConnectError(err)
	}
	if err := h.sw.DelVLAN(vid); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.DeleteVLANResponse{}), nil
}

func (h *VLANHandler) SetPortVLAN(
	_ context.Context,
	req *connect.Request[mgmtv1.SetPortVLANRequest],
) (*connect.Response[mgmtv1.SetPortVLANResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	port := strings.TrimSpace(req.Msg.GetPort())
	if port == "" {
		return nil, ToConnectError(fmt.Errorf("port is required: %w", ErrInvalidArgument))
	}
	vid := int(req.Msg.GetVid())
	if err := validateVID("vid", vid); err != nil {
		return nil, ToConnectError(err)
	}
	if err := h.sw.SetPortVLAN(port, vid, req.Msg.GetTagged()); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.SetPortVLANResponse{}), nil
}

func (h *VLANHandler) DeletePortVLAN(
	_ context.Context,
	req *connect.Request[mgmtv1.DeletePortVLANRequest],
) (*connect.Response[mgmtv1.DeletePortVLANResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	port := strings.TrimSpace(req.Msg.GetPort())
	if port == "" {
		return nil, ToConnectError(fmt.Errorf("port is required: %w", ErrInvalidArgument))
	}
	vid := int(req.Msg.GetVid())
	if err := validateVID("vid", vid); err != nil {
		return nil, ToConnectError(err)
	}
	if err := h.sw.DelPortVLAN(port, vid); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.DeletePortVLANResponse{}), nil
}

func (h *VLANHandler) SetPortTunnel(
	_ context.Context,
	req *connect.Request[mgmtv1.SetPortTunnelRequest],
) (*connect.Response[mgmtv1.SetPortTunnelResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	port := strings.TrimSpace(req.Msg.GetPort())
	if port == "" {
		return nil, ToConnectError(fmt.Errorf("port is required: %w", ErrInvalidArgument))
	}
	svid := int(req.Msg.GetSvid())
	if err := validateVID("svid", svid); err != nil {
		return nil, ToConnectError(err)
	}
	cvid := int(req.Msg.GetCvid())
	if cvid != 0 {
		if err := validateVID("cvid", cvid); err != nil {
			return nil, ToConnectError(err)
		}
		if cvid == svid {
			return nil, ToConnectError(fmt.Errorf("cvid must differ from svid: %w", ErrInvalidArgument))
		}
	}
	if err := h.sw.SetPortTunnel(port, svid, cvid); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.SetPortTunnelResponse{}), nil
}

func (h *VLANHandler) SetPortTPID(
	_ context.Context,
	req *connect.Request[mgmtv1.SetPortTPIDRequest],
) (*connect.Response[mgmtv1.SetPortTPIDResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	port := strings.TrimSpace(req.Msg.GetPort())
	if port == "" {
		return nil, ToConnectError(fmt.Errorf("port is required: %w", ErrInvalidArgument))
	}
	tpid := int(req.Msg.GetTpid())
	if tpid < 0 || tpid > 0xffff {
		return nil, ToConnectError(fmt.Errorf("tpid %#x is outside 0..0xffff: %w", tpid, ErrInvalidArgument))
	}
	if err := h.sw.SetPortTPID(port, tpid); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.SetPortTPIDResponse{}), nil
}

func (h *VLANHandler) AddSVI(
	_ context.Context,
	req *connect.Request[mgmtv1.AddSVIRequest],
) (*connect.Response[mgmtv1.AddSVIResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	vid := int(req.Msg.GetVid())
	if err := validateVID("vid", vid); err != nil {
		return nil, ToConnectError(err)
	}
	if err := h.sw.AddSVI(vid); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.AddSVIResponse{}), nil
}

func (h *VLANHandler) DeleteSVI(
	_ context.Context,
	req *connect.Request[mgmtv1.DeleteSVIRequest],
) (*connect.Response[mgmtv1.DeleteSVIResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	vid := int(req.Msg.GetVid())
	if err := validateVID("vid", vid); err != nil {
		return nil, ToConnectError(err)
	}
	if err := h.sw.DelSVI(vid); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.DeleteSVIResponse{}), nil
}
