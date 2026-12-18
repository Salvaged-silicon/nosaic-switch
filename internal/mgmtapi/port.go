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

// PortHandler implements mgmtv1connect.PortServiceHandler against switchapi.
type PortHandler struct {
	sw switchapi.Switch
}

// NewPortHandler returns a PortService handler backed by sw.
func NewPortHandler(sw switchapi.Switch) *PortHandler {
	return &PortHandler{sw: sw}
}

func (h *PortHandler) ListPorts(
	_ context.Context,
	_ *connect.Request[mgmtv1.ListPortsRequest],
) (*connect.Response[mgmtv1.ListPortsResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	ports, err := h.sw.Ports()
	if err != nil {
		return nil, ToConnectError(err)
	}
	out := make([]*mgmtv1.PortStatus, 0, len(ports))
	for _, p := range ports {
		st, err := h.sw.PortStatus(p.Name)
		if err != nil {
			return nil, ToConnectError(classifyPortErr(err))
		}
		out = append(out, portStatusToProto(st))
	}
	return connect.NewResponse(&mgmtv1.ListPortsResponse{Ports: out}), nil
}

func (h *PortHandler) GetPort(
	_ context.Context,
	req *connect.Request[mgmtv1.GetPortRequest],
) (*connect.Response[mgmtv1.GetPortResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	name := strings.TrimSpace(req.Msg.GetName())
	if name == "" {
		return nil, ToConnectError(fmt.Errorf("port name is required: %w", ErrInvalidArgument))
	}
	st, err := h.sw.PortStatus(name)
	if err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.GetPortResponse{Port: portStatusToProto(st)}), nil
}

func (h *PortHandler) GetPortCounters(
	_ context.Context,
	req *connect.Request[mgmtv1.GetPortCountersRequest],
) (*connect.Response[mgmtv1.GetPortCountersResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	names, err := h.resolvePortNames(req.Msg.GetName())
	if err != nil {
		return nil, ToConnectError(err)
	}
	entries := make([]*mgmtv1.PortCountersEntry, 0, len(names))
	for _, name := range names {
		c, err := h.sw.PortCounters(name)
		if err != nil {
			return nil, ToConnectError(classifyPortErr(err))
		}
		entries = append(entries, &mgmtv1.PortCountersEntry{
			Name: name,
			Counters: &mgmtv1.Counters{
				RxPackets: c.RxPackets,
				TxPackets: c.TxPackets,
				RxBytes:   c.RxBytes,
				TxBytes:   c.TxBytes,
				RxErrors:  c.RxErrors,
				TxErrors:  c.TxErrors,
				RxDrops:   c.RxDrops,
				TxDrops:   c.TxDrops,
			},
		})
	}
	return connect.NewResponse(&mgmtv1.GetPortCountersResponse{Ports: entries}), nil
}

func (h *PortHandler) GetPortCPUCounters(
	_ context.Context,
	req *connect.Request[mgmtv1.GetPortCPUCountersRequest],
) (*connect.Response[mgmtv1.GetPortCPUCountersResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	names, err := h.resolvePortNames(req.Msg.GetName())
	if err != nil {
		return nil, ToConnectError(err)
	}
	entries := make([]*mgmtv1.PortCPUCountersEntry, 0, len(names))
	for _, name := range names {
		c, err := h.sw.PortCPUCounters(name)
		if err != nil {
			return nil, ToConnectError(classifyPortErr(err))
		}
		entries = append(entries, &mgmtv1.PortCPUCountersEntry{
			Name: name,
			Counters: &mgmtv1.CPUCounters{
				ToCpuPackets:   c.ToCPUPackets,
				ToCpuBytes:     c.ToCPUBytes,
				FromCpuPackets: c.FromCPUPackets,
				FromCpuBytes:   c.FromCPUBytes,
				ToCpuDrops:     c.ToCPUDrops,
				FromCpuErrors:  c.FromCPUErrors,
			},
		})
	}
	return connect.NewResponse(&mgmtv1.GetPortCPUCountersResponse{Ports: entries}), nil
}

func (h *PortHandler) SetPortAdmin(
	_ context.Context,
	req *connect.Request[mgmtv1.SetPortAdminRequest],
) (*connect.Response[mgmtv1.SetPortAdminResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	name := strings.TrimSpace(req.Msg.GetName())
	if name == "" {
		return nil, ToConnectError(fmt.Errorf("port name is required: %w", ErrInvalidArgument))
	}
	if err := h.sw.SetPortAdmin(name, req.Msg.GetUp()); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.SetPortAdminResponse{}), nil
}

func (h *PortHandler) SetPortMTU(
	_ context.Context,
	req *connect.Request[mgmtv1.SetPortMTURequest],
) (*connect.Response[mgmtv1.SetPortMTUResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	name := strings.TrimSpace(req.Msg.GetName())
	if name == "" {
		return nil, ToConnectError(fmt.Errorf("port name is required: %w", ErrInvalidArgument))
	}
	mtu := int(req.Msg.GetMtu())
	if mtu <= 0 {
		return nil, ToConnectError(fmt.Errorf("mtu must be > 0: %w", ErrInvalidArgument))
	}
	if err := h.sw.SetPortMTU(name, mtu); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.SetPortMTUResponse{}), nil
}

func (h *PortHandler) SetPortBreakout(
	_ context.Context,
	req *connect.Request[mgmtv1.SetPortBreakoutRequest],
) (*connect.Response[mgmtv1.SetPortBreakoutResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	name := strings.TrimSpace(req.Msg.GetName())
	if name == "" {
		return nil, ToConnectError(fmt.Errorf("port name is required: %w", ErrInvalidArgument))
	}
	mode := strings.TrimSpace(req.Msg.GetMode())
	if mode == "" {
		return nil, ToConnectError(fmt.Errorf("breakout mode is required: %w", ErrInvalidArgument))
	}
	if err := h.sw.SetPortBreakout(name, mode); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.SetPortBreakoutResponse{}), nil
}

func (h *PortHandler) resolvePortNames(name string) ([]string, error) {
	name = strings.TrimSpace(name)
	if name != "" {
		return []string{name}, nil
	}
	ports, err := h.sw.Ports()
	if err != nil {
		return nil, err
	}
	names := make([]string, len(ports))
	for i, p := range ports {
		names[i] = p.Name
	}
	return names, nil
}

func portStatusToProto(st switchapi.PortStatus) *mgmtv1.PortStatus {
	return &mgmtv1.PortStatus{
		Name:       st.Name,
		AdminUp:    st.AdminUp,
		OperUp:     st.OperUp,
		SpeedMbps:  int32(st.SpeedMbps),
		FullDuplex: st.FullDuplex,
		Mtu:        int32(st.MTU),
	}
}

func classifyPortErr(err error) error {
	if err == nil {
		return nil
	}
	msg := strings.ToLower(err.Error())
	if strings.Contains(msg, "unknown port") || strings.Contains(msg, "no such port") {
		return fmt.Errorf("%v: %w", err, ErrNotFound)
	}
	return err
}
