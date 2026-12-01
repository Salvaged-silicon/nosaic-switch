# The FM6000 forwarding pipeline: NOSaic's design

The capture's pipeline configuration is one coupled system, not a list of
blocks (todo.md, "Retiring the replay"). This file is the plan for replacing
it whole: what NOSaic needs from the pipeline, how the capture's pipeline is
wired (decoded 2026-11-29 with `tools/`), and the conventions NOSaic chooses.

## The acceptance test

`tools/lab/pipeline_suite.py` and `tools/lab/baseline.json`: 29 traffic cases
(routed, switched in a VLAN, through an SVI, and learning) and where each
must go. A
pipeline of ours is done when it matches the baseline -- encodings and
register contents are free. It waits for the transit next hops to resolve
first; before their host routes exist, transit is punted (a glean), which
would read as a difference that is only timing.

## How the pipeline is wired

Frame data flows parser -> mapper -> FFU -> next hop -> L3AR -> L2 lookup /
L2 filtering / GLORT -> L2AR -> (CM, scheduler) -> MOD. What ties the stages
together are the **action flags** (76 bits, rewritten along the way) and a
handful of **class IDs**:

| Stage | Inputs it keys on | What it decides | State, in the capture's design |
|---|---|---|---|
| parser (ours, `ucode.c`) | frame bytes | FIELDS, flags 0..39 | done |
| mapper | FIELDS | class IDs: DMAC_ID1 (router MACs: system MAC, VRRP ranges), DMAC_ID3 (15 reserved-multicast classes: BPDU, pause, slow, LLDP, GARP/GVRP, PVST, IS-IS, 01:00:5e), protocol, L4 port ranges, DIP classes (224/4, 224.0.0.x ...), VID tables, source-port IDs, QoS | to design |
| FFU | mapper keys + scenario | slices 0-2: a control-plane classifier (39 rules, a traffic-class code in W8C, a few direct switches to GLORT 0xfffe/0x83000); BST 2-3 and CAM 12-15: the FIB (**ours**, `routed.c`); 16-19: IPv6 default/receive routes; 21-23: interface-subnet rules | FIB done; under our L3AR only the FIB runs, scenario stage ours (`ffu_own.c`) |
| next hop | FFU route | DMAC, VLAN, ECMP | ours (`routed.c`) |
| L3AR | flags, FFU data/tags, NEXTHOP_TAG, mapper classes, VIDs, source port | **rewrites the flags wholesale** (every rule masks most of bits 0..51 and sets its own); MAC table lookup profiles, VID, GLORTs, QoS, hash | to design |
| L2 lookup, L2 filter, GLORT map | VLAN, MACs, DGLORT | MA1/MA2 hit and tags, ingress/egress VLAN filtering, destination masks; GLORT plan: front ports 0x00-0x7f, CPU/receive 0xe000, 0xff00-0xffff, multicast ranges from 0x3000 | to design |
| L2AR | L3AR's flags, MA results, DMAC/SMAC classes, ALU zero bits, L2F state, SMASK | final disposition: DMASK transforms, CPU codes, trap headers, mirrors, learning write-back, QoS, MOD data | to design (set 7 done: inert) |
| MOD | L2AR's MOD data and flags | egress rewrite microcode: tagging, routed rewrite, CPU F64 | to decode |

Two consequences shape the plan:

1. **The flags are the interface between stages, and L3AR redefines them.**
   L2AR's conditions refer to L3AR's flag vocabulary, not the parser's. NOSaic
   defines that vocabulary once (below) and generates L3AR and L2AR against it.
2. **The FFU's key-mux numbering is not documented** (the datasheet defers it
   to a register chapter it does not have, the header does not enumerate it).
   NOSaic does not need the FFU for classification -- parser flags and mapper
   classes reach L3AR and L2AR directly -- so the plan keeps the FFU to the
   FIB, whose scenario configuration already works, and measures the mux
   numbering on hardware only if an FFU rule is ever needed.

## What NOSaic needs

From the board's features (README, "What each switch can do": routing v4/v6 +
ECMP, VLANs/SVIs, learning) and the suite's cases:

