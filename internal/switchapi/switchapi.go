// Package switchapi is the northbound contract every datapath implements.
//
// NOSaic runs a different daemon per ASIC family — a vendor SDK on one chip,
// an in-kernel driver on another, veth pairs on a virtual board. What must not
// differ is what a user types, what the config file says, or what the CLI can
// promise. This package is that boundary.
//
// # Why it is defined against a virtual board
//
// The contract is written before any real silicon implements it, and its first
// implementation drives veth pairs. That is deliberate. An interface designed
// while staring at one chip's registers becomes a description of that chip,
// and every subsequent ASIC contorts to fit a model chosen for reasons that no
// longer apply. The previous generation of this project ended up with a
// "datapath" package that included a Broadcom chip header and hard-coded 52
// ports; nobody decided that, it accrued.
//
// # Capabilities, and refusing rather than degrading
//
// No two switch chips support the same feature set: ECMP width, ACL capacity,
// route table size and breakout support all vary, and some boards cannot do a
// thing at all. So every implementation declares what it supports, and an
// operation outside that set returns ErrUnsupported rather than quietly doing
// something smaller.
//
// This is the failure mode worth naming. In the previous system, one board's
// L3 configuration was copied to a second board with ECMP support silently
// removed; nothing recorded the difference, and a route with two next-hops
// simply installed one. A switch that quietly forwards over half the paths you
// asked for is worse than one that refuses, because nothing tells you.
package switchapi

import (
	"errors"
	"fmt"
	"net/netip"
)

// Version is the contract version. It is versioned from the first commit
// because M6 will be the first thing to discover what is missing from it, and
// an implementation must be able to say which contract it was written against.
//
// Adding a capability or an optional method is a minor bump. Changing the
// meaning of an existing call is a major one, and requires updating every
// implementation in the same commit — including the virtual one, which is what
// keeps that honest.
//
// 1.1 added access lists: ACLs, SetACL and DelACL, gated by Capabilities.ACL
// and ACL6.
//
// 1.2 made VLANs something a caller can see and undo, and added routed VLAN
// interfaces: VLANs, DelPortVLAN, AddSVI and DelSVI, the last two gated by
// Capabilities.SVIs. It also pinned down what SetPortVLAN already implied but
// never said: an untagged membership is the port's native VLAN, and a port has
// at most one.
//
// 1.3 added link aggregation: LAGs, AddLAG, SetLAGMembers and DelLAG, gated by
// Capabilities.LAGs, with LACP gated by Capabilities.LACP. A LAG is an
// interface named po<N>, accepted wherever a port name is.
//
// 1.4 added spanning tree: SetSTP, SetSTPPort and STP, gated by
// Capabilities.STP. One RSTP (IEEE 802.1w) instance covers every VLAN; it
// runs on switched interfaces -- ports and LAGs that are members of a VLAN --
// and never on a routed port, which has no L2 neighbour to loop through.
//
// 1.5 added MLAG: SetMLAG, SetLAGMLAG and MLAG, gated by Capabilities.MLAG.
// Two switches joined by a peer-link present a LAG with the same MLAG id as
// one LACP partner, so a device dual-homed to both bundles its links to the
// pair as one LAG.
//
// 1.6 added the virtual gateway: SetVirtualMAC, AddVirtualGateway,
// DelVirtualGateway and VirtualGateways, gated by Capabilities.VirtualGateway.
// An address on an SVI that both switches of a pair answer for with the same
// MAC, and both route for, so a host's default gateway outlives either one.
//
// 1.7 made the protocols' fixed numbers configurable: SetLAGOptions and
// SetLACPSystemPriority for LACP (rate, active or passive, priorities);
// timers and a port priority in STPConfig and STPPortConfig; timers and the
// heartbeat port in MLAGConfig. Every one defaults, at zero, to what 1.6 did.
//
// 1.8 added the times the tree runs on to STPStatus: RootHelloTime,
// RootForwardDelay and RootMaxAge, the root's, as its BPDUs carry them. A
// bridge that is not the root uses those, not its own configured ones, so the
// configured times alone cannot say what a running tree is doing.
//
// 1.9 added the spanning-tree guards: BPDUGuard and RootGuard in
// STPPortConfig, read back in STPPort with Guard naming the one currently
// holding the port. Both default off, which is 1.8's behaviour.
//
// 1.10 added MLAG's reload delay, MLAGConfig.ReloadDelay, and says when an
// MLAG interface is held back: MLAGInterface.Held. A half that comes up
// keeps floods off itself until the peer confirms it has stopped delivering
// them, so no flood reaches the device from both switches; the reload delay
// holds every half out of service for that long after MLAG starts. It
// defaults to 0, off.
//
// 1.11 added IPv6 virtual gateways, gated by Capabilities.VirtualGateway6:
// neighbour discovery answered with the virtual MAC, as ARP is for IPv4.
//
// 1.12 made MAC aging a setting: SetMACAging and MACAging, gated by
// Capabilities.MACAging. 300 s, 802.1D's default, unless set.
//
// 1.13 added QinQ (802.1ad provider bridging), gated by Capabilities.QinQ:
// SetPortTunnel makes a port a customer port of a service VLAN, and
// SetPortTPID sets the outer tag's ethertype on a provider-facing port.
// VLANMember reports both.
//
// 1.14 gave SetPortTunnel an optional customer VLAN: untagged ingress gets
// that VLAN's tag before the service VLAN wraps it, instead of folding
// straight into the service VLAN with no tag of its own. VLANMember.SVID
// names the service VLAN regardless of which VLAN a member is listed under.
//
// 1.15 added CPU-punt counters: PortCPUCounters, gated by
// Capabilities.CPUCounters. ToCPU is traffic this port sent up to the
// control plane; FromCPU is what the control plane sent back out it. Both
// come straight off the port's own tap device, so they are exact counts,
// not a sample.
const Version = "1.15"

