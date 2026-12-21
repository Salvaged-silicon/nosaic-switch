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

// STPHandler implements mgmtv1connect.STPServiceHandler against switchapi.
type STPHandler struct {
	sw switchapi.Switch
}

// NewSTPHandler returns an STPService handler backed by sw.
func NewSTPHandler(sw switchapi.Switch) *STPHandler {
	return &STPHandler{sw: sw}
}

func (h *STPHandler) GetSTP(
	_ context.Context,
	_ *connect.Request[mgmtv1.GetSTPRequest],
) (*connect.Response[mgmtv1.GetSTPResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	st, err := h.sw.STP()
	if err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	ports := make([]*mgmtv1.STPPort, 0, len(st.Ports))
	for _, p := range st.Ports {
		ports = append(ports, &mgmtv1.STPPort{
			Port:      p.Port,
			Role:      p.Role,
			State:     p.State,
			Edge:      p.Edge,
			Cost:      int32(p.Cost),
			Priority:  int32(p.Priority),
			BpduGuard: p.BPDUGuard,
			RootGuard: p.RootGuard,
			Guard:     p.Guard,
		})
	}
	return connect.NewResponse(&mgmtv1.GetSTPResponse{
		Status: &mgmtv1.STPStatus{
			Enabled:          st.Enabled,
			Priority:         int32(st.Priority),
			BridgeId:         st.BridgeID,
			RootId:           st.RootID,
			RootCost:         int32(st.RootCost),
			RootPort:         st.RootPort,
			TopologyChanges:  int32(st.TopologyChanges),
			Ports:            ports,
			HelloTime:        int32(st.HelloTime),
			ForwardDelay:     int32(st.ForwardDelay),
			MaxAge:           int32(st.MaxAge),
			RootHelloTime:    int32(st.RootHelloTime),
			RootForwardDelay: int32(st.RootForwardDelay),
			RootMaxAge:       int32(st.RootMaxAge),
		},
	}), nil
}

func (h *STPHandler) SetSTP(
	_ context.Context,
	req *connect.Request[mgmtv1.SetSTPRequest],
) (*connect.Response[mgmtv1.SetSTPResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	cfg := req.Msg.GetConfig()
	if cfg == nil {
		return nil, ToConnectError(fmt.Errorf("config is required: %w", ErrInvalidArgument))
	}
	prio := int(cfg.GetPriority())
	if prio < 0 || prio > 61440 || prio%4096 != 0 {
		return nil, ToConnectError(fmt.Errorf("stp priority %d must be 0..61440 in steps of 4096: %w", prio, ErrInvalidArgument))
	}
	hello := int(cfg.GetHelloTime())
	if hello != 0 && (hello < 1 || hello > 10) {
		return nil, ToConnectError(fmt.Errorf("stp hello_time %d must be 0 or 1..10 seconds: %w", hello, ErrInvalidArgument))
	}
	fwdDelay := int(cfg.GetForwardDelay())
	if fwdDelay != 0 && (fwdDelay < 4 || fwdDelay > 30) {
		return nil, ToConnectError(fmt.Errorf("stp forward_delay %d must be 0 or 4..30 seconds: %w", fwdDelay, ErrInvalidArgument))
	}
	maxAge := int(cfg.GetMaxAge())
	if maxAge != 0 && (maxAge < 6 || maxAge > 40) {
		return nil, ToConnectError(fmt.Errorf("stp max_age %d must be 0 or 6..40 seconds: %w", maxAge, ErrInvalidArgument))
	}
	// IEEE 802.1D-2004 17.14 cross-timer constraint:
	// 2 * (forward_delay - 1) >= max_age >= 2 * (hello_time + 1).
	effHello := hello
	if effHello == 0 {
		effHello = 2
	}
	effFwd := fwdDelay
	if effFwd == 0 {
		effFwd = 15
	}
	effMaxAge := maxAge
	if effMaxAge == 0 {
		effMaxAge = 20
	}
	if effMaxAge < 2*(effHello+1) || 2*(effFwd-1) < effMaxAge {
		return nil, ToConnectError(fmt.Errorf(
			"stp timers violate IEEE 802.1D (2*(forward_delay-1) >= max_age >= 2*(hello_time+1)): hello=%d forward_delay=%d max_age=%d: %w",
			effHello, effFwd, effMaxAge, ErrInvalidArgument))
	}
	if err := h.sw.SetSTP(switchapi.STPConfig{
		Enabled:      cfg.GetEnabled(),
		Priority:     prio,
		HelloTime:    hello,
		ForwardDelay: fwdDelay,
		MaxAge:       maxAge,
	}); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.SetSTPResponse{}), nil
}

func (h *STPHandler) SetSTPPort(
	_ context.Context,
	req *connect.Request[mgmtv1.SetSTPPortRequest],
) (*connect.Response[mgmtv1.SetSTPPortResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	name := strings.TrimSpace(req.Msg.GetName())
	if name == "" {
		return nil, ToConnectError(fmt.Errorf("port name is required: %w", ErrInvalidArgument))
	}
	cfg := req.Msg.GetConfig()
	if cfg == nil {
		return nil, ToConnectError(fmt.Errorf("config is required: %w", ErrInvalidArgument))
	}
	cost := int(cfg.GetCost())
	if cost < 0 || cost > 200000000 {
		return nil, ToConnectError(fmt.Errorf("stp port cost %d is outside 0..200000000: %w", cost, ErrInvalidArgument))
	}
	prio := int(cfg.GetPriority())
	if prio != 0 && (prio < 16 || prio > 240 || prio%16 != 0) {
		return nil, ToConnectError(fmt.Errorf("stp port priority %d must be 0 or 16..240 in steps of 16: %w", prio, ErrInvalidArgument))
	}
	if err := h.sw.SetSTPPort(name, switchapi.STPPortConfig{
		Edge:      cfg.GetEdge(),
		Cost:      cost,
		Priority:  prio,
		BPDUGuard: cfg.GetBpduGuard(),
		RootGuard: cfg.GetRootGuard(),
	}); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.SetSTPPortResponse{}), nil
}