- **Routed ports**: unicast v4/v6 routed by the FIB with TTL/hop-limit
  decrement and MAC rewrite; frames for the switch (its addresses, connected
  subnets' unresolved hosts) to the CPU; TTL <= 1 to the CPU; bad checksum
  and incomplete headers dropped; frames to a foreign DMAC dropped. IPv4
  multicast on a routed port goes to the CPU whatever the group, as IPv6's
  does (the mapper's DIP classes cannot pick out 224.0.0.0/24 at L3AR; see
  "On hardware" below).
- **Control plane to the CPU**: ARP, ND/RA (ICMPv6 to ff02::/16 and to the
  switch), OSPF (224.0.0.5/6, ff02::5/6), IS-IS, LLDP, broadcast on a routed
  port. BPDUs dropped until STP is offered.
- **Switched ports (VLANs)**: learning, known unicast to its port,
  broadcast/unknown unicast/multicast flooded to the VLAN less the source;
  ingress VLAN filtering; SVIs as the CPU behind a VLAN.
- **CPU transmit**: F64-tagged frames from the host port, directed (DGLORT)
  or through the pipeline.

## Plan

1. ~~Acceptance suite and baseline~~ (`tools/lab/`, 2026-11-29).
2. Decode the remaining blocks the way L2AR, L3AR and the mapper are: L2F,
   GLORT, MOD. (`tools/l2ar/`: `l2arpol.py`, `l3arpol.py`, `modprog.py`,
   `dumpregs.py`.) MOD's structure is the datasheet's (5.21: 16 command
   slices + one four-command slice, 14 value slices of 4 bytes, a serial
   modifier with nine commands), but the 8-bit command encoding is not
   documented; the capture's program suggests opcode in bits 7:5 and a count
   in 4:0 (0x0b = SKIP 12, over the two MACs) -- to be settled with a MOD
   simulator against cases whose output is known (routed rewrite, tag
   insert, F64 to the CPU). MOD is microcode, like the parser, and gets the same
   treatment: a simulator, then a generator of our own checked against the
   capture's program on the cases NOSaic uses.
3. Write down NOSaic's conventions -- flag vocabulary after L3AR, class IDs,
   CPU codes, MAC-table tags, GLORT plan -- in this file.
4. Generate mapper, L3AR, L2AR, flags CAM, L2F and GLORT tables from them,
   behind a flag so the default boot is untouched, and iterate on hardware
   with the suite (configuration can be rewritten live with `fm6000-probe`
   between boots).
5. ~~When the suite matches the baseline, make it the default~~ (2026-11-30):
   the capture's L3AR, L2AR and FFU writes are skipped on every boot;
   `/mnt/flash/pipeline-capture` plays them again, for an A/B comparison.

## NOSaic's L3AR and L2AR: the design (draft, 2026-11-30)

Decided 2026-11-30: NOSaic writes its own L3AR and L2AR (and drops the
FFU's control-plane slices) from what it needs, rather than regenerating
the capture's 144 + ~500 rules decision for decision. Behaviour may differ
from the capture where NOSaic does not need a feature. The acceptance
test stays the pipeline suite.

Every other stage the two connect is already NOSaic's: parser (`ucode.c`),
mapper classes (`mapper.c`), FIB and next hops (`routed.c`), GLORT map
and L2F (`dmask.c`), MOD (`mod.c`). The reference for what each mux can
select is the datasheet's 5.10.7 (Tables 5-37 to 5-48), 5.11.7 and 5.17.

### The constraint that shapes it

L2AR's TCAM sees nothing L3AR computed except ACTION_FLAGS[51:0] and
ACTION_DATA.W8F -- no next hop, no FFU data, no mapper address classes
(Table 5-71). It does see the MAC-table results, L2F's ISTATE, SMASK, the
DGLORT, and the mapper's DMAC/SMAC/EtherType classes directly. So:

- **L3AR classifies, L2AR disposes.** L3AR does what needs L3 knowledge
  -- route, receive, TTL, IP exceptions, the IP control protocols -- and
  writes one *disposition* into flags 51..44. L2AR combines it with what
  only it sees, and decides where the frame goes, whether it learns, and
  what MOD is told.
- **Fixed-function flag ranges are set on purpose.** FORWARD_FLAGS
  (33..24) and TAIL_FLAGS (43..34) drive the scheduler, policers and
  MAC-table writes (Tables 5-76, 5-77). L3AR's default rule clears them.
  L2AR sets MA_WriteBack / MA_WriteNew (41, 42) for learning, and nothing
  else there. The mapper's flags 40..43 would otherwise land on policer
  credit and MAC writes.

### Flags

| Bits | At L3AR input | NOSaic's use at L3AR output |
|---|---|---|
| 23..0 | parser (`ucode.c` FL_*) | kept for L2AR (multicast 11, broadcast 12, ...) and MOD (3 F64, 4 tag-in, 8 IP, 9 IPv6, 23 tag) -- **but not 14, 16, 17, 20**, whose parser meanings (head fragment, TCP control, TTL low, priority tag) MOD would read as TTL decrement, SMAC/DMAC rewrite and a trap code; L3AR sets 14/16/17 for a routed frame; L2AR adds the CPU trap codes 5/18/20 |
| 33..24 | parser scratch (26 ARP, 27 fragment, 28 TCP) | 28..24 kept for L2AR, **which clears them at its output**; 33..29 0. FORWARD_FLAGS leave L2AR all 0 (cut-through as SAF_MATRIX allows) |
| 43..34 | parser 34/35 PAUSE, 36..39 errors; mapper 40..43 | TAIL_FLAGS: 34/35 kept (PAUSE handling is fixed-function); the rest 0 |
| 51..44 | mapper 44, FFU 45..48 (Switch, Route), next hop 49..51 | the disposition: 47..44 class, 51..48 reason |

Dispositions (class in 47..44):

| Class | Meaning | L2AR does |
|---|---|---|
| 0 | none of the below: L2, switch it | MAC lookup; known unicast to its port, else flood the VLAN; learn on switch ports |
| 1 | route: FFU_Route, next-hop tag 0, TTL > 1 | forward as L3AR set it (the routed VLAN) |
| 2 | receive: for the switch (next-hop tag 4, or a local address) | to the CPU, reason in 51..48 |
| 3 | IP exception: TTL <= 1 on a routed frame, bad checksum, options | TTL: to the CPU; checksum: drop |
| 4 | IP control plane: IPv4 and IPv6 multicast on a routed port (OSPF, ND/RA, IGMP ...) | to the CPU |
| 5 | drop: foreign DMAC on a routed port | drop |
| 6 | from the CPU, directed (F64 DGLORT set) | to that DGLORT, no lookup |
| 7 | from the CPU, through the pipeline (SVI) | as class 0 in the frame's VLAN |

L2-only control traffic -- ARP, LLDP, LACP, STP, IS-IS, broadcast on a
routed port -- is L2AR's to recognise, from the mapper's DMAC class and
EtherType class, which it sees.

### Routing without MAC-table entries

A routed frame's egress is its next hop: the DMAC goes to MOD (MOD_DATA
W16F/E/D from NEXTHOP_DATA W16C/B/A) and the egress VLAN is NEXTHOP W12A,
the port's routed VLAN (1006, 1007, ...). L3AR sets the DGLORT to the
flood GLORT 0xfffe. L2F's egress VLAN stage then leaves exactly the one
port, since each routed VLAN's only front-panel member is its port (as
`routed.c` writes it). The routed ports need no MAC-table entries for
their neighbours, and learn nothing.

