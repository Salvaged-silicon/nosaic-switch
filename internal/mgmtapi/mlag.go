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

// MLAGHandler implements mgmtv1connect.MLAGServiceHandler against switchapi.
type MLAGHandler struct {
	sw switchapi.Switch
}

// NewMLAGHandler returns an MLAGService handler backed by sw.
func NewMLAGHandler(sw switchapi.Switch) *MLAGHandler {
	return &MLAGHandler{sw: sw}
}

func (h *MLAGHandler) GetMLAG(
	_ context.Context,
	_ *connect.Request[mgmtv1.GetMLAGRequest],
) (*connect.Response[mgmtv1.GetMLAGResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	st, err := h.sw.MLAG()
	if err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	ifaces := make([]*mgmtv1.MLAGInterface, 0, len(st.Interfaces))
	for _, m := range st.Interfaces {
		ifaces = append(ifaces, &mgmtv1.MLAGInterface{
			Lag:         m.LAG,
			Id:          int32(m.ID),
			Local:       m.Local,
			Peer:        m.Peer,
			State:       m.State,
			Held:        m.Held,
			HeldSeconds: int32(m.HeldSeconds),
		})
	}
	return connect.NewResponse(&mgmtv1.GetMLAGResponse{
		Status: &mgmtv1.MLAGStatus{
			Enabled:       st.Enabled,
			Role:          st.Role,
			PeerLink:      st.PeerLink,
			PeerLinkUp:    st.PeerLinkUp,
			PeerAlive:     st.PeerAlive,
			Heartbeat:     st.Heartbeat,
			Peer:          st.Peer,
			SystemId:      st.SystemID,
			Interfaces:    ifaces,
			SyncedMacs:    int32(st.SyncedMACs),
			PeerAddress:   st.PeerAddress,
			Priority:      int32(st.Priority),
			HelloMs:       int32(st.HelloMs),
			DeadMs:        int32(st.DeadMs),
			SettleMs:      int32(st.SettleMs),
			HeartbeatPort: int32(st.HeartbeatPort),
			ReloadDelay:   int32(st.ReloadDelay),
		},
	}), nil
}

func (h *MLAGHandler) SetMLAG(
	_ context.Context,
	req *connect.Request[mgmtv1.SetMLAGRequest],
) (*connect.Response[mgmtv1.SetMLAGResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	cfg := req.Msg.GetConfig()
	if cfg == nil {
		return nil, ToConnectError(fmt.Errorf("config is required: %w", ErrInvalidArgument))
	}
	if cfg.GetEnabled() && strings.TrimSpace(cfg.GetPeerLink()) == "" {
		return nil, ToConnectError(fmt.Errorf("peer_link is required when mlag is enabled: %w", ErrInvalidArgument))
	}
	if cfg.GetPriority() < 0 || cfg.GetPriority() > 65535 {
		return nil, ToConnectError(fmt.Errorf("mlag priority %d is outside 0..65535: %w", cfg.GetPriority(), ErrInvalidArgument))
	}
	if cfg.GetReloadDelay() < 0 || cfg.GetReloadDelay() > 3600 {
		return nil, ToConnectError(fmt.Errorf("reload_delay %d is outside 0..3600: %w", cfg.GetReloadDelay(), ErrInvalidArgument))
	}
	if hms := cfg.GetHelloMs(); hms != 0 && (hms < 100 || hms > 60000) {
		return nil, ToConnectError(fmt.Errorf("hello_ms %d must be 0 or 100..60000: %w", hms, ErrInvalidArgument))
	}
	if dms := cfg.GetDeadMs(); dms != 0 && (dms < 300 || dms > 300000) {
		return nil, ToConnectError(fmt.Errorf("dead_ms %d must be 0 or 300..300000: %w", dms, ErrInvalidArgument))
	}
	if sms := cfg.GetSettleMs(); sms < 0 || sms > 300000 {
		return nil, ToConnectError(fmt.Errorf("settle_ms %d is outside 0..300000: %w", sms, ErrInvalidArgument))
	}
	if cfg.GetHeartbeatPort() < 0 || cfg.GetHeartbeatPort() > 65535 {
		return nil, ToConnectError(fmt.Errorf("heartbeat_port %d is outside 0..65535: %w", cfg.GetHeartbeatPort(), ErrInvalidArgument))
	}
	if err := h.sw.SetMLAG(switchapi.MLAGConfig{
		Enabled:       cfg.GetEnabled(),
		PeerLink:      strings.TrimSpace(cfg.GetPeerLink()),
		PeerAddress:   strings.TrimSpace(cfg.GetPeerAddress()),
		Priority:      int(cfg.GetPriority()),
		HelloMs:       int(cfg.GetHelloMs()),
		DeadMs:        int(cfg.GetDeadMs()),
		SettleMs:      int(cfg.GetSettleMs()),
		HeartbeatPort: int(cfg.GetHeartbeatPort()),
		ReloadDelay:   int(cfg.GetReloadDelay()),
	}); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.SetMLAGResponse{}), nil
}

func (h *MLAGHandler) SetLAGMLAG(
	_ context.Context,
	req *connect.Request[mgmtv1.SetLAGMLAGRequest],
) (*connect.Response[mgmtv1.SetLAGMLAGResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	name := strings.TrimSpace(req.Msg.GetName())
	if name == "" {
		return nil, ToConnectError(fmt.Errorf("lag name is required: %w", ErrInvalidArgument))
	}
	id := int(req.Msg.GetId())
	if id < 0 || id > switchapi.MLAGMaxID {
		return nil, ToConnectError(fmt.Errorf("mlag id %d is outside 0..%d: %w", id, switchapi.MLAGMaxID, ErrInvalidArgument))
	}
	if err := h.sw.SetLAGMLAG(name, id); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.SetLAGMLAGResponse{}), nil
}
