# VLANs and routed VLAN interfaces

802.1Q VLANs on front-panel ports, access and trunk, and SVIs: a routed
interface for a whole VLAN, `vlan<VID>`, which is what Cisco calls
`interface Vlan10`. switchapi 1.2. The switching and the routing both happen
in the chip.

Proven on 2026-09-24/25 on all three Broadcom families in the lab and on all
four of its NOSaic switches, between NOSaic switches, with traffic:

| board | chip | datapath | access | trunk + native | routed into the VLAN by the chip |
|---|---|---|---|---|---|
| [Arista 7050SX2-72Q](../platform/arista-7050sx2-72q/README.md) | Trident2+ | td2p | ✅ | ✅ | ✅ |
| [Arista 7050TX-64](../platform/arista-7050tx-64/README.md) | Trident2 | td2 | — | ✅ | — |
| [Edgecore AS5610-52X](../platform/edgecore-as5610-52x/README.md) | Trident+ | tdp | — | ✅ | ✅ |
| [Cisco Nexus 3172TQ](../platform/cisco-n3172tq/README.md) | Trident2 | td2 | — | ✅ | ✅ |
| [Juniper EX2200-C-12T-2G](../platform/juniper-ex2200-c-12t-2g/README.md) | Prestera xCat | xcat | ✅ | ✅ (trunk, tagged) | routed by the CPU |

A dash is "not tested on that board", not "does not work". On the 3172TQ,
eth1_54 as a trunk to the 7050SX2's Et49 carried tagged and native traffic
with OSPF over the native SVI, and its chip routed 20/20 packets from the
routed eth1_31 into the tagged VLAN with the CPU counters unchanged. The
virtual board implements the same contract with a Linux bridge, and `make
dataplane-test` drives it with traffic on every build.

The EX2200 (Marvell, not Broadcom: `datapath/xcat/vlan.c`) was proven on
2026-12-21 against the 7050TX-64. VLAN 100 had a trunk port and an access
port, and traffic was switched both ways in the chip. Its SVI, `vlan100`,
answered ARP and TCP over the tagged path and the untagged one. Its SVIs are
routed by the CPU, not the chip.

## The model: every port is routed until it is switched

A front-panel port starts as a **routed** port, as it always has: a tap
(`swp1`, `et49`, `eth1_54`) that takes addresses, runs OSPF and forwards in
the chip through its own router interface.

It becomes a **switched** port the moment it joins a VLAN, and goes back to
routed when it leaves the last one. Nothing else marks the difference: there
is no `no switchport` to type, and no port is half of each.

|  | routed port | switched port |
|---|---|---|
| member of | its own private service VLAN, alone | the user VLANs it was put in |
| untagged frames go into | the service VLAN | its native VLAN, if it has one; otherwise they are dropped |
| its tap (`swp1`) | sends and receives | is silent: an SVI speaks for the VLAN instead |
| addresses go on | the port | `vlan<VID>` |

An **SVI** is `vlan<VID>`, an interface the datapath makes for a VLAN. It
takes addresses like any other interface, OSPF runs over it, and the chip
routes through it: a packet arriving on any port and routed to a neighbour
behind the SVI leaves by whichever member port that neighbour is on.

## Commands

Identical on the Go CLI (the Aristas and the Nexus) and the C CLI (the
AS5610):

    nosaic vlan add <vid>
    nosaic vlan del <vid>

    nosaic switchport <port> access <vid>
    nosaic switchport <port> trunk <vid>[,<vid>...] [native <vid>]
    nosaic switchport <port> none

    nosaic svi add <vid>
    nosaic svi del <vid>

    nosaic show vlans
    nosaic show caps                 vlans / svis, contract 1.3

`switchport` **states the port's whole membership**, not a change. Whatever
the line does not name is removed, so

    nosaic switchport swp49 trunk 10,20 native 1

leaves swp49 in 1 (untagged) and 10 and 20 (tagged) and nothing else, however
it was before. Running it a second time does nothing. That is what lets the
same line sit in a configuration file that is applied over and over.

`show vlans`:

    VLAN  SVI      UNTAGGED  TAGGED
    100   vlan100  -         et52
    200   vlan200  et52      -

