/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"os"
	"strings"

	"connectrpc.com/connect"
	"google.golang.org/protobuf/types/known/timestamppb"

	"github.com/salvaged-silicon/nosaic-switch/internal/config"
	"github.com/salvaged-silicon/nosaic-switch/internal/controller"
	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
	"github.com/salvaged-silicon/nosaic-switch/internal/version"
)

// SystemDeps provides the runtime sources behind SystemService. Nil function
// fields fall back to the live switch's version, /etc/nosaic/board, hostname,
// and RAM-boot marker.
type SystemDeps struct {
	Switch           switchapi.Switch
	ControllerStatus func() (controller.Status, error)
	Version          string
	Commit           string
	BoardID          func() string
	Hostname         func() string
	RAMBooted        func() bool
}

// SystemHandler implements mgmtv1connect.SystemServiceHandler.
type SystemHandler struct {
	deps SystemDeps
}

// NewSystemHandler returns a SystemService handler backed by deps.
func NewSystemHandler(deps SystemDeps) *SystemHandler {
	if deps.Version == "" {
		deps.Version = version.Version
	}
	if deps.Commit == "" {
		deps.Commit = version.Commit
	}
	if deps.BoardID == nil {
		deps.BoardID = readBoardID
	}
	if deps.Hostname == nil {
		deps.Hostname = func() string {
			h, _ := os.Hostname()
			return h
		}
	}
	if deps.RAMBooted == nil {
		deps.RAMBooted = config.RAMBooted
	}
	return &SystemHandler{deps: deps}
}

func readBoardID() string {
	b, err := os.ReadFile("/etc/nosaic/board")
	if err != nil {
		return ""
	}
	return strings.TrimSpace(string(b))
}

func (h *SystemHandler) GetSystemInfo(
	_ context.Context,
	_ *connect.Request[mgmtv1.GetSystemInfoRequest],
) (*connect.Response[mgmtv1.GetSystemInfoResponse], error) {
	resp := &mgmtv1.GetSystemInfoResponse{
		Version:   h.deps.Version,
		Commit:    h.deps.Commit,
		BoardId:   h.deps.BoardID(),
		Hostname:  h.deps.Hostname(),
		RamBooted: h.deps.RAMBooted(),
	}
	if h.deps.Switch != nil {
		resp.Capabilities = capsToProto(h.deps.Switch.Capabilities())
	}
	if h.deps.ControllerStatus != nil {
		st, err := h.deps.ControllerStatus()
		if err == nil {
			cs := &mgmtv1.ControllerStatus{
				Running:        true,
				Converged:      st.Converged,
				LastNosdPid:    int32(st.LastNosdPID),
				Reconciles:     int32(st.Reconciles),
				Revision:       int32(st.Revision),
				LastError:      st.LastError,
				ConfirmPending: st.ConfirmPending,
			}
			if !st.LastApplied.IsZero() {
				cs.LastApplied = timestamppb.New(st.LastApplied)
			}
			if !st.ConfirmDeadline.IsZero() {
				cs.ConfirmDeadline = timestamppb.New(st.ConfirmDeadline)
			}
			resp.Controller = cs
		} else {
			resp.Controller = &mgmtv1.ControllerStatus{Running: false}
		}
	}
	return connect.NewResponse(resp), nil
}

func capsToProto(c switchapi.Capabilities) *mgmtv1.Capabilities {
	return &mgmtv1.Capabilities{
		Contract:        c.Contract,
		Driver:          c.Driver,
		MaxPorts:        int32(c.MaxPorts),
		Vlans:           c.VLANs,
		MaxVlans:        int32(c.MaxVLANs),
		Svis:            c.SVIs,
		Lags:            c.LAGs,
		MaxLags:         int32(c.MaxLAGs),
		MaxLagMembers:   int32(c.MaxLAGMembers),
		Lacp:            c.LACP,
		Stp:             c.STP,
		Mlag:            c.MLAG,
		VirtualGateway:  c.VirtualGateway,
		VirtualGateway6: c.VirtualGateway6,
		MacAging:        c.MACAging,
		Qinq:            c.QinQ,
		L2Learning:      c.L2Learning,
		MaxFdb:          int32(c.MaxFDB),
		L3:              c.L3,
		MaxV4:           int32(c.MaxV4),
		MaxV6:           int32(c.MaxV6),
		Ipv6:            c.IPv6,
		Ecmp:            c.ECMP,
		MaxEcmp:         int32(c.MaxECMP),
		Acl:             c.ACL,
		AclSlices:       int32(c.ACLSlices),
		AclEntries:      int32(c.ACLEntries),
		Acl6:            c.ACL6,
		Acl6Entries:     int32(c.ACL6Entries),
		Counters:        c.Counters,
		Sfp:             c.SFP,
		Breakout:        c.Breakout,
		Vxlan:           c.VXLAN,
		CpuCounters:     c.CPUCounters,
	}
}