### Order of work

1. ~~l3arsim.py~~ (b5262f3). L2AR has l2arsim.py.
2. Spec cases for each disposition, as l3arsim/l2arsim inputs (keys built
   from our parser, mapper and FIB conventions), with the output each must
   produce.
3. `l3ar.c`: our L3AR, the disposition classes above -- with EOS's L2AR
   still in place it cannot be deployed alone, since that L2AR keys on
   the capture's flag vocabulary.
4. ~~`l2ar.c` against the same vocabulary; then both together, on hardware
   with the suite~~ -- the default since 2026-11-30.
5. ~~FFU: only NOSaic's slices~~ (fc33d36, scenario stage in `ffu_own.c`);
   the remaining captured blocks (ESCHED, policers, sweeper) last.

## Where ours differs from the capture's, on purpose

`tools/lab/baseline.json` is the capture's pipeline (a boot with
`/mnt/flash/pipeline-capture`). Ours matches it but for:

| Case | Capture's | Ours | Why |
|---|---|---|---|
| v4-mcast-239 | dropped | to the CPU | IPv4 multicast on a routed port goes to the CPU whatever the group, as IPv6's does: L3_DIP_ID3 cannot pick out 224.0.0.0/24 (below) |
| v4-no-route | out of et1 | to the CPU | the capture's stale FFU routes forwarded a prefix the kernel has no route for |
| learn-unknown-uc | et1 only | et1 and the CPU | unknown unicast floods to every member of the VLAN, the SVI's CPU included -- a Linux bridge's behaviour, and the virtual board's |