A worked example, access ports and a routed VLAN:

    nosaic vlan add 10
    nosaic switchport swp1 access 10
    nosaic switchport swp2 access 10
    nosaic svi add 10
    ip addr add 10.0.10.1/24 dev vlan10

swp1 and swp2 now switch between each other in the chip, and anything routed
to 10.0.10.0/24 leaves by whichever of them the destination is behind.

### Rules the datapath enforces

- **One native VLAN per port.** An untagged membership replaces the port's
  previous one: an untagged frame can only go into one VLAN.
- **A VLAN with an SVI cannot be deleted.** `svi del` first: an interface
  with addresses and nothing to route for is not a state worth allowing.
- **An SVI needs its VLAN.** `svi add` on a VLAN that does not exist is
  refused.
- **The datapath's own VLANs are reserved.** Every routed port has a private
  service VLAN, and `vlan add` refuses those VIDs with a reason:

  | board | reserved |
  |---|---|
  | 7050SX2-72Q, Nexus 3172TQ | 1001–1054, one per declared port (`tap_<port>=` in `asic.conf`) |
  | 7050TX-64 | 1001–1052, likewise |
  | Dell S6000-ON | 1001–1032, one per 40G cage (`tap_swp1`..`tap_swp32` in `asic.conf`) |
  | AS5610-52X | 3300 + port, for **every** port on the chip, tapped or not |
  | EX2200-C-12T-2G | 1001–1014, one per port (`tap_` in `config/ports.conf`) |
  | 4×10G breakout subports | lane 0 keeps the cage's service VLAN; lanes 1–3 each claim `1000 + logical_port`, or the next unused VID from 3800–3999 if that VID is already used by another port |
  | every board | 4001–4064, one per LAG ([lag.md](lag.md)) |

  The per-port VLANs are what the `tap_` lines in each board's `asic.conf`
  (`taps.conf` on the AS5610) declare, plus any internal service VLANs
  allocated dynamically for 4×10G breakout subports. VLAN 1 is allowed.

- **Two paths between the same VLANs loop** unless spanning tree is on:
  `nosaic stp on` ([stp.md](stp.md)) before the second cable goes in the
  VLAN, not after.

A LAG, `po<N>`, is an interface like a port: `switchport po1 trunk 10,20`
puts all its members in those VLANs as one, and `show vlans` lists it by its
own name. [lag.md](lag.md).

## In network.conf

The same statements, one per line:

    vlan 10
    vlan 20
    switchport swp1 access 10
    switchport swp49 trunk 10,20 native 1
    iface vlan10 10.0.10.1/24 mtu 1600

`apply-network.sh` hands each line to the CLI before it configures any
address. An `iface vlan<N>` line makes SVI N first. `vlan<N>` does not exist
until the datapath makes it, and the address loop would otherwise wait out
its whole deadline for it. The reconcile timer applies them again every 30 s.

⚠ **A datapath restart forgets every VLAN.** nosd keeps its VLANs in the chip
and in memory, the same as the taps and the addresses on them, and the next
reconcile pass puts them back. So for up to 30 s after nosd restarts, switched
ports are routed ports with no addresses and SVIs do not exist. That is the
same window routed ports already have for their addresses.

⚠ **Removing a line does not undo it.** Like `iface` and `route`, the file
states what should exist and never deletes. `nosaic vlan del`,
`switchport <port> none` or `svi del` takes it away on the running switch.

⚠ **Not settings.** Access lists persist as `acl_<seq>` settings through
`config set` (see [acl.md](acl.md)). VLANs persist through network.conf, next
to the addresses and routes they belong with. The two are different on
purpose for now, and one of them should probably move.

## QinQ (802.1ad)

A provider bridge: a customer's traffic, tagged or not, carried across the
network inside one service VLAN, with the customer's own VLANs untouched
inside it. switchapi 1.13, `Capabilities.QinQ`.

    nosaic vlan add 500
    nosaic switchport et3 tunnel 500                # a customer port
    nosaic switchport et52 trunk 500 tpid 0x88a8    # a provider trunk

The same lines go in network.conf.

