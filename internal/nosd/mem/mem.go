// Package mem is an in-memory reference implementation of switchapi.
//
// It forwards nothing. Its job is to define the contract's semantics
// concretely — what "add a route then list routes" is supposed to do — and to
// let the config model, the CLI and the conformance suite be exercised with no
// hardware, no privileges and no network namespaces.
//
// A real datapath is judged against this: same calls, same observable
// behaviour, different mechanism underneath.
package mem

import (
	"fmt"
	"net/netip"
	"sort"
	"sync"

	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

// Config shapes the simulated switch. Capabilities are settable so that tests
// can construct an implementation with a particular feature absent — including
// a dishonest one, which is how the conformance suite is itself tested.
type Config struct {
	Ports int
	Caps  switchapi.Capabilities

	// AllowECMPAnyway makes AddRoute accept multipath routes even when
	// Capabilities says ECMP is unavailable. Nothing real should do this; it
	// exists so the conformance suite can be shown to catch it.
	AllowECMPAnyway bool
}

// DefaultCaps is what a fully featured software datapath claims.
func DefaultCaps() switchapi.Capabilities {
	return switchapi.Capabilities{
		Contract:        switchapi.Version,
		Driver:          "mem",
		MaxPorts:        64,
		VLANs:           true,
		MaxVLANs:        4094,
		SVIs:            true,
		LAGs:            true,
		MaxLAGs:         64,
		MaxLAGMembers:   8,
		LACP:            true,
		STP:             true,
		MLAG:            true,
		VirtualGateway:  true,
		VirtualGateway6: true,
		MACAging:        true,
		QinQ:            true,
		L2Learning:      true,
		L3:              true,
		IPv6:            true,
		ECMP:            true,
		MaxECMP:         8,
		ACL:             true,
		ACLEntries:      1024,
		ACL6:            true,
		ACL6Entries:     512,
		Counters:        true,
		CPUCounters:     true,
	}
}

type port struct {
	name    string
	lag     string // the LAG this port is a member of, "" if none
	isLAG   bool   // this "port" is a LAG interface itself
	adminUp bool
	mtu     int
	vlans   map[int]bool
	addrs   map[netip.Prefix]bool
	tunnel  int // the service VLAN it is a customer port of, 0 if none
	tpid    int // outer tag ethertype, 0 for the default
}

// Switch is an in-memory switchapi.Switch.
type Switch struct {
	mu      sync.Mutex
	cfg     Config
	started bool
	ports   []*port
	byName  map[string]*port
	vlans   map[int]bool
	svis    map[int]*port // routed VLAN interfaces, keyed by VID
	lags    map[string]*lag
	routes  map[netip.Prefix]switchapi.Route
	acls    map[int]switchapi.ACLRule
	stpst   *stpState
	mlag    switchapi.MLAGConfig
	lacpPri int
	vmac    string
	gws     map[switchapi.VirtualGateway]bool
	aging   *int // nil: the default
}

// New builds a simulated switch.
func New(cfg Config) *Switch {
	if cfg.Ports <= 0 {
		cfg.Ports = 4
	}
	if cfg.Caps.Contract == "" {
		cfg.Caps.Contract = switchapi.Version
	}
	if cfg.Caps.Driver == "" {
		cfg.Caps.Driver = "mem"
	}
	s := &Switch{
		cfg:    cfg,
		byName: map[string]*port{},
		vlans:  map[int]bool{},
		svis:   map[int]*port{},
		lags:   map[string]*lag{},
		routes: map[netip.Prefix]switchapi.Route{},
		acls:   map[int]switchapi.ACLRule{},
	}
	for i := 1; i <= cfg.Ports; i++ {
		p := &port{
			name:  fmt.Sprintf("swp%d", i),
			mtu:   1500,
			vlans: map[int]bool{},
			addrs: map[netip.Prefix]bool{},
		}
		s.ports = append(s.ports, p)
		s.byName[p.name] = p
	}
	return s
}

func (s *Switch) Capabilities() switchapi.Capabilities { return s.cfg.Caps }

func (s *Switch) Start() error {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.started = true
	return nil
}

func (s *Switch) Close() error {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.started = false
	return nil
}

func (s *Switch) Ports() ([]switchapi.Port, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	out := make([]switchapi.Port, len(s.ports))
	for i, p := range s.ports {
		out[i] = switchapi.Port{Name: p.name, Index: i}
	}
	return out, nil
}

// lookup is the single place an unknown port becomes an error. Returning a
// zero value for an unknown port is how a typo becomes a silent no-op.
func (s *Switch) lookup(name string) (*port, error) {
	p, ok := s.byName[name]
	if !ok {
		return nil, fmt.Errorf("no such port %q", name)
	}
	return p, nil
}

// l3lookup finds anything that takes an address: a port, or an SVI.
func (s *Switch) l3lookup(name string) (*port, error) {
	if p, ok := s.byName[name]; ok {
		return p, nil
	}
	for _, v := range s.svis {
		if v.name == name {
			return v, nil
		}
	}
	return nil, fmt.Errorf("no such port or vlan interface %q", name)
}

func (s *Switch) PortStatus(name string) (switchapi.PortStatus, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	p, err := s.lookup(name)
	if err != nil {
		return switchapi.PortStatus{}, err
	}
	return switchapi.PortStatus{
		Name: p.name, AdminUp: p.adminUp,
		// A simulated port carries no cable, so oper follows admin.
		OperUp: p.adminUp, SpeedMbps: 10000, FullDuplex: true, MTU: p.mtu,
	}, nil
}

func (s *Switch) SetPortAdmin(name string, up bool) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	p, err := s.lookup(name)
	if err != nil {
		return err
	}
	p.adminUp = up
	return nil
}

