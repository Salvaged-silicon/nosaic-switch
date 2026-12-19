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

// GatewayHandler implements mgmtv1connect.GatewayServiceHandler against
// switchapi.
type GatewayHandler struct {
	sw switchapi.Switch
}

// NewGatewayHandler returns a GatewayService handler backed by sw.
func NewGatewayHandler(sw switchapi.Switch) *GatewayHandler {
	return &GatewayHandler{sw: sw}
}

func (h *GatewayHandler) ListVirtualGateways(
	_ context.Context,
	_ *connect.Request[mgmtv1.ListVirtualGatewaysRequest],
) (*connect.Response[mgmtv1.ListVirtualGatewaysResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	gws, err := h.sw.VirtualGateways()
	if err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	out := make([]*mgmtv1.VirtualGateway, 0, len(gws))
	for _, g := range gws {
		out = append(out, &mgmtv1.VirtualGateway{
			Svi:     g.SVI,
			Address: g.Address.String(),
			Mac:     g.MAC,
		})
	}
	return connect.NewResponse(&mgmtv1.ListVirtualGatewaysResponse{Gateways: out}), nil
}

func (h *GatewayHandler) SetVirtualMAC(
	_ context.Context,
	req *connect.Request[mgmtv1.SetVirtualMACRequest],
) (*connect.Response[mgmtv1.SetVirtualMACResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	mac := strings.TrimSpace(req.Msg.GetMac())
	if mac == "" {
		return nil, ToConnectError(fmt.Errorf("mac is required: %w", ErrInvalidArgument))
	}
	if err := h.sw.SetVirtualMAC(mac); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.SetVirtualMACResponse{}), nil
}

func (h *GatewayHandler) AddVirtualGateway(
	_ context.Context,
	req *connect.Request[mgmtv1.AddVirtualGatewayRequest],
) (*connect.Response[mgmtv1.AddVirtualGatewayResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	svi := strings.TrimSpace(req.Msg.GetSvi())
	if svi == "" {
		return nil, ToConnectError(fmt.Errorf("svi is required: %w", ErrInvalidArgument))
	}
	pfx, err := netip.ParsePrefix(strings.TrimSpace(req.Msg.GetAddress()))
	if err != nil {
		return nil, ToConnectError(fmt.Errorf("invalid gateway address %q: %v: %w", req.Msg.GetAddress(), err, ErrInvalidArgument))
	}
	if err := h.sw.AddVirtualGateway(svi, pfx); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.AddVirtualGatewayResponse{}), nil
}

func (h *GatewayHandler) DeleteVirtualGateway(
	_ context.Context,
	req *connect.Request[mgmtv1.DeleteVirtualGatewayRequest],
) (*connect.Response[mgmtv1.DeleteVirtualGatewayResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	svi := strings.TrimSpace(req.Msg.GetSvi())
	if svi == "" {
		return nil, ToConnectError(fmt.Errorf("svi is required: %w", ErrInvalidArgument))
	}
	pfx, err := netip.ParsePrefix(strings.TrimSpace(req.Msg.GetAddress()))
	if err != nil {
		return nil, ToConnectError(fmt.Errorf("invalid gateway address %q: %v: %w", req.Msg.GetAddress(), err, ErrInvalidArgument))
	}
	if err := h.sw.DelVirtualGateway(svi, pfx); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.DeleteVirtualGatewayResponse{}), nil
}