- **`tunnel <svid>`** makes a port or LAG a customer port of service VLAN
  `svid`, and that is its only membership. Every frame it receives, tagged or
  untagged, gets `svid`'s tag on the outside, and its own tag, if any, rides
  inside. An untagged frame ends up with `svid`'s tag alone -- one tag, not
  two. Leaving by it, the outer tag comes off.
- **`tunnel <svid> access <cvid>`** (switchapi 1.14) gives untagged ingress a
  tag of its own first, instead of folding it straight into `svid`: the
  port's membership becomes `cvid`, an ordinary access assignment, and
  `svid` wraps it as the outer tag regardless of whether the frame arrived
  tagged or not. `cvid` must be a VLAN that exists and differ from `svid`.
  An untagged frame now leaves double-tagged, `cvid` inside and `svid`
  outside, instead of carrying `svid` alone.
- **`tpid`** on a trunk sets its outer tag's ethertype: 0x8100 (802.1Q, the
  default), 0x88a8 (802.1ad), 0x9100 or 0x9200. A trunk line without one puts
  it back to 0x8100, as does a port going back to routed.
- `show vlans` lists tunnel ports in their own column, and a trunk's TPID
  beside it when it is not 0x8100. A tunnel port with a separate customer
  VLAN is listed under that VLAN, with the service VLAN it is wrapped in
  named beside it:

      VLAN  SVI  UNTAGGED  TAGGED        TUNNEL
      10    -    -         -             et3(500)
      500   -    -         et52(0x88a8)  -

In the chip it is Broadcom's double-tag mode: a customer port is
`DTAG_MODE_EXTERNAL`, which always adds the service VLAN's tag over whatever
a frame already carries. The outer TPID is per port. A separate customer
VLAN adds one more piece: a VLAN_XLATE double-tag table entry
(`bcm_vlan_dtag_add`) that pushes the service VLAN as a second tag over the
one the port's own membership gave an untagged frame.

**The `access <cvid>` form is confirmed on real hardware.** Proven on the
7050SX2 on 2026-12-03: a genuinely untagged frame sent into an `et5 tunnel
2000 access 100` customer port arrived at the provider trunk double-tagged,
`0x88a8`/VLAN 2000 outside and `0x8100`/VLAN 100 inside, captured off real
fibre with `tcpdump`. The first attempt failed silently -- the chip's
`BCM_PORT_DTAG_ADD_EXTERNAL_TAG` flag never synthesizes an inner tag for an
untagged frame on its own, and nothing wrote `new_inner_vlan` -- fixed by
always keying port membership/PVID off the service VLAN and writing the
inner VLAN through a new `dtag_inner_vlan_set()` helper
(`datapath/common/vlan.c`). The pre-existing single-VLAN path was re-tested
after the fix and still works. See
[qinq-access-port-test-results.md](qinq-access-port-test-results.md).

Proven on 2026-09-28:
- **Topology:** the 7050SX2 and the 7050TX-64 as the provider, S-VLAN 500
  over their 40G link at 0x88a8.
- **Customers:** the AS5610 and the Nexus 3172TQ, each a plain trunk with
  tagged VLANs 10 and 20 and native VLAN 30.
- **Traffic:** 20 of 20 pings on each tagged VLAN, and 10 of 10 on the
  untagged one, across the provider.
- **The outer tag on the wire:** with the two ends of the provider trunk set
  to different TPIDs (0x88a8 against 0x8100), 0 of 10 got through. Matched,
  at 0x8100, 0x9100 or 0x88a8, all of them did.
- **The AS5610 (Trident+) as a provider too,** paired with the SX2 over
  swp1-et3 at 0x88a8, with the TX and the Nexus as customers: 20 of 20 on
  VLANs 10, 20 and native 30. A TPID mismatch on its trunk stopped traffic,
  and a match at 0x9100 or 0x88a8 carried it.
- ⚠ **Found and fixed:** a port set back to routed kept its provider TPID,
  and its OSPF adjacency stayed down. Going back to routed now resets it,
  re-tested on the SX2, the TX and the AS5610.
- **The virtual board does not support QinQ.** It reports `QinQ: false`, and
  `switchport ... tunnel` or a `tpid` is refused as unsupported. A Linux
  bridge is 802.1Q or 802.1ad for all its ports at once, so it cannot hold
  customer ports and 802.1Q trunks side by side the way a chip does.

