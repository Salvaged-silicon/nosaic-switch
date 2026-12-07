// Package gnmi streams port statistics off the box over gNMI.
//
// It is a second northbound consumer of switchapi, architecturally parallel
// to the CLI: both talk to a Switch the same way, neither knows or cares
// whether that Switch is mem, virt, or a real ASIC on the other end of
// nosd's socket. Nothing here reaches into a datapath directly.
//
// Scope is deliberately narrow: read-only telemetry for the two counter
// families switchapi already has, PortCounters and PortCPUCounters. Set is
// refused outright (gnmipb.UnimplementedGNMIServer handles that), and
// Subscribe supports ONCE and STREAM+SAMPLE but not ON_CHANGE or POLL --
// those return an explicit error rather than silently behaving like SAMPLE,
// the same refuse-rather-than-downgrade rule switchapi's own capability
// model uses.
//
// Paths deliberately mirror OpenConfig's openconfig-interfaces shape for the
// ASIC counters, since a path real tooling already knows is worth more than
// one invented for this alone. CPU-punt counters have no OpenConfig
// equivalent, so they get a clearly-namespaced nosaic-cpu extension instead
// of overloading a path that means something else.
package gnmi

import (
	"context"
	"fmt"
	"time"

	gnmipb "github.com/openconfig/gnmi/proto/gnmi"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/status"

	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

// gNMIVersion is the spec version this server implements, reported in
// Capabilities -- not this package's own version, and not switchapi's.
const gNMIVersion = "0.10.0"

// modelName is reported in Capabilities. There is no YANG module behind it;
// gNMI does not require one to answer a path, and writing one for eight
// counters would be ceremony with no reader.
const modelName = "nosaic-port-stats"

// defaultSampleInterval is used when a STREAM subscription's sample_interval
// is 0, which the spec defines as "the target may choose."
const defaultSampleInterval = 10 * time.Second

// Server implements gnmipb.GNMIServer against a switchapi.Switch.
type Server struct {
	gnmipb.UnimplementedGNMIServer

	sw switchapi.Switch
}

// NewServer wraps sw, the same Switch the CLI and nosd's own conformance
// suite exercise.
func NewServer(sw switchapi.Switch) *Server {
	return &Server{sw: sw}
}

func (s *Server) Capabilities(context.Context, *gnmipb.CapabilityRequest) (*gnmipb.CapabilityResponse, error) {
	return &gnmipb.CapabilityResponse{
		SupportedModels: []*gnmipb.ModelData{
			{Name: modelName, Organization: "Salvaged Silicon", Version: "1.0.0"},
		},
		SupportedEncodings: []gnmipb.Encoding{gnmipb.Encoding_JSON, gnmipb.Encoding_JSON_IETF},
		GNMIVersion:        gNMIVersion,
	}, nil
}

func (s *Server) Get(ctx context.Context, req *gnmipb.GetRequest) (*gnmipb.GetResponse, error) {
	resp := &gnmipb.GetResponse{}
	now := time.Now().UnixNano()
	for _, p := range req.GetPath() {
		updates, err := s.updatesFor(p)
		if err != nil {
			return nil, err
		}
		resp.Notification = append(resp.Notification, &gnmipb.Notification{
			Timestamp: now,
			Update:    updates,
		})
	}
	return resp, nil
}

func (s *Server) Subscribe(stream gnmipb.GNMI_SubscribeServer) error {
	req, err := stream.Recv()
	if err != nil {
		return err
	}
	list := req.GetSubscribe()
	if list == nil {
		return status.Errorf(codes.Unimplemented, "poll subscriptions are not supported; send a SubscriptionList")
	}
	for _, sub := range list.GetSubscription() {
		if sub.GetMode() == gnmipb.SubscriptionMode_ON_CHANGE {
			return status.Errorf(codes.Unimplemented,
				"ON_CHANGE is not supported for %s; ask for SAMPLE", pathString(sub.GetPath()))
		}
	}

	if err := s.sendAll(stream, list.GetSubscription()); err != nil {
		return err
	}
	if err := stream.Send(&gnmipb.SubscribeResponse{
		Response: &gnmipb.SubscribeResponse_SyncResponse{SyncResponse: true},
	}); err != nil {
		return err
	}

	switch list.GetMode() {
	case gnmipb.SubscriptionList_ONCE:
		return nil
	case gnmipb.SubscriptionList_STREAM:
		return s.stream(stream, list.GetSubscription())
	default:
		return status.Errorf(codes.Unimplemented, "subscription mode %v is not supported", list.GetMode())
	}
}

// stream samples every subscription on its own interval until the client
// goes away. Independent tickers rather than one shared one, because
// nothing says every subscription in a SubscriptionList asked for the same
// cadence.
func (s *Server) stream(stream gnmipb.GNMI_SubscribeServer, subs []*gnmipb.Subscription) error {
	ctx := stream.Context()
	ticks := make(chan *gnmipb.Subscription)
	for _, sub := range subs {
		interval := time.Duration(sub.GetSampleInterval())
		if interval <= 0 {
			interval = defaultSampleInterval
		}
		go func(sub *gnmipb.Subscription, interval time.Duration) {
			t := time.NewTicker(interval)
			defer t.Stop()
			for {
				select {
				case <-ctx.Done():
					return
				case <-t.C:
					select {
					case ticks <- sub:
					case <-ctx.Done():
						return
					}
				}
			}
		}(sub, interval)
	}

	for {
		select {
		case <-ctx.Done():
			return nil
		case sub := <-ticks:
			if err := s.sendAll(stream, []*gnmipb.Subscription{sub}); err != nil {
				return err
			}
		}
	}
}

// sendAll polls every subscription's path once and sends the result as a
// single Notification, so a client sees one consistent timestamp per batch
// rather than one per path.
func (s *Server) sendAll(stream gnmipb.GNMI_SubscribeServer, subs []*gnmipb.Subscription) error {
	var all []*gnmipb.Update
	for _, sub := range subs {
		updates, err := s.updatesFor(sub.GetPath())
		if err != nil {
			return err
		}
		all = append(all, updates...)
	}
	if len(all) == 0 {
		return nil
	}
	return stream.Send(&gnmipb.SubscribeResponse{
		Response: &gnmipb.SubscribeResponse_Update{
			Update: &gnmipb.Notification{
				Timestamp: time.Now().UnixNano(),
				Update:    all,
			},
		},
	})
}

// target is what a path named, resolved against the fixed shape this server
// understands: /interfaces/interface[name=<port>]/state/counters/<leaf> for
// the ASIC's own MIB, and
// /interfaces/interface[name=<port>]/nosaic-cpu/state/<leaf> for CPU-punt
// counters. Either group, or the leaf within it, may be absent, meaning
// "all of them."
type target struct {
	port string // "" or "*" means every port
	asic bool   // the request named the ASIC group, specifically
	cpu  bool   // the request named the CPU group, specifically
	leaf string // "" means every leaf in whichever group(s) apply
}

func parsePath(p *gnmipb.Path) (target, error) {
	var t target
	elem := p.GetElem()
	if len(elem) == 0 {
		return t, nil
	}
	if elem[0].GetName() != "interfaces" {
		return t, status.Errorf(codes.InvalidArgument, "unknown root %q; this target only has /interfaces", elem[0].GetName())
	}
	if len(elem) == 1 {
		return t, nil
	}
	if elem[1].GetName() != "interface" {
		return t, status.Errorf(codes.InvalidArgument, "expected /interfaces/interface[name=...], got %q", elem[1].GetName())
	}
	t.port = elem[1].GetKey()["name"]
	if len(elem) == 2 {
		return t, nil
	}
	switch elem[2].GetName() {
	case "state":
		t.asic = true
		if len(elem) == 3 {
			return t, nil
		}
		if elem[3].GetName() != "counters" {
			return t, status.Errorf(codes.InvalidArgument, "expected .../state/counters, got %q", elem[3].GetName())
		}
		if len(elem) > 4 {
			t.leaf = elem[4].GetName()
		}
	case "nosaic-cpu":
		t.cpu = true
		if len(elem) == 3 {
			return t, nil
		}
		if elem[3].GetName() != "state" {
			return t, status.Errorf(codes.InvalidArgument, "expected .../nosaic-cpu/state, got %q", elem[3].GetName())
		}
		if len(elem) > 4 {
			t.leaf = elem[4].GetName()
		}
	default:
		return t, status.Errorf(codes.InvalidArgument, "unknown interface sub-path %q", elem[2].GetName())
	}
	return t, nil
}

// updatesFor resolves one gNMI path into the Updates it names.
//
// A group named explicitly -- .../state/counters, or .../nosaic-cpu/state
// -- that the datapath refuses is reported as an error: the caller asked
// for something specific and is owed the reason it did not get it. A bare
// port or /interfaces, which covers both groups at once, tolerates one
// group being unsupported (virt has no CPU counters, for instance) and
// returns whatever the other group has rather than failing outright.
func (s *Server) updatesFor(p *gnmipb.Path) ([]*gnmipb.Update, error) {
	t, err := parsePath(p)
	if err != nil {
		return nil, err
	}

	var ports []string
	if t.port == "" || t.port == "*" {
		pl, err := s.sw.Ports()
		if err != nil {
			return nil, err
		}
		for _, p := range pl {
			ports = append(ports, p.Name)
		}
	} else {
		ports = []string{t.port}
	}

	explicit := t.asic || t.cpu
	wantASIC := t.asic || !explicit
	wantCPU := t.cpu || !explicit

	var updates []*gnmipb.Update
	for _, port := range ports {
		if wantASIC {
			ctr, err := s.sw.PortCounters(port)
			switch {
			case err != nil && explicit:
				return nil, err
			case err != nil:
				// a bare request tolerates a missing group
			default:
				updates = append(updates, asicUpdates(port, ctr, t.leaf)...)
			}
		}
		if wantCPU {
			ctr, err := s.sw.PortCPUCounters(port)
			switch {
			case err != nil && explicit:
				return nil, err
			case err != nil:
				// a bare request tolerates a missing group
			default:
				updates = append(updates, cpuUpdates(port, ctr, t.leaf)...)
			}
		}
	}
	return updates, nil
}

func asicUpdates(port string, c switchapi.Counters, leaf string) []*gnmipb.Update {
	leaves := map[string]uint64{
		"in-pkts": c.RxPackets, "in-octets": c.RxBytes,
		"in-errors": c.RxErrors, "in-discards": c.RxDrops,
		"out-pkts": c.TxPackets, "out-octets": c.TxBytes,
		"out-errors": c.TxErrors, "out-discards": c.TxDrops,
	}
	return buildUpdates(port, "state", "counters", leaves, leaf)
}

func cpuUpdates(port string, c switchapi.CPUCounters, leaf string) []*gnmipb.Update {
	leaves := map[string]uint64{
		"to-cpu-pkts": c.ToCPUPackets, "to-cpu-octets": c.ToCPUBytes,
		"from-cpu-pkts": c.FromCPUPackets, "from-cpu-octets": c.FromCPUBytes,
		"to-cpu-drops": c.ToCPUDrops, "from-cpu-errors": c.FromCPUErrors,
	}
	return buildUpdates(port, "nosaic-cpu", "state", leaves, leaf)
}

// leafOrder keeps Get/Subscribe output stable when every leaf of a group is
// asked for at once, which a map alone would not.
var asicLeafOrder = []string{"in-pkts", "in-octets", "in-errors", "in-discards",
	"out-pkts", "out-octets", "out-errors", "out-discards"}
var cpuLeafOrder = []string{"to-cpu-pkts", "to-cpu-octets", "from-cpu-pkts",
	"from-cpu-octets", "to-cpu-drops", "from-cpu-errors"}

func buildUpdates(port, group, stateElem string, leaves map[string]uint64, leaf string) []*gnmipb.Update {
	order := asicLeafOrder
	if group == "nosaic-cpu" {
		order = cpuLeafOrder
	}
	names := order
	if leaf != "" {
		names = []string{leaf}
	}
	updates := make([]*gnmipb.Update, 0, len(names))
	for _, name := range names {
		v, ok := leaves[name]
		if !ok {
			continue
		}
		elem := []*gnmipb.PathElem{
			{Name: "interfaces"},
			{Name: "interface", Key: map[string]string{"name": port}},
		}
		if group == "nosaic-cpu" {
			elem = append(elem, &gnmipb.PathElem{Name: "nosaic-cpu"}, &gnmipb.PathElem{Name: stateElem}, &gnmipb.PathElem{Name: name})
		} else {
			elem = append(elem, &gnmipb.PathElem{Name: stateElem}, &gnmipb.PathElem{Name: "counters"}, &gnmipb.PathElem{Name: name})
		}
		updates = append(updates, &gnmipb.Update{
			Path: &gnmipb.Path{Elem: elem},
			Val:  &gnmipb.TypedValue{Value: &gnmipb.TypedValue_UintVal{UintVal: v}},
		})
	}
	return updates
}

func pathString(p *gnmipb.Path) string {
	s := ""
	for _, e := range p.GetElem() {
		s += "/" + e.GetName()
		if n, ok := e.GetKey()["name"]; ok {
			s += fmt.Sprintf("[name=%s]", n)
		}
	}
	if s == "" {
		return "/"
	}
	return s
}
