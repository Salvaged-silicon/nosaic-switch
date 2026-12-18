/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"fmt"

	"connectrpc.com/connect"

	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

type fdbPartialReader interface {
	FDBPartial() ([]switchapi.FDBEntry, bool, error)
}

// MACHandler implements mgmtv1connect.MACServiceHandler against switchapi.
type MACHandler struct {
	sw switchapi.Switch
}

// NewMACHandler returns a MACService handler backed by sw.
func NewMACHandler(sw switchapi.Switch) *MACHandler {
	return &MACHandler{sw: sw}
}

func (h *MACHandler) ListFDB(
	_ context.Context,
	_ *connect.Request[mgmtv1.ListFDBRequest],
) (*connect.Response[mgmtv1.ListFDBResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	var (
		entries []switchapi.FDBEntry
		partial bool
		err     error
	)
	if pr, ok := h.sw.(fdbPartialReader); ok {
		entries, partial, err = pr.FDBPartial()
	} else {
		entries, err = h.sw.FDB()
	}
	if err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	out := make([]*mgmtv1.FDBEntry, 0, len(entries))
	for _, e := range entries {
		out = append(out, &mgmtv1.FDBEntry{
			Mac:    e.MAC,
			Vlan:   int32(e.VLAN),
			Port:   e.Port,
			Static: e.Static,
		})
	}
	return connect.NewResponse(&mgmtv1.ListFDBResponse{
		Entries: out,
		Partial: partial,
	}), nil
}

func (h *MACHandler) GetMACAging(
	_ context.Context,
	_ *connect.Request[mgmtv1.GetMACAgingRequest],
) (*connect.Response[mgmtv1.GetMACAgingResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	sec, err := h.sw.MACAging()
	if err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.GetMACAgingResponse{Seconds: int32(sec)}), nil
}

func (h *MACHandler) SetMACAging(
	_ context.Context,
	req *connect.Request[mgmtv1.SetMACAgingRequest],
) (*connect.Response[mgmtv1.SetMACAgingResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	sec := int(req.Msg.GetSeconds())
	if sec < 0 || (sec > 0 && sec < 10) || sec > 1000000 {
		return nil, ToConnectError(fmt.Errorf("mac aging %d must be 0 or 10..1000000 seconds: %w", sec, ErrInvalidArgument))
	}
	if err := h.sw.SetMACAging(sec); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.SetMACAgingResponse{}), nil
}