**Found and fixed, proven on real hardware on 2026-12-05.** The 2026-09-28 result
above proves *bridging* double-tagged traffic between remote customer ports across a
provider trunk. It says nothing about a provider trunk terminating locally: an SVI on
the trunk itself, answering for its own IP address on frames that arrive carrying the
non-default TPID. That is a different path through the chip -- it needs the port's own
ingress parser to recognise the custom TPID as a tag at all, not just the VLAN_XLATE
forwarding entries bridging already relies on. `nosaic_vlan_tpid()` was calling
`bcm_port_tpid_set()` alone, which only sets what the port *adds* on untagged egress;
nothing enabled `BCM_PORT_DTAG_MODE_INTERNAL`, the provider side of the same ingress
mechanism as `DTAG_MODE_EXTERNAL` above. Result: a provider trunk with an SVI on it,
`tpid 0x88a8` on both ends, was 0 of 10 pings in either direction -- 100% reproducible,
even though a matched-TPID bridging test passes. Fixed by setting
`BCM_PORT_DTAG_MODE_INTERNAL` alongside the TPID whenever it is non-default, cleared
back to `DTAG_MODE_NONE` at 0x8100. Verified between the 7050TX-64 and the Nexus
3172TQ: `et31`/`eth1_31`, VLAN 2000 at `tpid 0x88a8`, SVIs 10.99.99.1/30 and
10.99.99.2/30 -- 10 of 10 pings each direction after the fix.

## MAC aging

    nosaic mac aging 600        # in network.conf: mac aging 600
    nosaic show mac

A learned MAC address is forgotten after this many seconds without a frame
from it: 10 to 1000000, or 0 for never. The default is 300, 802.1D's.
Addresses the switch installs itself, such as MLAG's synced MACs, are static
and do not age. switchapi 1.12.

The chip datapaths set it before any port is enabled, and again whenever it
changes. On the virtual board it is the Linux bridge's `ageing_time`. The
kernel has no "never", since 0 there turns learning off, so never is given
to it as 1000000 s.

## The virtual board

`internal/nosd/virt` implements the same contract with a Linux bridge that has
VLAN filtering on (`br0`, `vlan_default_pvid 0`):

- a VLAN exists when the bridge itself is a member of it;
- a switched port is enslaved to the bridge;
- an SVI is a vlan device on the bridge.

All of that state is read back from the kernel, so a restarted nosd finds what
it had. It needs the `bridge` tool from iproute2. Without it, VLANs are
refused as unsupported rather than faked.

`make dataplane-test` checks, on every build:
- the contract suite passes;
- an access host reaches a tagged trunk host;
- a host in another VLAN on the same subnet is refused;
- an SVI answers both.

## How it works in the chip

`datapath/common/vlan.c`, shared by every Broadcom datapath.

**Joining a VLAN** takes the port out of its service VLAN, turns on ingress
filtering and learning, and sets FORWARD in the VLAN's own spanning-tree
group. Ingress filtering is what stops untagged frames on a trunk that has no
native VLAN from falling into the old PVID and reaching the routed tap. The
spanning-tree group has to be the VLAN's own because the port's default group
is not the one that decides. **Leaving the last one** reverses all of it and
flushes the port's learned MACs.

**The chip switches.** Learning, flooding and forwarding between members
happen in silicon; the CPU sees none of it. On a 7050SX2, 20 pings switched
between two access ports left the CPU's counters exactly where they were.

**An SVI is a tap and a router interface.** The tap `vlan<VID>` is kept apart
from the port taps, so nothing that means "front-panel port" ever sees it. Its
MAC comes from the switch's own base ([switch-derived MACs](#addresses)). The
CPU joins a VLAN only while the VLAN has an SVI, so a VLAN nobody routes for
punts nothing.

**Receive is by VLAN.** A punted frame goes to the tap its VLAN tag names: a
routed port's service VLAN, or an SVI. The source port is only a fallback,
which also sidesteps the 40G ports' source-port numbering.

**An SVI's next hop has no fixed port.** l3sync looks the neighbour's MAC up
in the chip's L2 table to find the port, and rewrites the egress object in
place when the neighbour moves. Routes and host entries follow without being
touched. The SVI's own transmit does the same lookup, and floods to the
members when the MAC is unknown.

