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

type routesPartialReader interface {
	RoutesPartial() ([]switchapi.Route, bool, error)
}

// RouteHandler implements mgmtv1connect.RouteServiceHandler against switchapi.
type RouteHandler struct {
	sw switchapi.Switch
}

// NewRouteHandler returns a RouteService handler backed by sw.
func NewRouteHandler(sw switchapi.Switch) *RouteHandler {
	return &RouteHandler{sw: sw}
}

func (h *RouteHandler) AddAddress(
	_ context.Context,
	req *connect.Request[mgmtv1.AddAddressRequest],
) (*connect.Response[mgmtv1.AddAddressResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	port := strings.TrimSpace(req.Msg.GetPort())
	if port == "" {
		return nil, ToConnectError(fmt.Errorf("port is required: %w", ErrInvalidArgument))
	}
	pfx, err := netip.ParsePrefix(strings.TrimSpace(req.Msg.GetPrefix()))
	if err != nil {
		return nil, ToConnectError(fmt.Errorf("invalid prefix %q: %v: %w", req.Msg.GetPrefix(), err, ErrInvalidArgument))
	}
	if err := h.sw.AddAddress(port, pfx); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.AddAddressResponse{}), nil
}

func (h *RouteHandler) DeleteAddress(
	_ context.Context,
	req *connect.Request[mgmtv1.DeleteAddressRequest],
) (*connect.Response[mgmtv1.DeleteAddressResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	port := strings.TrimSpace(req.Msg.GetPort())
	if port == "" {
		return nil, ToConnectError(fmt.Errorf("port is required: %w", ErrInvalidArgument))
	}
	pfx, err := netip.ParsePrefix(strings.TrimSpace(req.Msg.GetPrefix()))
	if err != nil {
		return nil, ToConnectError(fmt.Errorf("invalid prefix %q: %v: %w", req.Msg.GetPrefix(), err, ErrInvalidArgument))
	}
	if err := h.sw.DelAddress(port, pfx); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.DeleteAddressResponse{}), nil
}

func (h *RouteHandler) ListRoutes(
	_ context.Context,
	_ *connect.Request[mgmtv1.ListRoutesRequest],
) (*connect.Response[mgmtv1.ListRoutesResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	var (
		routes  []switchapi.Route
		partial bool
		err     error
	)
	if pr, ok := h.sw.(routesPartialReader); ok {
		routes, partial, err = pr.RoutesPartial()
	} else {
		routes, err = h.sw.Routes()
	}
	if err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	out := make([]*mgmtv1.Route, 0, len(routes))
	for _, r := range routes {
		hops := make([]*mgmtv1.NextHop, 0, len(r.NextHops))
		for _, nh := range r.NextHops {
			hops = append(hops, &mgmtv1.NextHop{
				Via:  nh.Via.String(),
				Port: nh.Port,
			})
		}
		out = append(out, &mgmtv1.Route{
			Prefix:   r.Prefix.String(),
			NextHops: hops,
		})
	}
	return connect.NewResponse(&mgmtv1.ListRoutesResponse{
		Routes:  out,
		Partial: partial,
	}), nil
}

func (h *RouteHandler) AddRoute(
	_ context.Context,
	req *connect.Request[mgmtv1.AddRouteRequest],
) (*connect.Response[mgmtv1.AddRouteResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	r := req.Msg.GetRoute()
	if r == nil {
		return nil, ToConnectError(fmt.Errorf("route is required: %w", ErrInvalidArgument))
	}
	pfx, err := netip.ParsePrefix(strings.TrimSpace(r.GetPrefix()))
	if err != nil {
		return nil, ToConnectError(fmt.Errorf("invalid route prefix %q: %v: %w", r.GetPrefix(), err, ErrInvalidArgument))
	}
	if len(r.GetNextHops()) == 0 {
		return nil, ToConnectError(fmt.Errorf("at least one next_hop is required: %w", ErrInvalidArgument))
	}
	hops := make([]switchapi.NextHop, 0, len(r.GetNextHops()))
	for _, nh := range r.GetNextHops() {
		via, err := netip.ParseAddr(strings.TrimSpace(nh.GetVia()))
		if err != nil {
			return nil, ToConnectError(fmt.Errorf("invalid next-hop address %q: %v: %w", nh.GetVia(), err, ErrInvalidArgument))
		}
		port := strings.TrimSpace(nh.GetPort())
		if port == "" {
			return nil, ToConnectError(fmt.Errorf("next-hop port is required: %w", ErrInvalidArgument))
		}
		hops = append(hops, switchapi.NextHop{Via: via, Port: port})
	}
	if err := h.sw.AddRoute(switchapi.Route{Prefix: pfx, NextHops: hops}); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.AddRouteResponse{}), nil
}

func (h *RouteHandler) DeleteRoute(
	_ context.Context,
	req *connect.Request[mgmtv1.DeleteRouteRequest],
) (*connect.Response[mgmtv1.DeleteRouteResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	pfx, err := netip.ParsePrefix(strings.TrimSpace(req.Msg.GetPrefix()))
	if err != nil {
		return nil, ToConnectError(fmt.Errorf("invalid route prefix %q: %v: %w", req.Msg.GetPrefix(), err, ErrInvalidArgument))
	}
	if err := h.sw.DelRoute(pfx); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.DeleteRouteResponse{}), nil
}