// ErrUnsupported is returned for an operation this hardware cannot perform.
// Callers should report it, never work around it silently.
var ErrUnsupported = errors.New("not supported by this datapath")

// Unsupported builds an ErrUnsupported naming the specific thing, so the
// message reaches the operator rather than only the log.
func Unsupported(what string) error {
	return fmt.Errorf("%s: %w", what, ErrUnsupported)
}

// Capabilities is what an implementation can do. A zero value means "cannot",
// so a new field defaults to absent rather than to a false promise.
type Capabilities struct {
	// Contract is the switchapi version this implementation targets.
	Contract string

	// Driver names the implementation, e.g. "virt", "td2", "prestera".
	Driver string

	MaxPorts int

	VLANs    bool
	MaxVLANs int
	// SVIs is routed VLAN interfaces: an L3 interface named vlan<VID> that
	// routes for every port in the VLAN, which is what Cisco calls an SVI.
	SVIs bool

	// LAGs is link aggregation: port-channels the chip load-shares across.
	// LACP is the negotiated kind; without it a LAG is static, every member
	// with link carries traffic.
	LAGs          bool
	MaxLAGs       int
	MaxLAGMembers int
	LACP          bool

	// STP is rapid spanning tree (IEEE 802.1w) over the switched
	// interfaces, one instance for every VLAN.
	STP bool

	// MLAG is a LAG whose members are split across this switch and a peer
	// (classic peer-link MLAG).
	MLAG bool

	// VirtualGateway is a shared gateway address on an SVI: answered with
	// a virtual MAC, and routed for in the chip, by every switch that has
	// it -- both of an MLAG pair, active-active.
	VirtualGateway bool
	// VirtualGateway6 is the same for IPv6 addresses.
	VirtualGateway6 bool

	// MACAging is a settable age for learned MAC addresses.
	MACAging bool

	// QinQ is 802.1ad provider bridging: customer ports that carry every
	// frame under a service VLAN's outer tag, and a per-port outer TPID.
	QinQ bool

	L2Learning bool
	MaxFDB     int

	L3      bool
	MaxV4   int // IPv4 route capacity, 0 if unknown
	MaxV6   int
	IPv6    bool
	ECMP    bool
	MaxECMP int // maximum next-hops per route; 1 means no multipath

	ACL       bool
	ACLSlices int
	// ACLEntries is how many rules the chip's field group can hold in
	// total, which is what an operator sizing an access list needs; slices
	// are how the silicon is organised, not how many rules fit.
	ACLEntries int
	// ACL6 and ACL6Entries are the same for IPv6, which is a separate group
	// on every chip so far: a 128-bit address does not share a key with a
	// 32-bit one, and a chip can have room for one family and not the other.
	ACL6        bool
	ACL6Entries int

	Counters bool
	SFP      bool
	Breakout bool
	VXLAN    bool

	// CPUCounters is traffic to and from the control plane, per port --
	// switchapi 1.15.
	CPUCounters bool
}

