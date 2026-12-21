/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"errors"
	"fmt"
	"strings"
	"time"

	"connectrpc.com/connect"
	"google.golang.org/protobuf/types/known/timestamppb"

	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

const (
	defaultStreamInterval = 5 * time.Second
	minStreamInterval     = 500 * time.Millisecond
	maxStreamInterval     = 10 * time.Minute

	defaultWatchInterval = 2 * time.Second
	minWatchInterval     = 500 * time.Millisecond
	maxWatchInterval     = 60 * time.Second
)

// TelemetryHandler implements mgmtv1connect.TelemetryServiceHandler against
// switchapi.Switch for Connect / gRPC / gRPC-Web server-streaming consumers.
type TelemetryHandler struct {
	sw switchapi.Switch
	// minInterval allows unit tests to run faster than production bounds.
	minInterval time.Duration
}

// NewTelemetryHandler returns a TelemetryService handler backed by sw.
func NewTelemetryHandler(sw switchapi.Switch) *TelemetryHandler {
	return &TelemetryHandler{sw: sw}
}

func (h *TelemetryHandler) effectiveMin(floor time.Duration) time.Duration {
	if h.minInterval > 0 {
		return h.minInterval
	}
	return floor
}

func (h *TelemetryHandler) StreamCounters(
	ctx context.Context,
	req *connect.Request[mgmtv1.StreamCountersRequest],
	stream *connect.ServerStream[mgmtv1.StreamCountersResponse],
) error {
	if h.sw == nil {
		return ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	interval := defaultStreamInterval
	if ms := req.Msg.GetIntervalMs(); ms != 0 {
		interval = time.Duration(ms) * time.Millisecond
		minDur := h.effectiveMin(minStreamInterval)
		if interval < minDur || interval > maxStreamInterval {
			return ToConnectError(fmt.Errorf("interval_ms %d must be between %d and %d: %w",
				ms, minDur.Milliseconds(), maxStreamInterval.Milliseconds(), ErrInvalidArgument))
		}
	}
	maxSamples := int(req.Msg.GetMaxSamples())
	if maxSamples < 0 {
		return ToConnectError(fmt.Errorf("max_samples must be >= 0: %w", ErrInvalidArgument))
	}

	var wanted []string
	for _, p := range req.Msg.GetPorts() {
		if p = strings.TrimSpace(p); p != "" {
			wanted = append(wanted, p)
		}
	}
	includeCPU := req.Msg.GetIncludeCpu()

	sampleOnce := func() error {
		names := wanted
		if len(names) == 0 {
			ports, err := h.sw.Ports()
			if err != nil {
				return ToConnectError(classifyPortErr(err))
			}
			names = make([]string, len(ports))
			for i, p := range ports {
				names[i] = p.Name
			}
		}

		msg := &mgmtv1.StreamCountersResponse{
			Timestamp: timestamppb.Now(),
			Ports:     make([]*mgmtv1.PortCountersEntry, 0, len(names)),
		}
		for _, name := range names {
			c, err := h.sw.PortCounters(name)
			if err != nil {
				return ToConnectError(classifyPortErr(err))
			}
			msg.Ports = append(msg.Ports, &mgmtv1.PortCountersEntry{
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
		if includeCPU {
			msg.CpuPorts = make([]*mgmtv1.PortCPUCountersEntry, 0, len(names))
			for _, name := range names {
				c, err := h.sw.PortCPUCounters(name)
				if err != nil {
					return ToConnectError(classifyPortErr(err))
				}
				msg.CpuPorts = append(msg.CpuPorts, &mgmtv1.PortCPUCountersEntry{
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
		}
		return stream.Send(msg)
	}

	sent := 0
	if err := sampleOnce(); err != nil {
		return err
	}
	sent++
	if maxSamples > 0 && sent >= maxSamples {
		return nil
	}

	t := time.NewTicker(interval)
	defer t.Stop()
	for {
		select {
		case <-ctx.Done():
			return nil
		case <-t.C:
			if err := sampleOnce(); err != nil {
				return err
			}
			sent++
			if maxSamples > 0 && sent >= maxSamples {
				return nil
			}
		}
	}
}

type portSnap struct {
	adminUp bool
	operUp  bool
	speed   int
}

type stpSnap struct {
	valid   bool
	enabled bool
	rootID  string
	changes int
	ports   map[string]string
}

type mlagSnap struct {
	valid     bool
	enabled   bool
	role      string
	peerAlive bool
	heartbeat bool
	ifaces    map[string]string
}

func (h *TelemetryHandler) WatchEvents(
	ctx context.Context,
	req *connect.Request[mgmtv1.WatchEventsRequest],
	stream *connect.ServerStream[mgmtv1.WatchEventsResponse],
) error {
	if h.sw == nil {
		return ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	interval := defaultWatchInterval
	if ms := req.Msg.GetPollIntervalMs(); ms != 0 {
		interval = time.Duration(ms) * time.Millisecond
		minDur := h.effectiveMin(minWatchInterval)
		if interval < minDur || interval > maxWatchInterval {
			return ToConnectError(fmt.Errorf("poll_interval_ms %d must be between %d and %d: %w",
				ms, minDur.Milliseconds(), maxWatchInterval.Milliseconds(), ErrInvalidArgument))
		}
	}

	prevPorts := map[string]portSnap{}
	var prevSTP stpSnap
	var prevMLAG mlagSnap
	first := true

	emit := func(kind, subject, summary string) error {
		return stream.Send(&mgmtv1.WatchEventsResponse{
			Timestamp: timestamppb.Now(),
			Kind:      kind,
			Subject:   subject,
			Summary:   summary,
		})
	}

	poll := func() error {
		emitNow := !first || req.Msg.GetIncludeInitial()

		ports, err := h.sw.Ports()
		if err != nil {
			return ToConnectError(classifyPortErr(err))
		}
		for _, p := range ports {
			st, err := h.sw.PortStatus(p.Name)
			if err != nil {
				continue
			}
			cur := portSnap{adminUp: st.AdminUp, operUp: st.OperUp, speed: st.SpeedMbps}
			prev, seen := prevPorts[p.Name]
			if !seen || cur != prev {
				prevPorts[p.Name] = cur
				if emitNow {
					if err := emit("port.link", p.Name,
						fmt.Sprintf("admin=%v oper=%v speed=%dMbps", cur.adminUp, cur.operUp, cur.speed)); err != nil {
						return err
					}
				}
			}
		}

		if stp, err := h.sw.STP(); err == nil {
			curPorts := make(map[string]string, len(stp.Ports))
			for _, sp := range stp.Ports {
				curPorts[sp.Port] = fmt.Sprintf("%s/%s/%s", sp.Role, sp.State, sp.Guard)
			}
			if !prevSTP.valid || prevSTP.enabled != stp.Enabled || prevSTP.rootID != stp.RootID || prevSTP.changes != stp.TopologyChanges {
				if emitNow {
					if err := emit("stp.change", "stp",
						fmt.Sprintf("enabled=%v root=%s changes=%d", stp.Enabled, stp.RootID, stp.TopologyChanges)); err != nil {
						return err
					}
				}
			}
			for name, val := range curPorts {
				if prevSTP.ports[name] != val {
					if emitNow {
						if err := emit("stp.change", name, val); err != nil {
							return err
						}
					}
				}
			}
			prevSTP = stpSnap{
				valid:   true,
				enabled: stp.Enabled,
				rootID:  stp.RootID,
				changes: stp.TopologyChanges,
				ports:   curPorts,
			}
		} else if !errors.Is(err, switchapi.ErrUnsupported) {
			return ToConnectError(err)
		}

		if mlag, err := h.sw.MLAG(); err == nil {
			curIfaces := make(map[string]string, len(mlag.Interfaces))
			for _, mi := range mlag.Interfaces {
				curIfaces[mi.LAG] = fmt.Sprintf("%s/%s", mi.State, mi.Held)
			}
			if !prevMLAG.valid || prevMLAG.enabled != mlag.Enabled || prevMLAG.role != mlag.Role ||
				prevMLAG.peerAlive != mlag.PeerAlive || prevMLAG.heartbeat != mlag.Heartbeat {
				if emitNow {
					if err := emit("mlag.change", "mlag",
						fmt.Sprintf("enabled=%v role=%s peer_alive=%v heartbeat=%v",
							mlag.Enabled, mlag.Role, mlag.PeerAlive, mlag.Heartbeat)); err != nil {
						return err
					}
				}
			}
			for name, val := range curIfaces {
				if prevMLAG.ifaces[name] != val {
					if emitNow {
						if err := emit("mlag.change", name, val); err != nil {
							return err
						}
					}
				}
			}
			prevMLAG = mlagSnap{
				valid:     true,
				enabled:   mlag.Enabled,
				role:      mlag.Role,
				peerAlive: mlag.PeerAlive,
				heartbeat: mlag.Heartbeat,
				ifaces:    curIfaces,
			}
		} else if !errors.Is(err, switchapi.ErrUnsupported) {
			return ToConnectError(err)
		}

		first = false
		return nil
	}

	if err := poll(); err != nil {
		return err
	}

	t := time.NewTicker(interval)
	defer t.Stop()
	for {
		select {
		case <-ctx.Done():
			return nil
		case <-t.C:
			if err := poll(); err != nil {
				return err
			}
		}
	}
}