## On hardware (2026-11-30): what the documents did not say

Found getting our own L3AR, L2AR and FFU to pass the suite (21 of 22 cases
as the default boot; the one difference is routed-port IPv4 multicast to
the CPU, by design). Each was measured on the chip.

- **L3AR_KEY_CFG must be 0xf.** EnableKeySet[3:0] decides which of the
  key's four 64-bit sets the CAMs compare. With 0 (read back as 1) only
  bits 0..63 were compared: every condition above bit 63 was silently
  ignored, and ISL_SGLORT reached the actions as 0, so the CPU saw source
  GLORT 0 for every port. The capture holds 0 here; EOS sets 0xf at run
  time. Found by loading EOS's blocks into our mode one by one, then
  diffing the whole register state of both modes. `l3arsim.py` now
  models it (a disabled set's bits match anything) and `l3ar_spec.py`
  fails on anything but 0xf.
- **L3_DIP_ID3 reads 0** for 224.0.0.5, measured bit by bit: the mapper's
  DIP classes do not reach that key field. EOS never uses it.
- **NEXTHOP_TAG is compared on the low nibble**, the next hop's TAG[3:0];
  EOS tests single bits there, and the upper nibble carries other
  content.
- **EVID1 Select 3 is NEXTHOP_DATA.W12A**, the next hop's VLAN. Our
  extraction of Table 5-37 is misaligned there and reads as Select 2;
  with 2 the routed frame's egress VID was 0, so the egress-VLAN (L2F
  stage 4) and egress-STP (stage 10) stages each dropped every routed
  frame. Found by turning the DMASK profile's stages off live
  (L2F_PROFILE(st, p) at 0x1a1000 + 0x10 st + p), then trying every
  select value on routed transit.
- **A live CAM edit writes both words of each 64-bit field, low word
  first.** Writing the high word alone zeroes the low one; single-word
  writes to the low word do not stick. Write a whole rule, in order.
- **FFU slice enables, scenario registers and BST root keys are
  shadowed**: a write takes effect on the FFU_ATOMIC_APPLY strobe
  (0x3f0000) and reads back unchanged until then -- and the strobe is per
  engine, **1 for the CAM slices, 2 for the BST**. With only 1, the BST
  kept its old scenarios and root key, `fm_fib_program()` read the live
  root key back as 0 and wrote its partition over ours, and no IPv4
  route matched (install403). CAM and action entries are not shadowed.

### MAC aging (`aging.c`)

A learned entry (precedence 2) carries one bit of age, TAG bit 0, "seen".
Learning writes it set. The MAC table's sweeper (5.11.9) walks the whole
table, one pass every aging/2 seconds (timer 0; SWEEPER_CFG word 0 is
clock cycles per entry, measured at about 94 MHz), with two rules: an
unseen learned entry goes to precedence 0, i.e. is forgotten, and a seen
one is marked unseen. L2AR's refresh rule writes an unseen entry back seen
on the next frame from it (MA_WriteBack, which needs MA2_WriteBackEnabled,
flag 52), so each entry costs at most one write-back per pass, and the
write-back also moves a station that changed ports. An address is
forgotten half to all of the aging time after its last frame. Static
entries (precedence 3) never age. `nosaic mac aging <s>`, the contract's
`mac.aging.set`; 0 stops the sweeper.

The sweeper's rule key follows the MAC entry's layout (TAG bit 0 at key
bit 96) except that **Prec's two bits are swapped**: a learned entry (Prec
2) has key bit 72 set and 73 clear. Measured -- rules written in the MAC
entry's order never matched anything.