// Supports reports whether ECMP of the requested width is available, which is
// the check callers most often get wrong by assuming.
func (c Capabilities) SupportsECMP(paths int) bool {
	if paths <= 1 {
		return true
	}
	return c.ECMP && (c.MaxECMP == 0 || paths <= c.MaxECMP)
}

// Port is a front-panel port. Names are the board's — swp1, swp49 — never
// ASIC or physical numbers: translating between them is the board port map's
// job, and doing it in exactly one place is what keeps the rest portable.
type Port struct {
	Name  string
	Index int // opaque implementation handle, not for display
}

// AdminState is what the operator asked for; OperState is what the hardware
// reports. Keeping them separate matters: a port that is admin-up and
// oper-down is a cable problem, and a port that is admin-down is not a fault.
type PortStatus struct {
	Name       string
	AdminUp    bool
	OperUp     bool
	SpeedMbps  int
	FullDuplex bool
	MTU        int
}

// Counters are per-port statistics.
type Counters struct {
	RxPackets, TxPackets uint64
	RxBytes, TxBytes     uint64
	RxErrors, TxErrors   uint64
	RxDrops, TxDrops     uint64
}

// CPUCounters are traffic to and from the control plane, per port --
// switchapi 1.15. ToCPU is what this port punted up; FromCPU is what the
// control plane sent back out it.
type CPUCounters struct {
	ToCPUPackets, ToCPUBytes     uint64
	FromCPUPackets, FromCPUBytes uint64
	ToCPUDrops, FromCPUErrors    uint64
}

// NextHop is one path of a route.
type NextHop struct {
	Via  netip.Addr
	Port string
}

// Route is a forwarding entry. More than one next-hop requires ECMP; an
// implementation without it must refuse rather than install the first.
type Route struct {
	Prefix   netip.Prefix
	NextHops []NextHop
}

// VLAN is one 802.1Q VLAN as the datapath holds it.
type VLAN struct {
	VID     int
	Members []VLANMember
	// SVI is whether the VLAN has a routed interface, named SVIName(VID).
	SVI bool
}

// VLANMember is one port's membership. Untagged is the port's native VLAN:
// frames it receives without a tag are placed in this VLAN, and frames it
// sends from it leave without one. That is an access port, or a trunk's
// native VLAN.
type VLANMember struct {
	Port   string
	Tagged bool
	// Tunnel is a customer (QinQ) port. SVID names the service VLAN, which
	// is this membership's own VLAN unless SetPortTunnel was given a
	// separate customer VLAN, in which case this membership is the customer
	// VLAN and SVID is the other one, wrapped around it as an outer tag.
	Tunnel bool
	SVID   int
	// TPID is the ethertype of the port's outer tag: 0x8100 unless set,
	// 0x88a8 for 802.1ad. A provider-facing trunk carrying service VLANs
	// usually wants 0x88a8.
	TPID int
}

// SVIName is the interface a routed VLAN appears as. One spelling for every
// datapath, so that "iface vlan10 ..." in a configuration file means the same
// thing on every board.
func SVIName(vid int) string { return fmt.Sprintf("vlan%d", vid) }

// LAG is one link aggregation group, a port-channel.
type LAG struct {
	Name    string
	LACP    bool
	Members []LAGMember
	// MLAG is the LAG's MLAG id, the same on both peers; 0 for a LAG of
	// this switch's alone.
	MLAG int
	// Options is the LAG's LACP settings, as SetLAGOptions left them, and
	// SystemPriority the switch's (SetLACPSystemPriority).
	Options        LAGOptions
	SystemPriority int
}

// LAGOptions tunes a LAG's LACP. Rate is "fast" (a LACPDU a second, a
// partner timed out after three) or "slow" (every 30 s, 90 s); "" is fast.
// Passive answers a partner's LACP but never starts it. PortPriority, 1 to
// 65535, orders which links a partner chooses when it cannot use them all;
// 0 is the default, 32768.
type LAGOptions struct {
	Rate         string
	Passive      bool
	PortPriority int
}

// LACPDefaultPriority is LACP's default system and port priority.
const LACPDefaultPriority = 32768

// LAGMember is one port of a LAG. Active is whether it is carrying traffic
// now: link up and, for LACP, collecting and distributing -- a member that is
// configured but not active is the thing an operator needs to see.
type LAGMember struct {
	Port   string
	Active bool
}

// LAGName is the interface a LAG appears as: po1, po2 ... One spelling on
// every datapath, like SVIName.
func LAGName(n int) string { return fmt.Sprintf("po%d", n) }