⚠ **An L2 entry's port is (module, port), not a logical port.** The Trident+
has more ports than one module ID covers. On the AS5610, a neighbour behind
swp51 (logical 51) is reported as port 19 on the second module, and an egress
object built for "19" sends routed traffic out of a dark 10G port.
`nosaic_l2_port()` translates. The same split is why the 7050SX2's 40G
source-port numbers read 17, 19 and 20 for 49, 51 and 52.

**Every address of an interface is sent to the CPU.** Each IPv4 address on an
interface, not only the first, gets a to-CPU host entry, and addresses that go
away lose theirs. Before 2026-09-24 only the primary did, and only once: a
secondary answered ARP and dropped everything else sent to it, and an SVI given
back to a VLAN with a new address never received anything.

## Addresses

Every tap and SVI MAC is `02:<low four bytes of the switch's base MAC>:<index>`:
- locally administered;
- distinct per port within a switch;
- distinct between switches.

At boot, `/etc/nosaic/switch-mac.sh` works out the base, before the datapath
starts. It takes the first of:
- the board's identity (`nosaic platform mac`, the ID PROM on the 3172TQ);
- the `mac` on eth0's line in this switch's `network.conf`;
- eth0's own address, if it is a real one: not multicast, not locally
  administered, and not a vendor OUI with the all-zero suffix an unprogrammed
  NIC reports.

It writes the result to `/run/nosaic/base_mac`. An explicit `tap_mac_base`
setting still wins. With none of these, the datapath says so once and falls
back to `02:00:00:00:00:xx`, which is the same on every NOSaic switch.

## Contract

switchapi 1.2, with MAC aging added in 1.12 and QinQ in 1.13
(`internal/switchapi`). Every datapath (the in-memory reference, virt, and the
C daemons through `/run/nosd.sock`) implements:

| op | call | |
|---|---|---|
| `vlan.add` / `vlan.del` | `AddVLAN` / `DelVLAN` | DelVLAN refused while an SVI exists |
| `vlan.port` | `SetPortVLAN(port, vid, tagged)` | untagged = native, one per port |
| `vlan.port.del` | `DelPortVLAN(port, vid)` | the last one makes the port routed |
| `vlans` | `VLANs()` | VID, members (tagged or not), SVI |
| `svi.add` / `svi.del` | `AddSVI` / `DelSVI` | interface `vlan<vid>`, addresses via AddAddress |
| `mac.aging.set` / `mac.aging` | `SetMACAging` / `MACAging` | seconds, 0 for never |
| `vlan.tunnel` | `SetPortTunnel(port, svid, cvid)` | svid 0 turns it off; cvid 0 for none; `VLANMember.Tunnel`/`SVID` |
| `port.tpid` | `SetPortTPID(port, tpid)` | outer TPID on a trunk; `VLANMember.TPID` |
| `capabilities` | `Capabilities()` | `VLANs`, `MaxVLANs`, `SVIs`, `MACAging`, `QinQ` |

`nosaic verify contract` runs the conformance suite against the live datapath
over its socket. It checks that memberships read back, that the native-VLAN
rule holds, that tagged beside native is a trunk, and that an SVI takes an
address and blocks DelVLAN. It creates and removes VLANs 100 and 200 and an
address on the first port, so it is for a switch being brought up. On the
hardware datapaths the `l3.addr.*` checks fail, which is not about VLANs: the
C daemons claim L3 but leave addresses to Linux and do not serve those ops.

## Not done

- **Access, trunk, native and QinQ tunnels only.** No private VLANs, no voice
  VLAN, and no per-VLAN MTU. An SVI's MTU is whatever `iface ... mtu` or
  `ip link` sets.
- **`l2.fdb` on the Arista 7150S only.** There the datapath serves the MAC
  table (learned and installed unicast, by VLAN and port) and `show mac`
  lists it under the aging time. The Broadcom boards learn too, but do not
  serve the table over the contract yet, so their `L2Learning` is false
  and `show mac` gives the aging time alone.

Spanning tree, port channels and MLAG, once on this list, have their own
pages: [stp.md](stp.md), [lag.md](lag.md), [mlag.md](mlag.md).
