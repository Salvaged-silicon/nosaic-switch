/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"fmt"
	"strings"

	"connectrpc.com/connect"

	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1"
	nosdclient "github.com/salvaged-silicon/nosaic-switch/internal/nosd/client"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

// LLDPClient is the optional LLDP extension exposed by *nosdclient.Client.
type LLDPClient interface {
	LLDP() ([]nosdclient.LLDPNeighbor, error)
	LLDPConfig() (nosdclient.LLDPConfig, error)
	SetLLDP(iface string, enabled bool) error
}

// LLDPHandler implements mgmtv1connect.LLDPServiceHandler.
type LLDPHandler struct {
	sw any
}

// NewLLDPHandler returns an LLDPService handler backed by sw (returning
// CodeUnimplemented when sw does not implement LLDPClient).
func NewLLDPHandler(sw any) *LLDPHandler {
	return &LLDPHandler{sw: sw}
}

func (h *LLDPHandler) client() (LLDPClient, error) {
	if h.sw == nil {
		return nil, fmt.Errorf("datapath unavailable: %w", ErrUnavailable)
	}
	c, ok := h.sw.(LLDPClient)
	if !ok {
		return nil, switchapi.Unsupported("LLDP")
	}
	return c, nil
}

func (h *LLDPHandler) ListLLDPNeighbors(
	_ context.Context,
	_ *connect.Request[mgmtv1.ListLLDPNeighborsRequest],
) (*connect.Response[mgmtv1.ListLLDPNeighborsResponse], error) {
	c, err := h.client()
	if err != nil {
		return nil, ToConnectError(err)
	}
	nbrs, err := c.LLDP()
	if err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	out := make([]*mgmtv1.LLDPNeighbor, 0, len(nbrs))
	for _, n := range nbrs {
		out = append(out, &mgmtv1.LLDPNeighbor{
			Local:    n.Local,
			Chassis:  n.Chassis,
			Port:     n.Port,
			SysName:  n.SysName,
			SysDesc:  n.SysDesc,
			PortDesc: n.PortDesc,
			Mgmt:     n.Mgmt,
			Ttl:      int32(n.TTL),
		})
	}
	return connect.NewResponse(&mgmtv1.ListLLDPNeighborsResponse{Neighbors: out}), nil
}

func (h *LLDPHandler) GetLLDPConfig(
	_ context.Context,
	_ *connect.Request[mgmtv1.GetLLDPConfigRequest],
) (*connect.Response[mgmtv1.GetLLDPConfigResponse], error) {
	c, err := h.client()
	if err != nil {
		return nil, ToConnectError(err)
	}
	cfg, err := c.LLDPConfig()
	if err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.GetLLDPConfigResponse{
		Enabled:  cfg.Enabled,
		Eth0:     cfg.Eth0,
		Disabled: cfg.Disabled,
	}), nil
}

func (h *LLDPHandler) SetLLDP(
	_ context.Context,
	req *connect.Request[mgmtv1.SetLLDPRequest],
) (*connect.Response[mgmtv1.SetLLDPResponse], error) {
	c, err := h.client()
	if err != nil {
		return nil, ToConnectError(err)
	}
	if err := c.SetLLDP(strings.TrimSpace(req.Msg.GetIface()), req.Msg.GetEnabled()); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.SetLLDPResponse{}), nil
}