// STPConfig is the bridge's spanning tree. Priority is the bridge priority,
// 0 to 61440 in steps of 4096; lower wins the root election. The default is
// STPDefaultPriority.
type STPConfig struct {
	Enabled  bool
	Priority int
	// Bridge times in seconds, 0 for the 802.1D default: hello 2, forward
	// delay 15, max age 20. 802.1D-2004 17.14 bounds them together:
	// 2 x (forward delay - 1) >= max age >= 2 x (hello + 1).
	HelloTime    int
	ForwardDelay int
	MaxAge       int
}

// STPDefaultPriority is IEEE 802.1D's default bridge priority.
const STPDefaultPriority = 32768

// STPPortConfig is one interface's spanning-tree settings. Edge declares it
// an edge port -- a host, not a bridge -- which forwards at once instead of
// negotiating; it stops being one the moment a BPDU arrives. Cost is the path
// cost, 1 to 200000000, or 0 for the 802.1D-2004 default from the link speed.
type STPPortConfig struct {
	Edge bool
	Cost int
	// Priority is the port priority, 16 to 240 in steps of 16; 0 is the
	// default, 128. Lower wins a tie between two ports to the same bridge.
	Priority int
	// BPDUGuard is for a port that must never have a bridge on it: the
	// first BPDU heard there blocks it, and it stays blocked until its
	// link goes down and comes back or its configuration is set again.
	BPDUGuard bool
	// RootGuard keeps the root on this side of the port (802.1Q's
	// restrictedRole): it is never made the root port, and while it hears
	// a better root than this side's it discards, until that information
	// ages out.
	RootGuard bool
}

// STPStatus is the spanning tree as this bridge sees it. IDs are written the
// usual way, priority.mac: "8000.02a8eb93f650".
type STPStatus struct {
	Enabled         bool
	Priority        int
	BridgeID        string
	RootID          string
	RootCost        int
	RootPort        string // "" when this bridge is the root
	TopologyChanges int
	Ports           []STPPort
	HelloTime       int // this bridge's, as configured
	ForwardDelay    int
	MaxAge          int
	// The times in use: the root's, as received, or this bridge's own when
	// it is the root. Seconds, like the configured ones.
	RootHelloTime    int
	RootForwardDelay int
	RootMaxAge       int
}

// STPPort is one switched interface in the tree. Role is root, designated,
// alternate, backup or disabled; State is discarding, learning or
// forwarding. Edge is the operational value: an interface configured as an
// edge that has heard a BPDU is not one.
type STPPort struct {
	Port      string
	Role      string
	State     string
	Edge      bool
	Cost      int
	Priority  int
	BPDUGuard bool
	RootGuard bool
	// Guard is the guard holding this port discarding now: "bpdu-guard",
	// "root-guard", or "" for none.
	Guard string
}

// MLAGConfig makes this switch one of an MLAG pair. PeerLink is the port or
// LAG to the peer: it carries every VLAN an MLAG interface is in, and the
// peers' own control traffic. PeerAddress is the peer's management address,
// for a heartbeat that tells a dead peer from a dead peer-link; empty is no
// heartbeat, and a peer-link lost is then taken as the peer lost. Priority
// elects the primary, lower wins, default MLAGDefaultPriority.
type MLAGConfig struct {
	Enabled     bool
	PeerLink    string
	PeerAddress string
	Priority    int
	// Timers in milliseconds, 0 for the default: a hello every 1000, the
	// peer given up after 3500 without one, and 2500 for a flood block to
	// come off (see docs/mlag.md). HeartbeatPort is the UDP port of the
	// management heartbeat, 0 for 47101.
	HelloMs       int
	DeadMs        int
	SettleMs      int
	HeartbeatPort int
	// ReloadDelay holds every MLAG interface on this switch out of service
	// for this many seconds after MLAG starts -- after a reboot, until its
	// routing has caught up -- so the device keeps using the peer. 0 is
	// off; at most 3600.
	ReloadDelay int
}

// MLAGDefaultPriority is the MLAG priority when none is configured.
const MLAGDefaultPriority = 32768

