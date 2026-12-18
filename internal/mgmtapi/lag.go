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

// LAGHandler implements mgmtv1connect.LAGServiceHandler against switchapi.
type LAGHandler struct {
	sw switchapi.Switch
}

// NewLAGHandler returns a LAGService handler backed by sw.
func NewLAGHandler(sw switchapi.Switch) *LAGHandler {
	return &LAGHandler{sw: sw}
}

func (h *LAGHandler) ListLAGs(
	_ context.Context,
	_ *connect.Request[mgmtv1.ListLAGsRequest],
) (*connect.Response[mgmtv1.ListLAGsResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	lags, err := h.sw.LAGs()
	if err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	out := make([]*mgmtv1.LAG, 0, len(lags))
	for _, g := range lags {
		members := make([]*mgmtv1.LAGMember, 0, len(g.Members))
		for _, m := range g.Members {
			members = append(members, &mgmtv1.LAGMember{
				Port:   m.Port,
				Active: m.Active,
			})
		}
		out = append(out, &mgmtv1.LAG{
			Name:    g.Name,
			Lacp:    g.LACP,
			Members: members,
			Mlag:    int32(g.MLAG),
			Options: &mgmtv1.LAGOptions{
				Rate:         g.Options.Rate,
				Passive:      g.Options.Passive,
				PortPriority: int32(g.Options.PortPriority),
			},
			SystemPriority: int32(g.SystemPriority),
		})
	}
	return connect.NewResponse(&mgmtv1.ListLAGsResponse{Lags: out}), nil
}

func (h *LAGHandler) AddLAG(
	_ context.Context,
	req *connect.Request[mgmtv1.AddLAGRequest],
) (*connect.Response[mgmtv1.AddLAGResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	name := strings.TrimSpace(req.Msg.GetName())
	if name == "" {
		return nil, ToConnectError(fmt.Errorf("lag name is required: %w", ErrInvalidArgument))
	}
	if err := h.sw.AddLAG(name, req.Msg.GetLacp()); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.AddLAGResponse{}), nil
}

func (h *LAGHandler) DeleteLAG(
	_ context.Context,
	req *connect.Request[mgmtv1.DeleteLAGRequest],
) (*connect.Response[mgmtv1.DeleteLAGResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	name := strings.TrimSpace(req.Msg.GetName())
	if name == "" {
		return nil, ToConnectError(fmt.Errorf("lag name is required: %w", ErrInvalidArgument))
	}
	if err := h.sw.DelLAG(name); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.DeleteLAGResponse{}), nil
}

func (h *LAGHandler) SetLAGMembers(
	_ context.Context,
	req *connect.Request[mgmtv1.SetLAGMembersRequest],
) (*connect.Response[mgmtv1.SetLAGMembersResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	name := strings.TrimSpace(req.Msg.GetName())
	if name == "" {
		return nil, ToConnectError(fmt.Errorf("lag name is required: %w", ErrInvalidArgument))
	}
	if err := h.sw.SetLAGMembers(name, req.Msg.GetPorts()); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.SetLAGMembersResponse{}), nil
}

func (h *LAGHandler) SetLAGOptions(
	_ context.Context,
	req *connect.Request[mgmtv1.SetLAGOptionsRequest],
) (*connect.Response[mgmtv1.SetLAGOptionsResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	name := strings.TrimSpace(req.Msg.GetName())
	if name == "" {
		return nil, ToConnectError(fmt.Errorf("lag name is required: %w", ErrInvalidArgument))
	}
	opts := req.Msg.GetOptions()
	rate := strings.TrimSpace(opts.GetRate())
	if rate != "" && rate != "fast" && rate != "slow" {
		return nil, ToConnectError(fmt.Errorf("lacp rate %q: expected fast or slow: %w", rate, ErrInvalidArgument))
	}
	prio := int(opts.GetPortPriority())
	if prio < 0 || prio > 65535 {
		return nil, ToConnectError(fmt.Errorf("port_priority %d is outside 0..65535: %w", prio, ErrInvalidArgument))
	}
	if err := h.sw.SetLAGOptions(name, switchapi.LAGOptions{
		Rate:         rate,
		Passive:      opts.GetPassive(),
		PortPriority: prio,
	}); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.SetLAGOptionsResponse{}), nil
}

func (h *LAGHandler) SetLACPSystemPriority(
	_ context.Context,
	req *connect.Request[mgmtv1.SetLACPSystemPriorityRequest],
) (*connect.Response[mgmtv1.SetLACPSystemPriorityResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	prio := int(req.Msg.GetPriority())
	if prio < 0 || prio > 65535 {
		return nil, ToConnectError(fmt.Errorf("system priority %d is outside 0..65535: %w", prio, ErrInvalidArgument))
	}
	if err := h.sw.SetLACPSystemPriority(prio); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.SetLACPSystemPriorityResponse{}), nil
}