Learning itself was broken until this work: the L2AR flags CAM's POLARITY
and VALUE registers (3 words each, sharing one staging register) were
written interleaved, so POLARITY took VALUE's words and MA_WriteNew fired
on a learning tag's *miss*. The suite did not see it -- with two ports a
flood and a learned unicast leave by the same port -- so it now has a
`learn` mode with an SVI in the VLAN, where a flood also reaches the CPU.

The age is in TAG rather than DATA, though only DATA has a hardware
decrement, because L2AR can see an entry's TAG and not its DATA: refreshing
only an unseen entry needs the condition.

### Routed MTU (`l3ar.c`, `l2ar.c`, `mtu.c`)

The chip has no egress MTU check of its own for routed frames that NOSaic
could find, so the pipeline builds one from L3AR's ALUs:

- **The class.** A forwarding next hop's TAG[1:0] is its egress port's MTU
  class (TAG[2] is still "receive"). `mtu.c` gives out four classes as
  `fib_sync` asks for them; a class no next hop asked for in the last full
  pass is free again. A fifth MTU in use at once shares the class with the
  largest MTU not above it, and if every class is above it the smallest
  class is lowered to it -- a frame may be punted early, never sent longer
  than its port's MTU. A port's MTU is what its MAC accepts (`port.mtu`,
  RxMaxFrameLength less 20); SVI next hops are not checked.
- **The compare.** L3AR's forward rule is one rule per class and family.
  Each sets ALU46 command profile 1 and an operand profile: ALU 4's X is
  L3_LENGTH (select 1), Y the class's MTU as a constant (select 15).
  L3_LENGTH is the IPv4 total length but the IPv6 *payload* length, so the
  IPv6 profile holds MTU − 40. The command is SUB with SwapXY: MTU − length,
  whose overflow, ALU4_Overflow (flag 60), means "too long". Every other ALU
  command is a NOP.
- **The punt.** An L2AR set 1 rule takes class ROUTE with flag 60 to
  DMT_CPU, with VID profile 1 (L2_VID1 = IVID1) so the frame reaches the tap
  it came in on, and tag bit 0, on which the flags CAM clears routing's MOD
  edits (flags 14, 16, 17). The kernel gets the frame as it arrived and
  sends the ICMP, or fragments it.
- **Not usable:** the narrow next hop's W4A aliases MAC bits 40-43, so the
  class cannot ride there.

On hardware (install411/412, et1 at 1400):

- IPv4: 1300 bytes routed in hardware; 1500 with DF answered by ICMP 3/4
  (MTU 1400) out of et2, 20 of 20 in a burst at ~3/s; 1500 without DF
  fragmented by the kernel (1414 + 142) out of et1.
- IPv6: 1300 bytes routed in hardware; 1500 answered by ICMPv6 packet too
  big, 5 of 5 (`Icmp6OutPktTooBigs`). The kernel needs a route back to the
  source: the suite's v6 transit source (2001:470:882d:1032::/64) has
  none on this bench, and the punted frame is then counted
  (`Ip6InTooBigErrors`) but not answered.
- et1's MTU changed live through 1500, 1400, 1450, 1480, 1420, 1440, 1500:
  a 1450-byte DF frame after each was forwarded or answered as its MTU
  said, and freed classes were reused.
- **Open:** in the first MTU runs after a boot (straight after the pipeline
  suite), once the IPv4 1500 DF frames got no ICMP and only one of two
  non-DF frames was fragmented, and once 1500-byte IPv6 frames left et1 at
  MTU 1400. Neither recurred in 32 later sends; not explained.

### LAG filtering (`dmask.c`)

LAG_PROFILE_TABLE, indexed by the DMASK command profile, gives every
profile but the destination-only one the A &= M, B = M transformer for the
LAG mask; LAG_FILTERING_CAM (rev B silicon, 0x7200, one 4-word entry per
port, absent from the register header) is all ones, so no port is pruned.
This board has no LAGs yet.

### The FFU under our L3AR

Only the FIB runs in the FFU (`replay.c`, `ffu_own.c`): the IPv4 FIB in
BST slice 3 (root key 15) and the IPv6 FIB in CAM slices 12..15, whose
rules carry case 2. Every other CAM slice the capture filled -- trap rules
written for EOS's L3AR, and routes EOS had when it was captured, which
forwarded prefixes the kernel has no route for -- is switched off, and the
next hops they pointed at (1-6, 8-10) are cleared.