func (s *Switch) SetPortMTU(name string, mtu int) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	p, err := s.lookup(name)
	if err != nil {
		return err
	}
	if mtu < 68 || mtu > 9216 {
		return fmt.Errorf("mtu %d out of range", mtu)
	}
	p.mtu = mtu
	return nil
}

func (s *Switch) SetPortBreakout(name, mode string) error {
	return switchapi.ErrUnsupported
}

func (s *Switch) PortCounters(name string) (switchapi.Counters, error) {
	if !s.cfg.Caps.Counters {
		return switchapi.Counters{}, switchapi.Unsupported("counters")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if _, err := s.lookup(name); err != nil {
		return switchapi.Counters{}, err
	}
	return switchapi.Counters{}, nil
}

func (s *Switch) PortCPUCounters(name string) (switchapi.CPUCounters, error) {
	if !s.cfg.Caps.CPUCounters {
		return switchapi.CPUCounters{}, switchapi.Unsupported("cpu counters")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if _, err := s.lookup(name); err != nil {
		return switchapi.CPUCounters{}, err
	}
	return switchapi.CPUCounters{}, nil
}

func (s *Switch) AddVLAN(vid int) error {
	if !s.cfg.Caps.VLANs {
		return switchapi.Unsupported("vlans")
	}
	if vid < 1 || vid > 4094 {
		return fmt.Errorf("vlan %d out of range", vid)
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	s.vlans[vid] = true
	return nil
}

func (s *Switch) DelVLAN(vid int) error {
	if !s.cfg.Caps.VLANs {
		return switchapi.Unsupported("vlans")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if _, ok := s.svis[vid]; ok {
		return fmt.Errorf("vlan %d has a routed interface; remove %s first", vid, switchapi.SVIName(vid))
	}
	delete(s.vlans, vid)
	for _, p := range s.switchable() {
		delete(p.vlans, vid)
	}
	return nil
}

func (s *Switch) SetPortVLAN(name string, vid int, tagged bool) error {
	if !s.cfg.Caps.VLANs {
		return switchapi.Unsupported("vlans")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	p, err := s.lookup(name)
	if err != nil {
		return err
	}
	if p.lag != "" {
		return fmt.Errorf("%s is a member of %s; put %s in the VLAN instead", name, p.lag, p.lag)
	}
	if !s.vlans[vid] {
		return fmt.Errorf("vlan %d does not exist", vid)
	}
	if p.tunnel != 0 {
		return fmt.Errorf("%s is a tunnel port of vlan %d; that is its only membership", name, p.tunnel)
	}
	// One native VLAN per port: an untagged membership replaces the last.
	if !tagged {
		for v, t := range p.vlans {
			if !t && v != vid {
				delete(p.vlans, v)
			}
		}
	}
	p.vlans[vid] = tagged
	return nil
}

func (s *Switch) DelPortVLAN(name string, vid int) error {
	if !s.cfg.Caps.VLANs {
		return switchapi.Unsupported("vlans")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	p, err := s.lookup(name)
	if err != nil {
		return err
	}
	_, had := p.vlans[vid]
	delete(p.vlans, vid)
	if had && p.tunnel != 0 {
		p.tunnel = 0
	}
	if len(p.vlans) == 0 {
		p.tpid = 0 // routed again: back to 802.1Q's tag, as the chip does
	}
	return nil
}

func (s *Switch) VLANs() ([]switchapi.VLAN, error) {
	if !s.cfg.Caps.VLANs {
		return nil, switchapi.Unsupported("vlans")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	var out []switchapi.VLAN
	for vid := range s.vlans {
		v := switchapi.VLAN{VID: vid}
		_, v.SVI = s.svis[vid]
		for _, p := range s.switchable() {
			if tagged, ok := p.vlans[vid]; ok {
				v.Members = append(v.Members, switchapi.VLANMember{Port: p.name, Tagged: tagged,
					Tunnel: p.tunnel != 0, SVID: p.tunnel, TPID: tpidOr(p.tpid)})
			}
		}
		out = append(out, v)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].VID < out[j].VID })
	return out, nil
}

func (s *Switch) AddSVI(vid int) error {
	if !s.cfg.Caps.SVIs {
		return switchapi.Unsupported("routed vlan interfaces")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if !s.vlans[vid] {
		return fmt.Errorf("vlan %d does not exist", vid)
	}
	if _, ok := s.svis[vid]; !ok {
		s.svis[vid] = &port{name: switchapi.SVIName(vid), mtu: 1500, addrs: map[netip.Prefix]bool{}}
	}
	return nil
}

func (s *Switch) DelSVI(vid int) error {
	if !s.cfg.Caps.SVIs {
		return switchapi.Unsupported("routed vlan interfaces")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	delete(s.svis, vid)
	for g := range s.gws {
		if g.SVI == switchapi.SVIName(vid) {
			delete(s.gws, g)
		}
	}
	return nil
}

func (s *Switch) FDB() ([]switchapi.FDBEntry, error) {
	if !s.cfg.Caps.L2Learning {
		return nil, switchapi.Unsupported("l2 learning")
	}
	return nil, nil
}

func (s *Switch) AddAddress(name string, addr netip.Prefix) error {
	if !s.cfg.Caps.L3 {
		return switchapi.Unsupported("l3")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	p, err := s.l3lookup(name)
	if err != nil {
		return err
	}
	p.addrs[addr] = true
	return nil
}

func (s *Switch) DelAddress(name string, addr netip.Prefix) error {
	if !s.cfg.Caps.L3 {
		return switchapi.Unsupported("l3")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	p, err := s.l3lookup(name)
	if err != nil {
		return err
	}
	delete(p.addrs, addr)
	return nil
}

func (s *Switch) AddRoute(r switchapi.Route) error {
	if !s.cfg.Caps.L3 {
		return switchapi.Unsupported("l3")
	}
	if len(r.NextHops) == 0 {
		return fmt.Errorf("route %s has no next-hops", r.Prefix)
	}
	// Refuse rather than silently installing one path.
	if len(r.NextHops) > 1 && !s.cfg.Caps.SupportsECMP(len(r.NextHops)) && !s.cfg.AllowECMPAnyway {
		return switchapi.Unsupported(fmt.Sprintf("multipath route with %d next-hops", len(r.NextHops)))
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	s.routes[r.Prefix] = r
	return nil
}

func (s *Switch) DelRoute(p netip.Prefix) error {
	if !s.cfg.Caps.L3 {
		return switchapi.Unsupported("l3")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	delete(s.routes, p)
	return nil
}

func (s *Switch) Routes() ([]switchapi.Route, error) {
	if !s.cfg.Caps.L3 {
		return nil, switchapi.Unsupported("l3")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	out := make([]switchapi.Route, 0, len(s.routes))
	for _, r := range s.routes {
		out = append(out, r)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Prefix.String() < out[j].Prefix.String() })
	return out, nil
}

// Access lists, held rather than enforced: nothing forwards here, so there is
// nothing to drop. What this proves is the contract's shape -- replace by
// sequence, refuse what every datapath must refuse, list what is held -- and
// it is what the conformance suite is developed against.
func (s *Switch) ACLs() ([]switchapi.ACLEntry, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if !s.cfg.Caps.ACL && !s.cfg.Caps.ACL6 {
		return nil, switchapi.Unsupported("acl")
	}
	seqs := make([]int, 0, len(s.acls))
	for seq := range s.acls {
		seqs = append(seqs, seq)
	}
	sort.Ints(seqs)
	out := make([]switchapi.ACLEntry, 0, len(seqs))
	for _, seq := range seqs {
		r := s.acls[seq]
		out = append(out, switchapi.ACLEntry{
			Seq: seq, Text: r.String(), Rule: r, Parsed: true, Installed: true,
		})
	}
	return out, nil
}

func (s *Switch) SetACL(r switchapi.ACLRule) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if r.Family == 6 {
		if !s.cfg.Caps.ACL6 {
			return switchapi.Unsupported("ipv6 acl")
		}
	} else if !s.cfg.Caps.ACL {
		return switchapi.Unsupported("acl")
	}
	if err := r.Validate(func(name string) bool { _, ok := s.byName[name]; return ok }); err != nil {
		return err
	}
	s.acls[r.Seq] = r
	return nil
}

func (s *Switch) DelACL(seq int) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if !s.cfg.Caps.ACL && !s.cfg.Caps.ACL6 {
		return switchapi.Unsupported("acl")
	}
	if _, ok := s.acls[seq]; !ok {
		return fmt.Errorf("no rule with sequence %d", seq)
	}
	delete(s.acls, seq)
	return nil
}

type lag struct {
	lacp    bool
	mlag    int
	opts    switchapi.LAGOptions
	members []string
	port    *port // the LAG as an interface: VLANs, addresses, status
}

func validLAGName(name string) error {
	var n int
	if _, err := fmt.Sscanf(name, "po%d", &n); err != nil || n < 1 || switchapi.LAGName(n) != name {
		return fmt.Errorf("%q is not a LAG name: po1, po2 ...", name)
	}
	return nil
}

func (s *Switch) AddLAG(name string, lacp bool) error {
	if !s.cfg.Caps.LAGs {
		return switchapi.Unsupported("link aggregation")
	}
	if lacp && !s.cfg.Caps.LACP {
		return switchapi.Unsupported("lacp")
	}
	if err := validLAGName(name); err != nil {
		return err
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if l, ok := s.lags[name]; ok {
		l.lacp = lacp
		return nil
	}
	if s.cfg.Caps.MaxLAGs > 0 && len(s.lags) >= s.cfg.Caps.MaxLAGs {
		return fmt.Errorf("%s: all %d LAGs are in use", name, s.cfg.Caps.MaxLAGs)
	}
	p := &port{name: name, isLAG: true, adminUp: true, mtu: 1500,
		vlans: map[int]bool{}, addrs: map[netip.Prefix]bool{}}
	s.lags[name] = &lag{lacp: lacp, port: p}
	s.byName[name] = p
	return nil
}

func (s *Switch) SetLAGMembers(name string, ports []string) error {
	if !s.cfg.Caps.LAGs {
		return switchapi.Unsupported("link aggregation")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	l, ok := s.lags[name]
	if !ok {
		return fmt.Errorf("%s does not exist", name)
	}
	if s.cfg.Caps.MaxLAGMembers > 0 && len(ports) > s.cfg.Caps.MaxLAGMembers {
		return fmt.Errorf("%s: %d members, at most %d", name, len(ports), s.cfg.Caps.MaxLAGMembers)
	}
	want := map[string]bool{}
	for _, n := range ports {
		p, err := s.lookup(n)
		if err != nil {
			return err
		}
		switch {
		case p.isLAG:
			return fmt.Errorf("%s is a LAG and cannot be a member of one", n)
		case p.lag != "" && p.lag != name:
			return fmt.Errorf("%s is already a member of %s", n, p.lag)
		case len(p.vlans) > 0:
			return fmt.Errorf("%s is a switched port; take it out of its VLANs first", n)
		}
		want[n] = true
	}
	for _, n := range l.members {
		if !want[n] {
			s.byName[n].lag = ""
		}
	}
	l.members = nil
	for _, p := range s.ports {
		if want[p.name] {
			p.lag = name
			l.members = append(l.members, p.name)
		}
	}
	return nil
}

func (s *Switch) DelLAG(name string) error {
	if !s.cfg.Caps.LAGs {
		return switchapi.Unsupported("link aggregation")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	l, ok := s.lags[name]
	if !ok {
		return nil
	}
	for _, n := range l.members {
		s.byName[n].lag = ""
	}
	delete(s.lags, name)
	delete(s.byName, name)
	return nil
}

func (s *Switch) LAGs() ([]switchapi.LAG, error) {
	if !s.cfg.Caps.LAGs {
		return nil, switchapi.Unsupported("link aggregation")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	var out []switchapi.LAG
	for name, l := range s.lags {
		g := switchapi.LAG{Name: name, LACP: l.lacp, MLAG: l.mlag,
			Options: lagOptions(l.opts), SystemPriority: lacpPriority(s.lacpPri)}
		for _, m := range l.members {
			// No links in memory: a member is active when its port is up.
			g.Members = append(g.Members, switchapi.LAGMember{Port: m, Active: s.byName[m].adminUp})
		}
		out = append(out, g)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Name < out[j].Name })
	return out, nil
}

// switchable is everything that can be in a VLAN: the front-panel ports, then
// the LAGs in name order. Callers hold s.mu.
func (s *Switch) switchable() []*port {
	out := append([]*port(nil), s.ports...)
	names := make([]string, 0, len(s.lags))
	for n := range s.lags {
		names = append(names, n)
	}
	sort.Strings(names)
	for _, n := range names {
		out = append(out, s.lags[n].port)
	}
	return out
}
