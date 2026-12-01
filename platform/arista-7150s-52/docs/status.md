# The 7150S-52 under NOSaic: what works, and what replaced the replay

State of the board on **2026-12-01**, image install422 (nosd 363 KB, no capture
compiled in). Everything marked ✅ was measured on the lab unit with
traffic. Nothing here is a plan.

**The short version.** NOSaic brings the FM6000 up from a cold chip and
configures every block of its forwarding pipeline with its own code. The
default boot writes **no captured vendor value** to the chip, and the normal
build carries no capture at all. Two vendor inputs remain, and neither is in
NOSaic's image (see [Not NOSaic's yet](#not-nosaics-yet)):
- **the SerDes controller's firmware**, read at boot from the EOS image that is
  still on the switch's flash;
- **the clock chip's configuration**, which lives in the clock chip's own
  memory.

- [What works](#what-works)
- [How it is tested](#how-it-is-tested)
- [What the replay was](#what-the-replay-was)
- [What replaced it, block by block](#what-replaced-it-block-by-block)
- [How the last of it was retired](#how-the-last-of-it-was-retired)
- [Not NOSaic's yet](#not-nosaics-yet)
- [Not working, or not tested](#not-working-or-not-tested)

---

## What works

### The switch

| | |
|---|---|
| ✅ Boots NOSaic from Aboot, unattended | squashfs root on flash (`nosaic-slot-a.sqsh`), [install.md](install.md) |
| ✅ Management | `ma1` (the BCM PHY needs the RGMII-delay patch in `recipes/linux`), SSH |
| ✅ Cold chip bring-up | every boot: no EOS run first, no warm inherit |
| ✅ Optics | all 52 cages: presence, EEPROM, laser enable, DOM ([hardware.md](hardware.md#platform-features-work-optics-sensors-psus-2026-09-25)) |
| ✅ Sensors, PSUs | board and remote temperature, PSU presence |
| ✅ Port LEDs | a port's lamp is green while it is admin up with link, dark otherwise; follows changes within a second (`led.c`, on the SCD; encoding confirmed on the panel) |
| ✅ Front ports | **et1, et2** link, forward, punt and learn (et3 forwarded in earlier tests, not re-run on these images). Ports 5-52: the SerDes table (`serdes.c`) knows eight ports |

### Forwarding, all in silicon, from the kernel

The kernel owns the control plane: FRR, the FIB, neighbours and bridges. nosd
mirrors that state into the chip, and the chip forwards.

| | |
|---|---|
| ✅ IPv4 and IPv6 routing | the kernel's FIB in the FFU: IPv4 in BST slice 3, IPv6 in a four-slice 128-bit TCAM chain |
| ✅ ECMP | next-hop groups from the kernel's multipath routes |
| ✅ TTL | decremented in MOD; a TTL-1 packet goes to the CPU, so the kernel sends ICMP time-exceeded |
| ✅ Bad IPv4 checksum | dropped in hardware |
| ✅ Routed MTU | a routed packet longer than the egress port's MTU goes to the kernel unedited, and the kernel answers it ("fragmentation needed" / "packet too big") or fragments it. Up to four MTUs in use at once. Live MTU changes take effect within a FIB pass ([pipeline.md](pipeline.md#routed-mtu-l3arc-l2arc-mtuc)) |
| ✅ VLANs, trunks, SVIs | through switch-api contract 1.13; routing into and out of a VLAN |
| ✅ MAC learning and aging | hardware learning with an age write-back, the MAC-table sweeper ages entries out (`mac.aging.set`), `nosaic show mac` lists the table |
| ✅ To the CPU | ARP, ND, OSPF/OSPFv3 hellos, LLDP, IS-IS, broadcast, link-local multicast, packets to the router itself, packets with no route |
| ✅ Volume | 5000 × 1400-byte packets through et1 with 0% loss (past the 4 MB an egress shaping bucket holds unrefilled) |

**Deliberate differences from EOS's behaviour.** The pipeline suite records three:

| Case | EOS's pipeline | NOSaic's | Why |
|---|---|---|---|
| IPv4 multicast on a routed port | dropped | to the CPU | as IPv6 already does; the mapper cannot pick out 224.0.0.0/24 alone |
| No route to the destination | forwarded | to the CPU | EOS forwarded on stale routes left in the capture |
| Unknown unicast, VLAN with an SVI | flooded to members | members and the CPU | Linux-bridge behaviour, as the virtual board does |

---

## How it is tested

Every change below was judged on the switch, not by its register contents.

- **The pipeline suite** (`tools/lab/pipeline_suite.py`): 29 cases sent from the
  AS5610 into et1/et2 and captured at both ends and at the CPU.
  - **Routed** (16): v4/v6 transit, TTL 1, bad checksum, to-me, to-other-interface,
    ARP, OSPF, OSPFv3, ND, LLDP, IS-IS, broadcast, multicast, foreign DMAC, no route.
  - **VLAN** (6): broadcast, unknown unicast, multicast, learn, known unicast, BPDU.
  - **SVI** (4): to-me, ARP, routed out, routed in.
  - **Learning** (3): learn the source, then known unicast, then unknown unicast.

  It compares against `baseline.json`, recorded on EOS's own pipeline (a
  capture-oracle boot, below). Passing means the baseline except the three
  differences above.
- **The volume test:** 5000 pings of 1400 bytes from the switch through et1.
- **The routed-MTU test:** et1 set to MTU 1400, then 1300-byte, 1500-byte DF and
  1500-byte non-DF frames through it. The same test covers IPv6, and live MTU
  changes through seven values.
- **FATAL_COUNT** (`0x8`): the chip resets itself silently on some faults and still
  reports success. It is read after every boot.
- **Offline, before hardware:** L3AR/L2AR simulators (`tools/l2ar/`) run spec
  cases and 20,000 random-key invariants against each generated image, and unit
  tests cover each generator (`make test`).

---

## What the replay was

To get the chip forwarding at all, earlier builds played back what EOS writes
while it brings the chip up. The capture came in three parts:

| Part | Entries | What it was |
|---|---|---|
| the cold-boot player | 4,194 (3,372 writes, 822 polls) | EOS's cold boot, from just after PCIe comes up through the memory fills |
| player2 | 61,331 | EOS's pipeline configuration after its fills |
| player3 | 215,134 | the rest of EOS's run: its pipeline again, plus its run-time activity |

In all, about 280,000 writes to 92,711 distinct addresses. It came from EOS,
not from documentation or understanding: it was opaque, it could not be
changed, and it could not be redistributed.

The board's rule was always that the replay is allowed as an **oracle**, to
check NOSaic's own programming against, and never as what NOSaic emits
([README](../README.md#the-one-thing-that-must-not-be-copied-in)). It was
retired block by block. Each block got a generator that writes it from
NOSaic's design. An ownership table (`replay.c`) then made the playback skip
the addresses that generator owned. Nothing was retired until the switch
showed the same behaviour, or a deliberate difference, with NOSaic's code
writing the block.

---

## What replaced it, block by block

### The cold boot

| Captured | Writes | NOSaic's | What it does now |
|---|---|---|---|
| SBus loop | 2,752 | — | dropped: op 0x22 status reads of SBus devices 1-4, 86 rounds; nothing written |
| reset, boot commands, PLL | ~88 | `boot_own.c` | SOFT_RESET 0x16; boot commands 2 (bank memory repairs), 1 (FFU slice numbers), 3 (all free lists); PLL_CTRL computed from the datasheet formula for 350 MHz. EOS's scratch-register marker and PCI command write dropped |
| BIST march | ~60 | — | not run: the default boot has skipped it since install347; on a marched chip the later queue-state fill took the chip off the bus (install363) |
| scheduler ring | 177 | `ring_own.c` | the 64-token schedule in token-FIFO form: internal ports locked and marked slow, NEXT_PORT pointing the internal and management ports at themselves |
| tail | 10 | `boot_own.c` | sweeper with only SchedPeriod set (8; 0 stops the chip), the ring's replace tokens cleared, every module out of reset. FC_MRL left at its reset values (what EOS rewrites them to, but for a level counter) |
| SRAM fills | ~1,160 (129 fills) | `sram.c`, `sram_tab.c` | every SRAM's ECC initialised by the CRM engine |
| CM pause config | 6 | — | not written: pause cannot fire with the RXMP pause watermarks at "never" |

**SRAMs: the list is ours, the geometry is the register header's.**
`tools/sram/sramgen.py` holds NOSaic's list of the chip's SRAM tables by name,
which tables are SRAM being a hardware fact. It reads each table's
geometry from the register header, derives the CRM walk from it, and emits
`sram_tab.c`. Its 129 command words are identical to EOS's (`--check`). The
values are NOSaic's: zero, except:
- the CM watermarks at "no limit" until `cmwm.c` sets them;
- ERL_CFG unshaped, at the documented maximum rate and capacity.

### The pipeline

| Block | NOSaic's | Notes |
|---|---|---|
| parser microcode | `ucode.c` | NOSaic's own microcode, generated from the datasheet's encoding; the parser's per-port seed in `parser.c` |
| mapper | `mapper.c` | MAC, EtherType, IP and port classes; the router MAC |
| FFU | `ffu_own.c`, `routed.c` | only NOSaic's FIB runs: its own scenario stage, the IPv4 BST and IPv6 CAM chain. EOS's control-plane trap slices and stale routes are gone |
| next hops | `routed.c`, `mtu.c` | per neighbour, with the egress VLAN and the MTU class |
| L3 action resolution | `l3ar.c` | NOSaic's own rules: a disposition class and reason in the action flags; the routed MTU compare on ALU 4 |
| L2 lookup | `vidtab.c`, `l3ar.c` | per-VLAN tables, a MAC-table forwarding ID per VLAN; lookup command profiles |
| MAC table, aging | `aging.c`, `fdb.c`, `glob_own.c` | 64K-entry mode; the sweeper ages learned entries; the listing |
| GLORT map, L2 filtering | `dmask.c` | destination masks; VLAN membership and spanning-tree state |
| loopback suppression | `lbs.c` | a flood never returns to its ingress port |
| LAG / EACL profiles | `dmask.c` | no LAGs on this board: no port is pruned |
| L2 action resolution | `l2ar.c` | the destination decision, learning with refresh, the MTU punt |
| congestion management | `cmwm.c`, `cmrest.c` | watermarks, maps, shared partitions, pause thresholds |
| store-and-forward | `saf.c` | the matrix as a computed end state (EOS used 34,668 writes) |
| egress scheduler | `esched_own.c` | strict priority on all 12 classes of every port |
| egress rate limits, hashes | `tables.c`, `qos_own.c` | unshaped limiters; L2 hash profiles; policer QoS maps as identity (no policers) |
| egress modify | `mod.c`, `porttab.c` | NOSaic's own MOD program: TTL, MAC rewrite, VLAN tagging, CPU tags |
| single registers | `glob_own.c` | frame timeout off; LED clock; MOD map indexing; the pause sweeper period (96 ns, the rate limiters' time unit) |
| unused blocks | `inert.c` | statistics, mirrors and interrupt masks written so they do nothing |

The design behind L3AR, L2AR and the FFU, and what the documents did not say
about the chip, are in [pipeline.md](pipeline.md).

### After the pipeline

| Captured | NOSaic's |
|---|---|
| player2's remaining writes: sweeper and rate-limiter timers | owned; the cold boot's values stand, and `glob_own.c` sets the pause period |
| player3's remaining 235 writes | not played. They were EOS's run-time state: semaphore spins, its own VLANs' tagging, lock entries, slow-port flags, interrupt masks, MSB_CFG toggles |

---

## How the last of it was retired

The cold boot was the hardest part. Writing the wrong thing at the wrong
moment can hang the whole box, not just the chip. So each stage was first
replaced for **one boot only**:
- nosd reads `/mnt/flash/cold-trial` and **deletes it before it touches the
  chip**;
- a trial that hangs the box costs one power cycle, and the next boot is the
  normal one.

| Trial | Replaced | Result |
|---|---|---|
| `nosbus` | the SBus loop | passed (install414) |
| `ownfill` | the SRAM fills | hung the box on install415; passed on install416 once each fill waits for CRM_STATUS to read 0, as EOS's boot does |
| `ownring` | the scheduler ring | passed (install417) |
| `ownboot` | reset, boot commands, PLL | passed (install418) |
| `nop2t`, `nop3` | player2's timers, player3 | passed alone (install417) and together (install418); one earlier combined boot hung (install416) and has not recurred |
| `owntail` | the tail | passed (install420) |

On **install421**, with every trial made the default, no captured value
reaches the chip. **install422** builds without the captures altogether.

### The capture oracle

The captures are still useful as evidence. `make CAPTURE_ORACLE=1` builds a
**diagnostic** nosd that can play player2 through the ownership table. It
honours two flags:
- `/mnt/flash/pipeline-capture` boots EOS's pipeline in place of NOSaic's. That
  is how `baseline.json` was recorded.
- `/mnt/flash/replay-full` lets the capture configure every block.

It needs the generated `*_eos.h` headers, which are never committed. It is
never shipped. The normal build ignores both flags.

---

## Not NOSaic's yet

These are honest gaps, not oversights.

- **SerDes controller firmware (SPICO).** At boot, `spico.c` reads the 6,000-word
  firmware from the EOS image on the flash (`/mnt/flash/.boot-image.swi`) and
  loads it over the SBus. It is not in NOSaic's image. Without it the SerDes PLL
  did not lock (nine installs).

  An earlier note in [todo.md](todo.md) says fibre needs no Intel firmware. That
  was inferred from the prior work, and it has **not** held on this boot sequence.
  A NOSaic image cannot bring up ports on a switch whose flash no longer holds
  an EOS image.
- **The clock chip (Si5338).** nosd does not program it. It runs from its own
  non-volatile memory, as EOS left it, and running a configuration over that
  stopped the PLLs. The `fm6000-si5338` tool that could program it held
  register data derived from an EOS clock file. It was never run, and it was
  removed from the image and the repository on 2026-12-01, so a new switch whose
  clock chip has never been programmed is not covered.
- **Sweeper SchedPeriod (8) and the unnamed PLL bits** are values the chip has
  always run with. Their fields are named, but what 8 means is not documented.
  0 is known to stop the chip.
- **L2L_MAC_TABLE_CFG.LookupThreshold** is undocumented. It is left at its reset
  value (12; EOS sets 2). The suite passes, but at low rate.

---

## Not working, or not tested

- **Ports 5-52:** the SerDes table knows eight ports. **et4** is down at both ends.
- **Now and then a boot hangs the whole box** (no SSH, console silent), and a
  power cycle boots normally: install412 and install422, both the first
  boot after a deploy, and one nop3+nop2t trial boot (install416). Not
  explained. The console (10.10.25.2:2003) does work, so the next one can be
  watched.
- **Routed-MTU punts are sometimes not answered** (an occasional 1500-byte frame
  gets no ICMP, or is not fragmented). Intermittent; not traced.
- **Cold boot:** our first, chain-mode ring init still runs and always sticks.
  The boot then pulses the chip's reset and runs the cold sequence above.
  `main.c` still carries that path and much of its bring-up history
  (install-numbered experiments).
- **Statistics:** no counters yet. The stats blocks are written inert.
- **Not offered on this board:** LAGs, spanning tree, MLAG, the virtual gateway,
  access lists, QinQ. The board says so in `show caps`.
- **Not tested under load:** the CM watermarks, LookupThreshold, shaping beyond
  the volume test.

What is left, in order, is in [todo.md](todo.md).