The scenario stage is ours too. The scenario key (Table 5-12) is
`[15:0] SCENARIO_FLAGS, [23:16] SRC_PORT_ID3, [27:24] L2_DMAC_ID1,
[29:28] VID1_TAG, [31:30] VID2_TAG`. NOSaic selects six flags:

| SCENARIO_FLAGS bit | ACTION_FLAGS bit | Meaning |
|---|---|---|
| 0 | 8 | IP |
| 1 | 9 | IPv6 |
| 2 | 13 | IP multicast destination |
| 3 | 40 | SRC_PORT_Flag1: a front port (clear for the CPU's) |
| 4 | 42 | L2_DMAC_Flag: the router MAC |
| 5 | 43 | L2_VID1_Flag: a VLAN NOSaic configured |

Each FIB lookup has one scenario: unicast IP of its family, from a front
port, to the router MAC, on a configured VLAN. Every other scenario entry
never matches, so no other frame is looked up. The IPv6 slices key on DIP
chunks through byte-mux groups 0, 2, 32 and 34 (DIP[31:0] ... [127:96]),
Top4Mux 1 on slice 12; the BST on group 0 with Top4Mux 23.
`tools/l2ar/ffu_dump.py` lists an image's slices, rules and actions;
`ffu_scenarios.py` its scenario stage by meaning.

## L3AR SetFlags, measured (2026-11-30)

The datasheet gives SetFlags as `ACTION_FLAGS' = ACTION_FLAGS & Mask | Value`
but never defines the action type. Measured: set 0's rule 0 matches every
frame, and flag 14 is outside its mask. Setting that rule's value bit 14
changed the outcome every time -- the test frame was dropped. So **a value
bit acts outside the mask, and a mask bit keeps the flag**, as the formula
says. The capture's set-0 default keeps the parser's flags and clears the
scratch bits 6, 7, 14, 16. Set 3's default keeps all 26 low flags.
`tools/l2ar/l3arpol.py` printed the opposite reading until this.

Probing L3AR through MOD is confounded. MOD sees flags after L2AR, whose
flags CAM rewrites them. A match-all rule in set 3 slot 31 that cleared
flag 16 left routed frames unchanged at MOD. Slot 31 already held a rule,
restored after the test. L3AR and L2AR have to be measured, and designed,
together.

## GLORT map and L2 filtering, decoded (2026-11-30)

Destination GLORT to port mask is two lookups (datasheet 5.14, 5.15). The
GLORT CAM picks a template -- base index plus a sub-index from the GLORT's
low bits -- into the destination-mask tables, which are L2F stages 0-2.
Then twelve L2F stages filter the mask, each configured per profile by
L2F_PROFILE_TABLE. The profile number is L3AR's SetDestMaskCmdProfile.

| Stage | Table | Indexed by | Command | Contents |
|---|---|---|---|---|
| 0-2 | 4K 0-2 | GLORT_DMASK_IDX (top nibble picks the table) | A = M | 1+g: port g; 257: CPU; 258+k: flood 0xfff8+k; 0x2f00+k: flood 0x3000+k |
| 3 | 4K 3 | IVID1 | state only | VLAN membership (vlan.c, routed.c) |
| 4 | 4K 4 | EVID1 | A &= M | VLAN membership |
| 5 | 4K 5 | EVID1 | B = M | all ones |
| 6 | 4K 6 | IVID2 | A &= M\|B | empty |
| 7 | 4K 7 | source port | B = M | empty |
| 8, 9 | 256 0-1 | L2L_IT_IDX | state only | spanning tree |
| 10 | 256 2 | L2L_ET_IDX | A &= M | spanning tree |
| 11 | 256 3 | source port | A &= M | allowed egress per source port |

IT/ET_IDX come from the VID tables (vidtab.c): 0 for unused VLANs, 1 for
routed and user VLANs, 2 for VLAN 1. The IndexSelect numbering is the
datasheet's listing order (SRC_PORT 0, IVID1 1, IVID2 2, EVID1 3, ...,
L2L_ET 8, L2L_IT 9, GLORT_DMASK 10). That reading is confirmed by vlan.c's
writes to tables 3 and 4, by VID, working.

