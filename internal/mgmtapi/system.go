/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"fmt"
	"os"
	"strings"

	"connectrpc.com/connect"
	"google.golang.org/protobuf/types/known/timestamppb"

	"github.com/salvaged-silicon/nosaic-switch/internal/config"
	"github.com/salvaged-silicon/nosaic-switch/internal/controller"
	"github.com/salvaged-silicon/nosaic-switch/internal/frr"
	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1"
	nosdclient "github.com/salvaged-silicon/nosaic-switch/internal/nosd/client"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
	"github.com/salvaged-silicon/nosaic-switch/internal/verify"
	"github.com/salvaged-silicon/nosaic-switch/internal/version"
)

type asicPortsReader interface {
	ASICPorts() ([]nosdclient.ASICPort, error)
}

type asicRoutesReader interface {
	ASICRoutes() ([]nosdclient.ASICRoute, bool, error)
}

type vxlanReader interface {
	VXLAN() (switchapi.VXLANConfig, error)
}

// SystemDeps provides the runtime sources behind SystemService. Nil function
// fields fall back to the live switch's version, /etc/nosaic/board, hostname,
// and RAM-boot marker.
type SystemDeps struct {
	Switch             switchapi.Switch
	ControllerStatus   func() (controller.Status, error)
	RunningNetworkConf func() (string, error)
	FRR                FRRDeps
	LinuxPortState     func(name string) verify.LinuxPort
	ProcNetRoutePath   string
	Version            string
	Commit             string
	BoardID            func() string
	Hostname           func() string
	RAMBooted          func() bool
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
	deps.FRR = deps.FRR.withDefaults()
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

func (h *SystemHandler) VerifyPorts(
	_ context.Context,
	_ *connect.Request[mgmtv1.VerifyPortsRequest],
) (*connect.Response[mgmtv1.VerifyPortsResponse], error) {
	if h.deps.Switch == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	reader, ok := h.deps.Switch.(asicPortsReader)
	if !ok {
		return nil, ToConnectError(switchapi.Unsupported("verify ports"))
	}
	ps, err := reader.ASICPorts()
	if err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	checks, bad := verify.CheckPorts(ps, h.deps.LinuxPortState)
	findings := make([]*mgmtv1.VerifyFinding, 0, len(checks))
	for _, ch := range checks {
		p := ch.Port
		ls := ch.Linux
		lstate := "down"
		switch {
		case !ls.Present:
			lstate = "ABS"
		case ls.Up:
			lstate = "up"
		}
		addr := ls.Addr
		if addr == "" {
			addr = "-"
		}
		link := map[int]string{1: "up", 0: "DOWN"}[p.Link]
		if link == "" {
			link = "?"
		}
		cpu := map[int]string{1: "yes", 0: "NO"}[p.CPUMember]
		if cpu == "" {
			cpu = "?"
		}
		status := "ok"
		switch {
		case ch.Problem:
			status = "error"
		case ch.Info:
			status = "info"
		case ch.Verdict != "":
			status = "warn"
		}
		findings = append(findings, &mgmtv1.VerifyFinding{
			Subject:    p.Name,
			Status:     status,
			LinuxState: fmt.Sprintf("%s mtu=%d addr=%s", lstate, ls.MTU, addr),
			AsicState:  fmt.Sprintf("link=%s vlan=%d stp=%s cpu=%s", link, p.PVID, verify.STPName(p.STP), cpu),
			Verdict:    ch.Verdict,
		})
	}
	return connect.NewResponse(&mgmtv1.VerifyPortsResponse{
		Ok:       bad == 0,
		BadCount: int32(bad),
		Findings: findings,
	}), nil
}

func (h *SystemHandler) VerifyRoutes(
	_ context.Context,
	_ *connect.Request[mgmtv1.VerifyRoutesRequest],
) (*connect.Response[mgmtv1.VerifyRoutesResponse], error) {
	if h.deps.Switch == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	reader, ok := h.deps.Switch.(asicRoutesReader)
	if !ok {
		return nil, ToConnectError(switchapi.Unsupported("verify routes"))
	}
	chip, partial, err := reader.ASICRoutes()
	if err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	sum, err := verify.CheckRoutes(chip, h.deps.ProcNetRoutePath)
	if err != nil {
		return nil, ToConnectError(err)
	}
	findings := make([]*mgmtv1.VerifyFinding, 0, len(sum.Checks))
	for _, r := range sum.Checks {
		status := "ok"
		switch {
		case r.Missing:
			status = "error"
		case r.OnlyASIC:
			status = "warn"
		case r.Attached:
			status = "info"
		}
		findings = append(findings, &mgmtv1.VerifyFinding{
			Subject:    r.Prefix,
			Status:     status,
			LinuxState: r.Via,
			AsicState:  r.ASICState,
			Verdict:    r.Verdict,
		})
	}
	return connect.NewResponse(&mgmtv1.VerifyRoutesResponse{
		Ok:            sum.Missing == 0,
		Partial:       partial,
		MissingCount:  int32(sum.Missing),
		OnlyAsicCount: int32(sum.OnlyASIC),
		AttachedCount: int32(sum.Attached),
		Findings:      findings,
	}), nil
}

func (h *SystemHandler) VerifyDrift(
	_ context.Context,
	_ *connect.Request[mgmtv1.VerifyDriftRequest],
) (*connect.Response[mgmtv1.VerifyDriftResponse], error) {
	if h.deps.Switch == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	var netText string
	if h.deps.RunningNetworkConf != nil {
		var err error
		netText, err = h.deps.RunningNetworkConf()
		if err != nil {
			return nil, ToConnectError(err)
		}
	}
	desired, warns := controller.ParseNetworkConf(netText)
	if len(warns) > 0 {
		return nil, ToConnectError(fmt.Errorf("parsing network.conf: %s: %w", strings.Join(warns, "; "), ErrFailedPrecondition))
	}

	vlans, err := h.deps.Switch.VLANs()
	if err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	var vxlanCfg *switchapi.VXLANConfig
	if vr, ok := h.deps.Switch.(vxlanReader); ok {
		if vx, verr := vr.VXLAN(); verr == nil {
			vxlanCfg = &vx
		}
	}
	var frrVNIs []frr.EVPNVNI
	if h.deps.FRR.Available() {
		out, ferr := h.deps.FRR.Exec("show evpn vni json")
		if ferr != nil {
			return nil, ToConnectError(fmt.Errorf("querying FRR EVPN VNIs: %w", ferr))
		}
		parsed, perr := frr.ParseEVPNVNIs([]byte(out))
		if perr != nil {
			return nil, ToConnectError(fmt.Errorf("parsing FRR EVPN VNIs: %w", perr))
		}
		frrVNIs = parsed
	}

	drifts := controller.VerifyDrift(desired, vlans, vxlanCfg, frrVNIs)
	entries := make([]*mgmtv1.DriftEntry, 0, len(drifts))
	for _, d := range drifts {
		entries = append(entries, &mgmtv1.DriftEntry{
			Plane:    d.Plane,
			Object:   d.Object,
			Expected: d.Expected,
			Actual:   d.Actual,
		})
	}
	return connect.NewResponse(&mgmtv1.VerifyDriftResponse{
		Ok:     len(entries) == 0,
		Drifts: entries,
	}), nil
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