// MLAGStatus is the pair as this switch sees it. Role is primary, secondary
// or none -- no peer heard. PeerLinkUp is the link; PeerAlive is hearing the
// peer over it; Heartbeat is hearing it over the management network. SystemID
// is the LACP system every MLAG interface presents, the same on both peers.
type MLAGStatus struct {
	Enabled       bool
	Role          string
	PeerLink      string
	PeerLinkUp    bool
	PeerAlive     bool
	Heartbeat     bool
	Peer          string
	SystemID      string
	Interfaces    []MLAGInterface
	SyncedMACs    int
	PeerAddress   string
	Priority      int
	HelloMs       int
	DeadMs        int
	SettleMs      int
	HeartbeatPort int
	ReloadDelay   int
}

// MLAGInterface is one MLAG id on this switch. Local and Peer are whether
// each side has members distributing. State is active (both sides), local
// (this side only), peer (the peer's side only), down, or disabled -- a
// secondary that has shut its side because the peer-link is gone and the
// peer is not. Held says what is holding this side back: "reload" -- the
// reload delay, HeldSeconds left, the whole half out of service -- or "peer":
// it carries, but floods are kept off it until the peer confirms it has
// stopped delivering them itself. "" when nothing is.
type MLAGInterface struct {
	LAG         string
	ID          int
	Local       bool
	Peer        bool
	State       string
	Held        string
	HeldSeconds int
}

// VirtualGateway is one shared gateway address on an SVI. MAC is the virtual
// MAC it is answered with, the same for every gateway on the switch.
type VirtualGateway struct {
	SVI     string
	Address netip.Prefix
	MAC     string
}

// DefaultVirtualMAC is the virtual gateway MAC when none is configured: the
// IANA VRRP MAC for virtual router 1. Both switches of a pair must use the
// same one; a second pair in the same VLANs needs another.
const DefaultVirtualMAC = "00:00:5e:00:01:01"

// VXLANVNI maps a 24-bit VXLAN Network Identifier (1..16777215) to either a
// local VLAN (L2 EVPN bridging) or a VRF (L3 EVPN Type-5 routing, with an
// internal transit VLAN).
type VXLANVNI struct {
	VNI   int    `json:"vni"`
	VID   int    `json:"vid"`
	VRF   string `json:"vrf,omitempty"`
	L3    bool   `json:"l3,omitempty"`
	Peers int    `json:"peers,omitempty"`
	MACs  uint64 `json:"macs,omitempty"`
}

// VXLANConfig is the switch's VXLAN/EVPN state: its local VTEP source address
// and all configured L2 and L3 VNIs.
type VXLANConfig struct {
	VTEP string     `json:"vtep"`
	VNIs []VXLANVNI `json:"vnis"`
}

// MLAGMaxID is the largest MLAG id.
const MLAGMaxID = 1000

// FDBEntry is one learned or static MAC.
type FDBEntry struct {
	MAC    string
	VLAN   int
	Port   string
	Static bool
}