The capture restricts the spanning-tree sets (stages 8-10) and the
source-port table (stage 11) to the ports it configured -- et1, et2, the
CPU. That is why a newly cabled port links but never forwards.
`datapath/fm6000/dmask.c` generates all of it from the port map: the GLORT
map and profile table equal to the capture's, and every front port in the
spanning-tree and source-port masks.

## MOD, measured (2026-11-29)

The command encoding is in hardware.md ("Egress modify"). What reaches MOD
was measured per traffic class (`tools/lab/modflags.py`: a probe rule per
MOD_FLAGS bit inserting a marker byte):

| Traffic | MOD_FLAGS set |
|---|---|
| IPv4 routed, front port to front port | 8, 14, 16, 17 |
| IPv6 routed | 8, 9, 14, 16, 17 |
| switched, untagged in | none |
| switched, tagged in, untagged out | 4, 8, 23 |
| CPU-originated (directed), to a front port | none observed (bit 3 not resolved) |

and the capture's program, run in `tools/l2ar/modsim.py` on those keys and on
each bit added alone, says what each bit asks of MOD:

| Bit | Edit |
|---|---|
| 3 | F64 tag in the frame: delete 8 bytes after the MACs |
| 4 | one 802.1Q tag in the frame: delete 4 |
| 8 | IP: rewrite DSCP (IPv4, with checksum) / traffic class (IPv6) from QoS |
| 9 | IPv6 (selects the IPv6 forms) |
| 14 | decrement TTL / hop limit (IPv4 with checksum) |
| 16 | SMAC := router MAC (a constant in the program: 44:4c:a8:31:5d:ab here) |
| 17 | DMAC := next hop (MOD_DATA.W16F/E/D) |
| 18 | PTP edit (correction field region) |
| 5, 18, 20 | to the CPU: the F64 tag's DGLORT is a trap code (0xff05, 0xff83, 0xff85) |

Key bits besides MOD_FLAGS: V1T inserts a tag {MOD_MAP_DATA.W16E (TPID),
VPRI1/VID1}; V2T an outer one {W16F, VPRI2/VID2}; VID_EQ cancels the routed
rewrite (multicast back onto its own VLAN); DST_PORT_TAG 0x002/0x132 (the CPU
ports) inserts an F64 tag {QoS, MOD_DATA.W8D/E, VPRI1/VID1, MOD_DATA.W16A,
W16B} after the MACs.

### Ours (`datapath/fm6000/mod.c`)

NOSaic's own MOD program implements this table, keyed on the same flags --
the interface L2AR writes -- with the router MAC read from the mapper's DMAC
CAM rather than built in. Its layout: command slices 0 DMAC, 1 SMAC, 2 F64
in, 3 802.1Q in, 4 F64 out, 5 V1T, 6 V2T, 7 EtherType, 8.. the IP header;
PAUSE and PFC frames are built in the same slices. Comparing it with the
capture's program frame by frame (`tools/l2ar/moddiff.py`, and every subset
of flags 3, 4, 5, 8, 9, 14, 16, 17, 18, 20, 23 against every port class)
pinned down what the table above leaves out:

- 16 and 17 rewrite a MAC only with 14: a frame is routed when 14 is set.
  Towards the CPU, frames arrive with 16/17 and no 14. install384 rewrote
  those, and et2's traffic to the CPU was lost (the pipeline suite's
  cpu-et2 cases).
- 23 without 4 is a tag that came in and stays: the IP header is 4 bytes
  later.
- 4 (a tag in) and V1T (a tag out) each keep the trap's VLAN clear, and
  flag 5's DGLORT, from applying. An F64 tag in (3) means there is no
  802.1Q tag to delete.
- Port 0 (DST_PORT_TAG 0x002) takes no L3 edits, except under trap 20 on a
  routed frame. There the MACs are rewritten when 16 and 17 are both set,
  and IPv4 is edited but IPv6 is not.

One difference is kept on purpose. Flag 18 (PTP) towards a front port makes
the capture's program skip the IP edits and set bits 7:6 of a byte deep in
the payload (offset 63 for L2 PTP, 89 for IPv4). No PTP field explains that
offset, and NOSaic runs no PTP, so ours leaves PTP frames to the ordinary
edits. A routed PTP-over-UDP frame gets its TTL decremented, as routing
requires.