// Switch is the contract. An implementation that cannot do something returns
// ErrUnsupported from that method and says so in Capabilities; the two must
// agree, and the conformance suite checks that they do.
type Switch interface {
	// Capabilities is what this datapath can do. It must be callable before
	// Start, so a caller can decide what to attempt.
	Capabilities() Capabilities

	// Start brings the datapath up; Close shuts it down.
	Start() error
	Close() error

	// Ports lists front-panel ports in board order.
	Ports() ([]Port, error)
	PortStatus(name string) (PortStatus, error)
	SetPortAdmin(name string, up bool) error
	SetPortMTU(name string, mtu int) error
	SetPortBreakout(name string, mode string) error
	PortCounters(name string) (Counters, error)
	PortCPUCounters(name string) (CPUCounters, error)

	// VLANs.
	//
	// AddVLAN creates the VLAN; a datapath may refuse a VID it reserves for
	// its own use, and must say which. DelVLAN removes it and its
	// memberships, and refuses while it has an SVI.
	//
	// SetPortVLAN makes the port a member. Untagged also makes it the port's
	// native VLAN, replacing any earlier untagged membership: a port has one
	// native VLAN, and a second would make an untagged frame ambiguous. A
	// port with any membership is a switched port, and stops being a routed
	// one. DelPortVLAN removes one membership; removing the last returns the
	// port to routed.
	AddVLAN(vid int) error
	DelVLAN(vid int) error
	SetPortVLAN(name string, vid int, tagged bool) error
	DelPortVLAN(name string, vid int) error
	VLANs() ([]VLAN, error)

	// AddSVI gives an existing VLAN a routed interface, SVIName(vid), which
	// takes addresses through AddAddress like a port does. DelSVI removes it.
	AddSVI(vid int) error
	DelSVI(vid int) error

	// Link aggregation.
	//
	// AddLAG creates the LAG, static or LACP; an existing one keeps its
	// members and changes mode. SetLAGMembers states its whole membership:
	// ports it does not name leave, and are ordinary ports again. A member
	// must be neither switched nor in another LAG. DelLAG removes it and frees
	// its members. A LAG's name is accepted wherever a port name is -- in
	// SetPortVLAN, AddAddress, PortStatus -- except as another LAG's member.
	AddLAG(name string, lacp bool) error
	// SetLAGOptions tunes an existing LAG's LACP; SetLACPSystemPriority is
	// the switch's LACP system priority, 1 to 65535, 0 for 32768.
	SetLAGOptions(name string, o LAGOptions) error
	SetLACPSystemPriority(p int) error
	SetLAGMembers(name string, ports []string) error

	// SetMACAging sets how long a learned MAC address stays without being
	// seen again: 10 to 1000000 seconds, or 0 for never. MACAging reads it
	// back. Addresses the switch installs itself (MLAG's synced ones) are
	// static and do not age.
	SetMACAging(seconds int) error
	MACAging() (int, error)

	// QinQ. SetPortTunnel makes a port or LAG a customer port of service
	// VLAN svid, which must exist: its only membership. cvid is 0, or a
	// second existing VLAN distinct from svid.
	//
	// With cvid 0, every frame the port receives, tagged or not, is carried
	// in svid under an outer tag, its own tag -- if it has one -- kept as
	// the inner one; an untagged frame gets svid's tag alone.
	//
	// With cvid set, the port's membership is of cvid, not svid: untagged
	// ingress gets cvid's tag first, and svid wraps it as the outer tag
	// regardless, so an untagged frame always leaves double-tagged. VID 0 in
	// a config file line or the CLI means the same as omitting it.
	//
	// DelPortVLAN ends a tunnel, as it ends any membership -- pass svid with
	// cvid 0, or cvid otherwise, the VLAN VLANMember reports it under.
	// SetPortTPID sets the ethertype of a port's outer tag (ValidTPID), 0
	// for 0x8100.
	SetPortTunnel(name string, svid, cvid int) error
	SetPortTPID(name string, tpid int) error
	DelLAG(name string) error
	LAGs() ([]LAG, error)

	// Spanning tree.
	//
	// SetSTP turns RSTP on or off and sets the bridge priority. Off, every
	// switched interface forwards, as before 1.4. SetSTPPort configures one
	// interface, a port or a LAG, whether or not it is switched yet, and the
	// setting applies whenever it is. STP reports the tree.
	SetSTP(cfg STPConfig) error
	SetSTPPort(name string, cfg STPPortConfig) error
	STP() (STPStatus, error)

	// MLAG.
	//
	// SetMLAG makes this switch one of a pair, or not. SetLAGMLAG gives an
	// existing LAG an MLAG id, 1 to MLAGMaxID, or 0 to take it back; the
	// peer's LAG with the same id is the other half. The peer-link cannot
	// itself be an MLAG interface. MLAG reports the pair.
	SetMLAG(cfg MLAGConfig) error
	SetLAGMLAG(name string, id int) error
	MLAG() (MLAGStatus, error)

	// Virtual gateway.
	//
	// SetVirtualMAC sets the MAC every virtual gateway on this switch is
	// answered with; it must be a unicast MAC, and the same on both of a
	// pair. AddVirtualGateway puts a shared address on an existing SVI
	// (IPv4; the prefix is the SVI's subnet); DelVirtualGateway takes it
	// off. Deleting the SVI takes its gateways with it.
	SetVirtualMAC(mac string) error
	AddVirtualGateway(svi string, addr netip.Prefix) error
	DelVirtualGateway(svi string, addr netip.Prefix) error
	VirtualGateways() ([]VirtualGateway, error)

	// Access lists. See acl.go. SetACL adds the rule or replaces the one with
	// the same sequence number; DelACL removes it; ACLs lists every rule the
	// datapath holds, installed or not, with its hit count.
	ACLs() ([]ACLEntry, error)
	SetACL(r ACLRule) error
	DelACL(seq int) error

	// L2.
	FDB() ([]FDBEntry, error)

	// L3.
	AddAddress(port string, addr netip.Prefix) error
	DelAddress(port string, addr netip.Prefix) error
	AddRoute(r Route) error
	DelRoute(prefix netip.Prefix) error
	Routes() ([]Route, error)
}
