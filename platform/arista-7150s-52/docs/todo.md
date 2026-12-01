# Arista DCS-7150S-52 — what is left

Everything. This is a `planned` board: no NOSaic image has been built for it and
no NOSaic code has touched the chip.

Ordered by what blocks what. Each step is a thing that can be demonstrated, and
a step is not done because the code for it exists.

## The rule this board is being ported under

**No replay, no warm-inherit.** The FM6000 is brought up from a cold chip by code
that knows what it is writing and why. The two shortcuts are both ruled out:

- **warm-inherit** — boot NOSaic from a running EOS without a power cycle so the
  chip keeps EOS's configuration. Proves a byte-mover; produces a switch that
  needs the vendor OS to start, which is the opposite of the point.
- **register replay** — play a captured EOS bring-up trace at the chip. It can be
  made to forward packets. It cannot take a port map, cannot be told to bring up
  a different set of ports, cannot be explained, and carries the licence of the
  capture.

A captured trace is still the best available *oracle* — the ground truth for what
a configured FM6000 looks like. Reading our own chip state back and diffing it
against one is right; emitting one is not.

The line that decides it is **redistribution**. NOSaic has to stay a repository
anyone can take and an image anyone can publish, so no vendor artifact goes in
it — not a trace, not a blob, not a table lifted out of one. That rules out
shipping Arista's parser microcode even under a non-redistributable recipe: this
board generates its own (see
[hardware.md](hardware.md#the-parser-is-microcoded-and-we-write-the-microcode)).

Knowledge is not an artifact. Reading Intel's datasheet and implementing what it
documents is how every driver is written; a datasheet is fetched rather than
committed, as on every other board.

## STATUS — 2026-11-30 (install401, commit ec3e542)

Read this first; the two statuses below are kept for the record.

### Working, verified on hardware

- **Forwarding in hardware**: IPv4 and IPv6 routed by the FIB with TTL and
  MAC rewrite (ECMP included), VLAN switching with learning, flooding and
  known unicast, SVIs (routed into and out of a VLAN), control traffic to
  the CPU. et1/et2 to the AS5610, et3 to the 7050SX2; MTU 1600 on et1-et4.
- **NOSaic's own pipeline, the default boot**: our L3AR
  (`l3ar.c`), L2AR (`l2ar.c`) and the FFU's scenario stage (`ffu_own.c`),
  with only the FIB left in the FFU. The pipeline suite (26 cases,
  `tools/lab/pipeline_suite.py`) gives what the default boot gives but
  two cases, both by design: IPv4 multicast on a routed port goes to the
  CPU whatever the group, and a destination with no route reaches the CPU
  instead of leaving on the capture's stale routes. What it took is in
  [pipeline.md](pipeline.md#on-hardware-2026-11-30-what-the-documents-did-not-say).
  `/mnt/flash/pipeline-capture` plays the capture's L3AR/L2AR/FFU again,
  for an A/B boot.

### Not done

- **Nothing captured is written at boot** (install421, 2026-12-01): the
  cold boot is boot_own.c, ring_own.c and sram.c, player2 is all owned and
  player3 is not played. What is left is to take the captures out of the
  build: main.c's player2/player3 loops and its install-numbered experiment
  paths still reference the `*_eos.h` headers.
- **Routed-MTU punts are sometimes not answered**: now and then a
  1500-byte frame punted for being too long gets no ICMP, or one of two
  non-DF frames is not fragmented. Seen on install412 and install419 (the
  first run after the suite) and install421 (the second run, the first
  clean) -- intermittent, not tied to the suite. Not yet traced: the frame
  may not reach the CPU, or the kernel may drop it.
- **One nop3+nop2t boot hung the box** (install416, console silent); the
  same pair, and each alone, booted clean three times since. Not explained.
- **L2L_MAC_TABLE_CFG.LookupThreshold** is undocumented and left at its
  reset value, 12 (the capture set 2). The pipeline suite passes, but it is
  low-rate: whether 12 costs MA2 lookups under load is not tested.
- **Ports 5-52**: the SerDes table (`serdes.c`) knows eight ports.
- **et4 receives with code errors** that follow the 7150S port, not the
  optics (EPL 16 lane 1).
- **Unicast ARP from the CPU on et1 was lost** for several hours on
  2026-11-30 in both modes (et2 fine), then worked again with nothing
  identified as the fix. If it recurs: test first, then dump the register
  state (`statedump.sh`) and diff it against a working one.
- ~~Link lights~~ (done 2026-12-01: `led.c`, green while up, confirmed on the panel); nosd keeping a port's MTU across an admin toggle; unicast
  lookup for an SVI's hosts; a FIB beyond 500 routes; switch-api socket
  parity.

## STATUS — 2026-11-29 (install368, commit 021ba3d) — superseded

The 2026-09-28 status below it is kept for the record and is
superseded: ports receive, the ring question was overtaken, and one port talks.

### Working, verified on hardware

- **et1 passes traffic through the FM6000 to the CPU and back.** Ping to the
  AS5610 swp6 at 0% loss, about 2 ms; ARP resolves by itself; OSPFv2 and OSPFv3
  Full; 14 routes learned; a remote router answers. That is M5 for one port.
- **Packet DMA works** in both directions, with the frame format settled: an
  inline ISL tag in the order {FTYPE, VLAN, SGLORT, DGLORT}, a 4-byte FCS
  placeholder on TX, padding to 60 bytes (shorter frames are dropped silently),
  and a 4-byte FCS stripped on RX.
- **Both lanes lock** (et1 and et2), and the EPL MAC is configured. Without
  `MAC_CFG` at lane base + `0x10` the link comes up and no frame crosses it.
- **et2 receives**, but only with live writes not yet in code: VLAN 1007, the
  mapper source-port and VID entries, the MOD destination tag and an L2F entry.

### Not working

- ~~**et2 does not transmit.**~~ Fixed in install369 (TX polarity + FIB punt).
  Kept for the record: CPU frames entered the pipeline and never left
  port 20, even in et1's VLAN. The cabling, the EOS EPL16 writes, the SerDes TX
  config, ESCHED DRR/IFG, SAF, LBS, the L2AR flags CAM and the FFU BST are
  ruled out.
- **Nothing is forwarded in hardware.** Every frame so far ends at the CPU.
- **Ports 3–52** have no per-port config at all; the glort, VLAN and dmask
  values are written for two ports by hand.

### Retiring the replay (install377-380)

Blocks are taken out of the playback one generator at a time (`replay.c`): a
generator owns whole registers once, run against an empty register file, it
writes every address the capture writes there with the same value. The
playback then skips those registers and our code writes them afterwards.
`/mnt/flash/replay-full` puts the capture back in charge for an A/B boot.

| Build | Generators | Captured writes skipped | On hardware |
|---|---|---|---|
| install377 | saf, lbs, cmrest, cmwm, parser fields | 77,332 | 8,539 owned words equal to a full-replay boot |
| install378 | + vidtab (VLAN tables), tables (ERL, TXMP WM, own hash tables) | 132,625 | 35,603 equal |
| install379 | + fib (CPU receive next hop, IPv4 BST cleared) | 140,971 | FIB built from nothing |
| install380 | + porttab (14 per-port tables) | 150,841 | 37,124 equal |
| install382 | + ucode: **our own parser program** (PARSER_CAM/RAM, INIT_STATE) | 168,873 | not compared by value -- a different program, checked by what it parses (below) |
| install383 | + inert: CRM tables, mirroring, EACL_CAM1, interrupt masks, L2AR precedence set 7 | 173,622 | every address equal but set 7 (inert templates there; equal decisions in an L2AR simulator) |
| install385 | + mod: **our own egress modify program** (MOD_CAM, COMMAND, VALUE RAM), router MAC from the chip | 177,829 | not compared by value -- frame for frame in a simulator over 8,368 keys (equal but the PTP edit, [pipeline.md](pipeline.md#ours-datapathfm6000modc)); routed v4/v6 bytes checked on the wire; pipeline suite ok |
| install386 | + tables: hash key/L3 profiles, FC_MRL_MGMT_CYCLES; inert: statistics action resolution (nothing reads the counters) | 179,093 | hash/MRL every word equal; statistics deliberately inert |
| install387 | + dmask: **GLORT map and L2 filtering** (GLORT_CAM/RAM, L2F profiles and tables) from the port map | 237,316 | GLORT map, profiles, destination and flood masks equal; spanning-tree and source-port masks hold every front port (the capture's held et1/et2 only); et3 receives and floods into a VLAN |
| install388 | SVI transmit to flood GLORT 0xfffe (was GLORT 1, et1 alone) | 237,316 | et3 in VLAN 200 with an SVI: 7150S <-> 7050SX2 ping both ways |
| install389 | + mapper: **classification tables** (DMAC/SMAC/EtherType/protocol/address/L4/QoS classes, VID profiles); the router MAC from the board (/run/nosaic/base_mac + 1), no longer from the capture | 237,930 | every word equal but VLAN 1006 (runtime) and an ID-0 placeholder entry; image no longer carries this chassis's MAC |

Each with pings, OSPF/OSPFv3 Full and IPv4/IPv6 transit through the ASIC.
install382, measured: 0% loss over 50 pings on et1 and et2, OSPF and OSPFv3
Full on et1 (the AS5610 runs no OSPF on swp7), a remote router and IPv6
answering, IPv4 and IPv6 transit through the ASIC 5/5 each, both ports learning
in VLAN 100, FATAL_COUNT unchanged at 1. The parser program (`ucode.c`) was
first run offline beside the capture's, frame by frame -- see
[hardware.md](hardware.md#where-it-lives-and-what-ours-parses).

What is left is one coupled system, not a list of blocks: L2AR sets 0-6 key
on conventions written elsewhere -- mapper DMAC/SMAC classes, ALU commands,
L2 filter states, the tags the MAC table is written with, the flags CAM's
reading of each set's FLAGS_TAG, the GLORT plan (front ports 0x00-0x7f, CPU
and receive GLORTs at 0xe000/0xff00, multicast ranges from 0x3000). The next
step is NOSaic choosing those conventions and generating mapper, L3AR, L2AR,
flags CAM, GLORT map and MAC-table handling together, checked in the
simulators under `tools/` ([hardware.md](hardware.md#l2-action-resolution-how-a-rule-reaches-its-actions)).

About 20,000 captured addresses remain: L2AR
(~15k) and L3AR (~4k) policy, MOD's rewrite programs (~4k), the address
classes and GLORT map those policies key on, ESCHED, and the cold boot.

### ⚠ The bring-up is a replay, and that breaks this board's rule

The boot that works plays about 300,000 EOS-trace entries at the chip
(`player_eos.h`, `player2_eos.h`, `player3_eos.h`, `epl_eos.h`, `ring_eos.h`,
`bist_eos.h`, `crm_eos.h`). That is exactly the **register replay** ruled out at
the top of this file. It is acceptable as an oracle-driven stepping stone, not
as the result: these headers are gitignored, so the committed `main.c` does not
build anywhere they have not been regenerated, and nothing here can go to `main`
until they are replaced by code that knows what it writes.

Two traps that wasted time, so nobody repeats them:

- `SWEEPER_CFG_4 = 0x2000` written after DMA init **stalls the pipeline**. Table
  reads return 0, then kill the chip, and writes wedge after a few dozen. Most
  earlier "touching X kills the chip" results were this.
- Multi-word table entries **commit on their last word** through a shared
  staging register. Always write every word in order, or the entry picks up
  whatever was staged last.

## STATUS — 2026-09-28 (superseded)

Read this before the checklist below, which has grown organically and whose
milestone headings no longer track reality (M1 is marked done and still carries
open sub-items that were superseded rather than ticked).

### Working, verified on hardware

- **The box runs NOSaic.** Installed on flash, RAM-boot via Aboot, ssh, `nosd`
  supervised by s6. Recovery is a `release-asic` pulse plus a `nosd` restart.
- **The chip is reachable cold**, over the SCD's BAR1 local bus, without PCIe.
- **Table 4-1 runs end to end.** `BOOT_CTRL` ends at `0x313`, bit for bit what
  a forwarding EOS chip reads; `SOFT_RESET` at 0.
- **Self-resets are visible and mostly gone.** `FATAL_COUNT` diagnostics; the
  boot went from 8 self-resets to 3 by stopping the scan engine first, and
  step 5 now actually takes effect instead of being reset out from under itself.
- **114 of 129 memories initialise**, in hardware via the CRM, with zero
  self-resets.
- **The BIST controllers are configured** — 34 writes the vendor does and this
  port never did.
- **The register map is recovered and validated**: 703 names and addresses,
  ten for ten against everything measured independently.
- **Board-level pieces**: port map, cage presence and EEPROM for 52 cages, SFP
  laser enable, thermal sensors, the SCD register map.
- ~~**The SPICO question is settled** — fibre needs no Intel firmware.~~
  **Not on this boot sequence** (2026-12-01): nosd loads the SPICO firmware
  from the EOS image on the flash, and without it the SerDes PLL did not lock
  (nine installs; `main.c`, before `fm_spico_load`). See [status.md](status.md#not-nosaics-yet).
- **Datapath blocks written and checked against a forwarding chip**: parser
  (303/304), loopback suppression (55/55), CM restore (701/701), watermarks,
  store-and-forward, egress scheduler config, and a ring init now byte-faithful
  to the vendor's.

### Not working

- **The segment scheduler ring does not circulate.** Programmed correctly,
  validated by the vendor's own method, never advances.
- **Fifteen egress-path memories reject even a hardware CRM walk** — the MOD
  block, both MCAST tables, both POLICER_STATE banks, `CM_QUEUE_STATE_INIT`
  and `ESCHED_DRR_DC_INIT`.
- **The ESCHED block is unreadable**; touching it resets the chip.
- **No port receives.** The RX lane never locks. This is a *separate* problem
  from the scheduler and has its own history.
- **Nothing forwards.**

### The one thing that would unblock the most

The MRL scan program's payload. It shifts 5800 words into the bank scan chain
before step 5, this port cannot reproduce it, and the fifteen unreachable
memories — one of which is the egress scheduler's own initialiser — are the
obvious downstream effect. See
[hardware.md](hardware.md#the-unified-hypothesis-the-bank-scan-chain-is-what-we-are-missing).

Either that payload is derivable — 185 non-zero words, a five-bit field at bit
15, four clusters of period 25, two being rotations — or this board does not
boot on redistributable software. That is the question worth the next session.

## M0 — the box boots NOSaic

- [x] **flash space.** 511 MB free as of 2026-09-22, up from 59 MB: twenty-five
      old EdgeNOS builds removed. EOS stays. About 530 MB more is reclaimable
      from RE traces if two slots will not fit. See
      [hardware.md](hardware.md#flash-space)
- [x] **the image builds.** Minimal x86_64, 2026-09-23: rootfs 43.4 MiB, kernel
      13.6 MiB, installable SWI 14.8 MiB, RAM-boot SWI 58 MiB. `nosd-fm6000` is
      in it, so `asic: fm6000` resolves to its provider
- [x] **a RAM-bootable SWI exists.** The aboot backend had no `Netboot`, so
      `--ram-boot` produced a kernel and an initramfs and nothing Aboot could be
      pointed at. It does now, and the bundle ships a README
- [x] **a NOSaic kernel boots on this chassis** — RAM-booted 2026-09-23 to a
      `nosaic login:` prompt. See
      [hardware.md](hardware.md#nosaic-booted-on-this-switch-2026-09-23)
- [x] **`config/network.conf` added** so it comes up with its management address
      and real MAC. (An earlier note claimed the image could not be logged into;
      that was wrong — `root` is locked by design, the account is `admin`, no
      password, console only)
- [x] **`nosd` no longer restart-storms** — it waits up to 30s for the chip
      (`--wait`) then exits non-zero, keeping the A/B semantics
- [x] **`boot0` dry-run bug fixed** — the `ma1` cycle ran before the `testonly`
      exit, so a dry run left the interface down and broke the next netboot
- [x] **installed on flash and boots NOSaic by default, 2026-09-25.**
      `/mnt/flash/NOSaic.swi` with `boot-config` → `SWI=flash:/NOSaic.swi`. The
      EOS image stays (436 MB, 450 MB still free) and reverting is one line —
      `boot-config.eos` next to it holds the original. NOSaic can mount
      `/dev/sda1` itself, so it updates its own flash image and the vendor OS
      is no longer needed for anything.
- [x] **network login works** — `config/authorized_keys` installed. ⚠ The keys
      land on **root**, not the login account: dropbear refuses any account
      whose password field is blank before it looks at a key, and `admin` has
      none. So `ssh root@`, not `ssh admin@`.
- [x] **the SSH host key persists across reboots** — shipped and verified on
      hardware 2026-09-27. The rootfs is a read-only squashfs and this board
      always RAM-boots, so dropbear regenerated into tmpfs every boot and
      every connection tripped `REMOTE HOST IDENTIFICATION HAS CHANGED` —
      harmless in a lab and wrong in a product, because it trains operators
      to ignore the one warning that matters.
      There is no data partition to put it on (`/dev/sda2` has no
      filesystem), so it lives on the flash the bootloader already uses. The
      initramfs restores it before `switch_root` — it has to be there, since
      dropbear's `-R` generates a key the moment it starts and anything
      restoring afterwards is racing it — and a oneshot after dropbear stores
      the first generated key, to the device the initramfs recorded in
      `/etc/nosaic/flash-device`.
      Verified by two PDU power cycles: after the first the live key's md5
      matched the copy stored on flash, and after the second `ssh
      -o StrictHostKeyChecking=yes` connected against the unchanged
      `known_hosts` entry.
- [ ] ~~`config/authorized_keys` for network login~~ — gitignored and per-operator,
      so created on the machine that builds, not committed
- [x] **`boot_mib` / `slot_mib` / `data_mib` set from a measured image** —
      64/128/128. A slot's content is 57 MiB (kernel 13.6 + rootfs 43.4), and
      the layout fits 511 MB free with room to double. The defaults would have
      given a 96 MiB slot, which is 39 MiB of headroom on this image.
- [ ] **the management NIC does not come up yet.** `tg3: No PHY devices` — the
      BCM50610 never answers on MDIO. Two causes found and both fixed in the
      tree, neither yet confirmed on hardware: `CONFIG_BROADCOM_PHY` was missing
      from the x86_64 kernel fragment, and the kernel disables the PHY's
      internal RGMII delays for the only interface mode tg3 accepts. See
      `recipes/linux/patches/0003-...` and
      [hardware.md](hardware.md#0-the-management-nic-does-not-come-up)
- [ ] `eth0` comes up with the board's real MAC, read from prefdl rather than
      configured — `MacAddrBase 44:4c:a8:31:5d:aa` on this chassis, and the
      prefdl parser is shared work with the 7050SX2, which has the same gap
- [ ] choose the reserved DMA region and prove the kernel survives it — the
      address depends on where this board's ~3978 MB ends
- [x] **recovery without the PDU is demonstrated** — the SCD watchdog
      power-cycles the board. Armed for 60 s from a RAM-booted NOSaic and left
      unpetted, it brought the box back on EOS, pingable 110 s later. Arm it
      before touching the chip.
- [ ] **find out whether this board can reboot.** EOS kexecs and does not trust
      the hardware reset; every reset path tried from a bare kernel has hung.
      Until this is answered, A/B upgrade on this board is a claim with nothing
      under it.

## M1 — the ASIC is reachable  ✅ DONE 2026-09-25

**This milestone was named wrong and that is why it took so long.** It was
"the ASIC is on the bus", and the ASIC never needs to be on the PCI bus to be
reachable. The FM6000's registers are mapped into the **SCD's BAR1**, a
PCI-to-LocalBus window that is live from power-on. See the section at the top
of [hardware.md](hardware.md).

- [x] **register access on a cold board, with the FM6000 absent from `lspci`** —
      `PIN_STRAP` reads `0x00000208` through SCD BAR1, matching what a
      forwarding chip reads. Four registers cross-checked warm against PCIe and
      all four agree exactly.
- [x] **the access sequence is a reset PULSE** — assert `0x106` to the SCD's
      `resetSet` (`BAR0+0x4000`), then clear `0x106` to `resetClear` (`+0x4010`).
      Resets merely left clear from boot give a silent chip that reads `0`
      everywhere. This is what made the earlier release experiments look like
      failures.
- [x] **the datapath can use it** — `fm_open_lbus()` in `datapath/fm6000/pci.c`,
      `fm6000-probe --lbus`.
- [x] **the hazard is measured, not just guarded in the abstract** — reading any
      of the EPL block (`0x0e3000`–`0x0e4fff`) before init takes the chip off
      the local bus; `fm_hazard()` refuses it. A dead chip reads `0x00000000`
      here, **not** `0xffffffff`.
- [x] **the release pulses** — `switch_reset_always_pulse: true`. It used to
      take a shortcut when nothing read held, so on this board the release was
      a no-op that reported success. Verified on hardware: the trace reads
      `0x106 → 0x104 → 0x100 → 0x000`, and the chip answers afterwards.
- [x] **the release no longer waits for PCIe** — `switch_pcie_after_config:
      true`. It waited for an endpoint that cannot appear until the datapath
      has configured the chip, timed out after a perfectly successful release,
      and reported a working board as broken. `release-asic` now exits 0 and
      says what actually happened.
- [ ] **PCIe enumeration is an M4/M5 question.** The chip is expected to appear
      on the bus only after it has been configured — that is what the vendor
      agent does, switching from `localBusHam` to `pciHam` at the end of
      bring-up. Nothing needs it before then, because packet DMA is the only
      thing that uses it.

### What the vendor agent tells us about the bring-up to come

From `/var/log/agents/FocalPointV2-3350`, for M3/M4. **live**

- `Ring mode set to 5 (52 ports, 64 tokens, 4 locked, 4 slow, 1 sync)`
- `Using microcode init func fm6000UcLibraryInit` — the parser microcode is
  loaded from a library, which is the thing we generate ourselves.
- `Chip version is B2 ( 64 ports )`
- `SERDES lanes are ready in 13836 usec. PollCnt 109. PCI_IP = 0x20` — SerDes
  readiness is polled, takes ~14 ms, and `PCI_IP` is read *after* it.
- a 64-entry `SSCHED_INIT_TOKEN` scheduler table, `RX=`/`TX=` per token.
- the full physical→logical port map, now in
  [hardware.md](hardware.md#the-port-map-recovered-from-the-vendor-agent).

### The original M1 investigation, superseded

Kept because its measurements stand even though its conclusion does not: the
SCD register map, the reset bit names, the SMBus map and the device
identifications all came out of it and are all still correct.


- [x] **the SCD reset block is mapped and works** — measured from Aboot
      2026-09-23. Cold it reads `0x106` (bits 1, 2, 8 held); the clear port at
      `0x4010` drove it to `0x000` in three writes. Unimplemented bits read as
      **zero** here, the opposite of the 7050SX2
- [ ] **find out what else NorCal init does.** With every reset bit cleared the
      FM6000 still does not enumerate, and a bridge rescan does not find it
      either. Leading hypothesis is the **ASIC core rails** — prefdl carries
      `AltaVdd 1.01` / `AltaVdds 1.0`, the regulator is presumably on the SCD
      SMBus, and the sibling board's notes already say prefdl gates this.
      **This is the M1 blocker and it blocks everything after it**
- [x] cold-vs-warm SCD diff taken 2026-09-23 — it ruled the reset block **out**:
      warm reads `0x000`, the exact state we produced by hand. Note an SMBus
      write to a regulator would leave no trace in a register diff at all
- [x] **the four devices are mapped** — `saguaro` is the SCD; `prickle` (v42)
      and `quill` (v85) are read through SCD `0x160`/`0x170`; **`thorn` (v34) is
      an Altera EPM240 CPLD on the host southbridge SMBus at `/sb/1` addr
      `0x23`**. See
      [hardware.md](hardware.md#the-four-devices-and-where-each-one-lives)
- [x] **`thorn` read cold versus warm, 2026-09-24** — and exactly one register
      differs: **reg 5 is `0x01` cold and `0xa1` warm**, bits 7 and 5. Same
      static binary both sides. See
      [hardware.md](hardware.md#thorn-register-5-cold-versus-warm)
- [x] the whole 256-register file read warm: only regs 1, 5 and 6 are non-zero,
      so reg 5 is the only candidate and there is nothing better hiding
- [x] `spike/thorn-read.c` has a guarded write path — `-w` requires `-b`, says
      what it will write, and reads back
- [x] **the thorn write is no longer the plan.** The vendor's board module
      shows `Thorn`'s methods are `isPowerPhaseFault`, `clearPowerPhaseFault`
      and `clockSelectStatus` — reg 5's bits are **status**, and writing them
      would almost certainly have done nothing
- [x] **found where the power devices are**: not on the host SMBus at all, but
      behind the SCD's accelerators — **CHL8228G (`ir`) at `/scd/1/1/0x70`** and
      **UCD90160 (`dpm`) at `/scd/0/1/0x4e`**, exactly where the board module
      said. The regulator's first 48 registers are captured warm in
      [hardware.md](hardware.md#where-the-two-power-devices-actually-sit)
- [ ] **SCD SMBus access for this board in `internal/platformhal`**, using the
      existing GPL-2.0 `scdsmbus` package. ⚠ Do **not** reimplement the
      accelerator protocol in a C spike: that directory is Apache-2.0 and a
      hand-written port is the same derivative work in another language
- [x] **CHL8228G read cold and diffed: all 48 registers identical to warm.**
      The regulator is configured on a cold board already, so programming it is
      not the missing step and the rails hypothesis is disproven. See
      [hardware.md](hardware.md#the-regulator-is-identical-cold-and-warm--the-rails-hypothesis-is-wrong)
- [ ] read the **UCD90160** (`/scd/0/1/0x4e`) cold — not yet done, the thermal
      restart storm ate the output
- [x] **the reset bits are named and we had them right**: `alta`=1, `sol`=2,
      `rpt`=8, and a cold `0x4000` reads `0x106` — exactly those three. The
      reset release was correct; the gap is upstream of it
- [x] **the board's whole SCD register map is recovered** — see
      [hardware.md](hardware.md#the-scd-register-map-for-this-board). It names
      the `0x3400`, `0x3800` and `0x5000` deltas from the earlier diff, and
      gives `portStatusControl[1..52]` at `0x5010` stride `0x10`
- [x] **the five steps before the reset are not it**, and `DosBoard` is the
      *diagnostic* tree rather than the boot path. `Saguaro.initialize()` is
      accelerator setup; `Ucd90160.initialize()` clears faults
- [x] **the `0x70` device is identified: it is the Si5338**, confirmed by its
      own `i2cAddress` register at `0x1b` reading `0x70`. So the "regulator
      identical cold and warm" result was the *clock*, and the CHL8228G has
      never been read
- [x] **Si5338 `0x30`–`0x70` read cold and warm: all 65 identical.** The
      multisynth programming is the same on a cold board, so the clock comes up
      configured
- [x] **Si5338 `0xda`–`0xf6` and `0xff` read cold: identical to warm**,
      `outputDrive` at `0xe6` included (`0x00` both). **The clock hypothesis is
      closed** — every register on it is the same cold as warm
- [x] **found the CHL8228G at `/scd/0/3/0x70`** — the board class carries the
      whole SMBus map as `accel.bus` (`ir 0.3`, `dpm 0.5`, `osc 1.1`, …), and
      `osc 1.1` matches where the Si5338 was found, which confirms the map.
      Earlier scans missed it because they probed register 0, and on a PMBus
      part command `0x00` is `PAGE` and does not answer a read
- [x] **the rails are already on cold.** `OPERATION` = `0x88` (enable bit set)
      cold *and* warm, and `READ_IOUT` is non-zero cold — the regulator is
      delivering current before anything NOSaic does. **The power hypothesis is
      closed.**
- [x] **the root port sees no device and no link cold.** `LnkSta = 0x1100`
      (DLActive clear, speed 0) and `SltSta = 0x0000` (PresDet clear) against
      `5GT/s x4 DLActive+ PresDet+` warm. The host side is fine; the FM6000 is
      not driving its PCIe receivers. See
      [hardware.md](hardware.md#the-root-port-sees-nothing-no-link-no-presence)
- [x] **the chip's PCIe comes up from an SPI boot ROM, and only from there.**
      Datasheet §7.2: the PCIe pairs are held inactive until initialised "via
      an external ROM". `PIN_STRAP = 0x208` with `bootMode[2:0]` at bits 9..7
      (per the vendor's register header, which also confirms `PIN_STRAP_STAT`
      is `MGMT2+0x021` = `0x1c021`) gives **`BOOT_MODE = 0x4` — boot from SPI
      serial ROM**. The host cannot substitute for this: it would need PCIe to
      do it
- [x] **the link stays dead after a real release** — `asic-release` runs
      through our own SCD driver every boot, and reading the root port after it
      still gives `LnkSta = 0x1100`, DLActive clear. Measured, not inferred
- [x] **the SCD's SPI block is not an arbiter.** `0x7900` is a plain master
      FIFO — `spicmd`/`spiread`/`spictrl`, no owner or mux field — and the
      FM6000 has its own SPI pins (`GPIO[3..6]`), so its boot flash is its own
- [x] **`thorn.initialize()` writes nothing to hardware** — it sets a software
      `operatingMode` field. Dead end, recorded so it is not walked twice
- [x] **the EOS timeline is measured**: scd loads at t=34, `scd_finish_init` at
      t=156 (interrupt/UIO plumbing, no reset write — the GPL source is
      readable), and the FM6000 appears at t=173 **by rescan**. So the release
      is done by **EOS userspace after the SCD driver is fully initialised** —
      not by the driver and not by `NorCalInit`
- [x] **it is a reset PULSE, not a release.** `dmesg` shows `pcielw` logging a
      link **down** and then a link **up** 104 ms apart at t=173, immediately
      before the chip is enumerated. On a port with nothing attached there is
      no link to lose, so that is the endpoint being taken down and brought
      back. This port has only ever cleared the reset bits; the vendor's
      diagnostics assert *then* clear, which was read as ceremony
- [x] **the pulse is ruled out.** With the bits corrected to `[1, 2, 8]` the
      driver asserts all three and releases them in order; `0xe1004000` then
      reads `0x00000000` on a cold board and the chip still does not appear.
      No link event is logged at all, where EOS logs a down and an up
- [ ] **instrument EOS's own boot.** Our sequence produces no link transition;
      EOS produces one at t=173. `spike/scd-dump.c` is already on the switch's
      flash, so a script started early under EOS that polls `0x4000` and the
      root port's `LnkSta` into a file on flash would catch the transition and
      what precedes it. That is the one event nothing so far has been able to
      see, and guessing at it has now cost four hypotheses
- [x] `CONFIG_HOTPLUG_PCI_PCIE` enabled, so a chip whose link comes up is
      enumerated without a manual rescan — which is what `pcielw` does for the
      vendor
- [ ] **so either the straps never latched, or `CHIP_RESET_N` is not the SCD's
      `alta` bit.** Those are the two remaining explanations and they are
      distinguishable: find what drives `CHIP_RESET_N` on this board — `thorn`
      is the obvious suspect, being the power sequencer with a
      `clockSelectStatus` already
- [ ] **find out what owns the SPI flash.** The SCD has its own SPI block at
      BAR0 `0x7900`. If the boot flash is shared between it and the FM6000 —
      the ordinary way to build this, so the host can reprogram it — then
      something arbitrates, and on a cold board the default owner may not be
      the chip. That would explain every measurement so far
- [ ] **check whether `CHIP_RESET_N` is the SCD's `alta` bit at all.** The
      straps are latched when it de-asserts, and a chip whose straps were never
      latched has no boot mode
- [ ] **the question is now the chip's own boot sequence, not the board's.**
      `SOFT_RESET` holds the FM6000's PCIe block at reset by default, and
      Table 4-1 step 11 says the BOOT ROM sets up the PCIe SerDes and releases
      it — inside the chip, before a host can help. Look at: the `BOOT_MODE`
      straps (`PIN_STRAP` read `0x208` warm), the serial EEPROM the boot
      controller reads and whether this board has one, and what `CHIP_RESET_N`
      is actually wired to versus the SCD's `alta` bit
- [ ] **the PCIe link itself is the remaining place to look.** Powered, clocked
      and out of reset, and still not on the bus, means the link is not
      training. Look at the RS780 root port `00:04.0` — its link status cold
      versus warm — and at datasheet Table 4-1 step 11, *"If PCIe is used, BOOT
      ROM must setup PCIe SerDes and take PCIe out of reset"*, which is a step
      inside the chip that nothing on this board has been shown to perform
- [ ] **step back.** Everything compared so far — reset block, clock, thorn —
      is identical cold and warm. "A device needs programming" predicts a
      difference and there is none. Next candidates, in order: find the
      CHL8228G (still unmeasured); look for something a register diff cannot
      see (a pulse, a GPIO, a strap); and examine the **RS780 root port at
      `00:04.0`**, which has never been looked at and which a chip needs in
      order to train even when it is powered, clocked and released
- [ ] **find the CHL8228G.** It is not at `0x70` on any accelerator/bus scanned
      so far, and its other address `0x30` answered nowhere either
- [ ] **the Si5338 clock generator.** The production path (`NorCalInit`, which
      is what `/etc/rc.d/init.d/NorCal` runs) programs a Silicon Labs Si5338 —
      "Programming clock for sid", with a `/mnt/flash/skipClockProgram` escape.
      An ASIC with no reference clock will not train a PCIe link whatever its
      resets say, which is this board's exact symptom. **Strongest remaining
      candidate**
- [ ] **find what actually releases the ASIC reset under EOS** — it is not in
      `NorCalInit` at all. Likely the vendor's `scd` kernel driver on probe, or
      the platform agent. Separate question from what makes the chip ready
- [ ] **`thermal` restart-storms** now that `platform_hal` is declared, because
      the board has no `smbus:` sensor map. Same fix as `nosd`: back off rather
      than spin. Do **not** fix it by inventing a sensor map A 240-element MAX II CPLD on the CPU's
      own i2c bus is the part and the placement of a power sequencer, and the
      best candidate for what holds the Alta unpowered. Reachable with
      `i2c-piix4` on the SB700 — no vendor path needed. Do it from our own image
      or Aboot: under a running EOS the read returns "Smbus transaction failed"
- [ ] SCD support for *this* board in `internal/platformhal/scd`, once the above
      is known: same FPGA family as the sibling Arista boards, different layout
- [ ] then release the FM6000 and have `02:00.0` enumerate
- [x] map BAR0 (`0xe2000000`, 32 MB) and read something that identifies the
      chip — `fm6000-probe` does, over sysfs `resource0`, needing no
      `iomem=relaxed`
- [ ] **find the addresses `boot.c` is missing**: `PLL_STATUS`, `SOFT_RESET`,
      `BOOT_STATUS`, and `BOOT_CTRL`'s field layout. The cold-boot sequence
      stops at step 6 naming exactly these, and each one deleted from that list
      is a step that starts working
- [ ] **set the Alta core rails from prefdl** — `AltaVdd 1.01`, `AltaVdds 1.0`
      on this board, per-board data rather than a constant
- [ ] find out what the SCD's second BAR (16 MB at `0xe0000000`) is for

## Shipping: what a cold board does with no operator

**As of 2026-09-25 the image brings the ASIC up by itself.** Verified by
booting it and touching nothing:

```
nosd-fm6000: looking for the chip, up to 30s
nosd-fm6000: reaching the chip over the SCD's local bus at 0000:04:00.0
nosd-fm6000: Intel FM6000 via SCD 0000:04:00.0 BAR1, 16 MB window
nosd-fm6000: cold chip -- running the documented boot sequence
   1   ok   chip out of reset and on the bus
   ...
   8   ok   BOOT 3: initialize all scheduler freelists
```

Three things had to change for that, and each was a way the old arrangement
could not have shipped:

- **the daemon looked for the chip on PCIe only.** It waited 30 s for an
  `8086:155b` that does not appear until the chip is configured, then exited
  non-zero. `fm_open_auto()` tries PCIe and falls back to the SCD's local bus.
- **the cold boot was opt-in.** Nothing else runs Table 4-1 — the platform HAL
  releases the reset and stops, because what to do with a released chip is the
  datapath's business — so the image booted to a prompt with a dead ASIC and
  nothing saying why. It now runs by default; `--no-boot` holds a chip cold.
- **it had to become safe to repeat.** `restart: always` means a restart would
  have put a forwarding chip back through the sequence.
  `fm_boot_already_done()` tests the end state rather than remembering
  anything, so it is right after a crash and right for a chip somebody else
  booted.

⚠ **The image is netboot-only in practice.** Nothing has been installed to this
unit's flash, because it is the lab's OSPF router and its EOS is the only way
back. `boot_mib`/`slot_mib`/`data_mib` are now measured, so the install path is
described; it has not been exercised.

What the switch honestly reports once up:

```
driver fm6000   ports 0 max   vlans false   l3 false   acl no   ecmp no
```

That is accurate and it is the gap: the chip boots, and nothing forwards yet.

## Platform parity with the other boards — mostly done

Features that do not need the ASIC, measured and working 2026-09-25:

- [x] **transceivers** — all 52 cages, presence and full SFF-8472 DOM.
      `nosaic platform transceivers` and `platform xcvr N`.
- [x] **temperature** — `board` 29 °C and `remote` 26 °C through
      `platform status`.
- [x] **PSU presence** — both supplies, free from the SCD driver.
- [x] **resets and watchdog** — released state reported; watchdog arms and
      recovers the box.
- [ ] **fans** — the controller is not on `0x58`–`0x68` of accelerators 0 or 1.
      Until it is found no cooling loop runs, which is now enforced by
      `wantsThermalService()` rather than left to chance.
- [x] **the PREFDL format is known** — TLV, `0x03` SKU, `0x05` MAC, `0x0d`
      PCA, `0x0e` SerialNumber, CRC32, V2/V3. From Arista's own open driver.
- [x] **PSU inventory is available** — both supplies' FRU EEPROMs found and
      read: Emerson DS460S at accel 0 bus 4 and accel 1 bus 0, with serials.
- [x] **✅ the PREFDL is located: host i2c-1 address `0x52`**, plain SMBus byte
      reads, ASCII TLV (2-hex code, 4-hex length, value) with Arista's field
      codes. Verified by the MAC matching the one hardcoded in
      `config/network.conf`. Found by loop-mounting the EOS SWI's squashfs off
      our own flash — it is Stored uncompressed — and reading
      `GenprefdlPlugin/Raven.py`, which names `idseeprom --device=1.0x52`.
      Also carries SKU `DCS-7150S-52-CL`, SID `SantaRosa`, HwRev, serial, and
      ⚠ the **Alta core rail voltages** in a board-specific code `09`.
- [x] **the prefdl reader is written and the board identifies itself.**
      `platform status` now reports `DCS-7150S-52-CL serial JPE17060680 rev
      12.04 sid SantaRosa`, read off the chassis. `internal/platformhal/prefdl`
      decodes; the SCD HAL reads it from `platform_hal.prefdl` board data.
      ⚠ It uses **SMBus** reads, not the `I2C_RDWR` the as4610 helper uses —
      the PIIX4 controller does not implement raw i2c transfers, so that
      helper could not be shared however much it looks like it should be.
- [x] **the hardcoded MAC is gone; the image is chassis-independent.**
      `config/network.conf` says `mac board`, the apply script asks
      `nosaic platform mac`, and that reads the prefdl. Verified on a fresh
      boot: tg3 probes with a random `fa:d8:a4:8c:00:3a` and the interface
      ends up with `44:4c:a8:31:5d:aa` off the EEPROM.
      ⚠ A failed lookup logs loudly and **continues** with the driver's
      address rather than refusing to configure the interface — losing the
      management network is worse than a wrong MAC on a box whose datapath is
      down.
- [ ] **the sibling 7050SX2 still carries the literal-MAC stopgap.** The fix
      is now available to it: state `platform_hal.prefdl` and change the
      config to `mac board`. Its EEPROM's location has not been found.
- [ ] ~~the board PREFDL is not located~~ — it is a shipping defect
      rather than a tidiness one.** `config/network.conf` states this
      chassis's MAC, so the image is chassis-specific: flash it on a second
      7150S-52 and two boxes claim one address.
      Ruled out: the flash filesystem (searched by name and by byte-searching
      every file for the MAC), the kernel cmdline, `/sys/firmware`, SCD SMBus
      `0x50` on accelerators 0–11 and `0x51`–`0x57` on 0–2, and all five host
      i2c buses — i2c-0 `0x50`/`0x51` are DDR3 SPD, i2c-2 `0x4c` is a temp
      sensor, i2c-1 `0x23` is thorn.
      Next: the SCD's **SPI** (Arista ships an `scd-spi.c`), or extract
      `DosBoard` from the EOS SWI on our own flash and read where the vendor
      gets it — neither needs an EOS boot.
- [x] **the `eth0 -> Management1` map is not needed.** It is an EOS/SONiC
      display-name convention; NOSaic names the interface `eth0` directly and
      has no renaming layer. The management port is fully working.
- [ ] **board identity / prefdl** — `platform status` still says the SEEPROM is
      not located. Two non-transceiver `0x50` responders were found at accel 0
      bus 4 and accel 1 bus 0; read them. This also removes the hand-written
      MAC in `config/network.conf`.
- [ ] **status lamps** — the SCD LED registers are mapped
      (`0x6050`/`0x6060`/`0x6090`, `portLinkLed` at `0x60d0` stride `0x10`) but
      no `statusleds.conf` is generated for this board.

- [ ] **port LEDs / light show (2026-10-17)** — built, not yet run on
      hardware (no console/mgmt access this session; owner is wiring this
      board into the lab network). For a synchronized light-show video
      across this board and the Nexus 3172TQ stacked above it, not a board
      feature.

      `platform_hal.port_leds` in board.yml now declares the addresses
      (`0x60d0` + `0x10*(port-1)`, 52 ports — same block as the status-lamp
      note above). `internal/platformhal/scd/portled.go` adds
      `SetPortLED`/`SetPortLEDRaw`, and `internal/ledshow` is a new,
      hardware-free, pure-function-of-time pattern engine (chase, cylon,
      rain, life, pulse) — pure so that this board and the Nexus can each
      render the identical frame from nothing but a shared `--epoch` and
      their own (NTP-synced) clocks, no realtime link needed once a show
      starts. `nosaic platform ledshow run <pattern> --epoch <unix>` drives
      it; all of the above is unit-tested without hardware and `make check`
      passes.

      ⚠ **Exactly the same trap as the status lamps, and handled the same
      way: the ADDRESS is stated here, the COLOUR WORD IS NOT.** The sibling
      7050SX2/7050TX-64 use bit28=green/bit27=amber on the same SCD family,
      and it is tempting to assume it carries over — don't. `nosaic platform
      ledshow probe <port> <word>` writes one candidate word to one port and
      nothing else, for finding out by looking at the panel, the same
      discipline as `mkstatusleds.sh`. The confirmed words go in
      `/etc/nosaic/portleds.conf`; `SetPortLED` refuses until that file
      exists rather than writing a plausible-looking guess.

      Also worth knowing before combining with the Nexus: previewed (not on
      hardware) at this board's native 1-row-of-52 shape, chase/cylon/pulse
      look right but rain and life are visually weak on a single row — they
      want the Nexus's rows in the canvas too.

## M2 — the chip survives being talked to

This is where the board is actually hard. An access to an uninitialised bank
memory raises an uncorrectable ECC error, the chip escalates it to fatal, and the
endpoint leaves the PCIe bus — everything reads `0xffffffff` and the host sees a
hang rather than an error.

- [x] **a way to detect off-bus immediately and say so** — done:
      `datapath/fm6000/pci.c` confirms an all-ones read against PCI config
      space, latches, and refuses everything afterwards; `nosd-fm6000` reports
      the transition once, loudly; `fm6000-probe` names the exact word that did
      it
- [ ] the cold MGMT dump, diffed against the warm fingerprint in
      [hardware.md](hardware.md) — needs the chip on the bus first, so it is
      blocked behind M1
- [ ] **run the documented boot sequence in the documented order** (331496-002
      Table 4-1, reproduced in [hardware.md](hardware.md#the-documented-boot-sequence)):
      scan chain → PLL → modules out of reset → FFU slice numbers → **bank
      memory repair** → freelists. Steps 8–10 are `BOOT_CTRL:Command` writes
      polled on `BOOT_STATUS:CommandDone`
- [ ] does that alone make the bank memories safe to touch? This is the
      experiment that decides whether M2 is a day or a month, and it has not
      been run in this order
- [x] **settled, 2026-09-28: both are right, they are different operations.**
      The datasheet's step 5 really is one write. The "per-block scan program"
      the prior investigation saw is the vendor's `fm6000MrlRegisterFix`, a
      separate erratum workaround that runs *after* the boot commands and is
      gated on a chip-revision check — it is not part of Table 4-1 at all. The
      sequence is decoded and implemented in `datapath/fm6000/mrl.c`; see
      [hardware.md](hardware.md#the-scan-chain-and-the-mrl-register-fix)
- [x] **run it with a zero payload, 2026-09-28 — done, and the answer is that
      the payload is what we are missing.** All 6288 shifts retire and the chip
      still answers, and then the *next* `--ssched` takes it off the bus, an
      init that was clean before. Reproduced twice across a cold boot. So the
      sequence does reach what the scheduler depends on, and zeros move it the
      wrong way — step 9 has already installed the real repairs and this looks
      like it overwrites them. `--mrl` now requires `i-mean-it`. See
      [hardware.md](hardware.md#what-running-it-with-zeros-actually-did)
- [x] **and then MRL turned out to be the wrong tree, 2026-09-28.** MRL on
      this chip is the **metering rate limiter** — the policer sweeper — not
      memory repair. The SDK's own names say so (`FC_MRL_SWEEP_CYCLES`,
      `FC_MRL_UNROLL_ITER`, `FC_MRL_RATE_LIMITER`) and so does the datasheet,
      which uses MRL only in §5.13.5. So `fm6000MrlRegisterFix` is a policer
      erratum patch, not a missing boot step, and it is unlikely to be what
      makes a segment scheduler circulate. It is implemented and documented so
      nobody decodes it twice; the lead has moved on
- [x] **the whole register map is recovered and validated, 2026-09-28** — 703
      `FM6000_*` names and word addresses out of a 720-entry table in the SDK.
      Every address this port had established on live hardware appears in it
      and matches, ten for ten. Not committed; regenerate with the snippet in
      [hardware.md](hardware.md#the-register-map-and-how-to-regenerate-it)
- [x] **~~the freelist discrepancy~~ — WITHDRAWN, it was my own misreading.**
      `SSCHED_*_FREELIST_INIT` is a data-push port and `*_INIT_DONE` a write-1
      strobe, not status bits: the SDK's freelist loader writes one entry at a
      time to `0x80fc` then writes 1 to `0x80fd`. Reading them proves nothing,
      so there was never an asymmetry to explain. Same mistake this port made
      with the TXMP tables and with `RX/TX_INIT_TOKEN`
- [x] the BM block **is** populated after Table 4-1, presumably from the
      fusebox: `BM_TXQ_HS_SEGMENTS` `0x3ff7`, `BM_RXQ_PAGES` `0x3fe`,
      `BM_MODEL_INFO` `0x002abff7`. So freelist *geometry* is not the gap.
      `fm6000FreelistPointerInit` is the vendor's production path and writes
      exactly those three; the file-driven loader is a debug path gated on the
      `api.FM6000.debug.freelist` attribute
- [x] **THE CHIP HAS BEEN RESETTING ITSELF, 2026-09-28.** `FATAL_COUNT`
      (`0x8`) counts watchdog self-resets; a CRM access timeout writes
      `FATAL_CODE` and the watchdog puts the management module and core fabric
      back to defaults, then the chip returns on the local bus by itself. So
      every step reported `ok` and left nothing behind. Table 4-1 costs 8
      resets, the ring init cost **315**. See
      [hardware.md](hardware.md#the-chip-has-been-resetting-itself-the-whole-time)
- [x] **the ring init's resets are one write**: word 3 of `SWEEPER_CFG`
      (`0x1c04b`), which arms the manageability reference timers over tables
      that are not initialised. `FM_SSCHED_NO_SWEEPER` / `--ssched nosweep`
      skips it, and the ring init now completes with **zero** self-resets
- [x] **the boot's 8 are all in step 3**, the step-5 scan write, and they
      depend entirely on `SCAN_CONTROL` bit 4 — 0-15 clean, 16-31 eight resets,
      32 of 32. The reset default has bit 4 set
- [ ] **so what does `SCAN_CONTROL` bit 4 mean?** Clearing it makes step 5
      quiet, but a write that resets nothing may simply be a write that does
      nothing. Settle whether step 5 is achieving anything either way before
      calling this fixed
- [ ] **the ring still does not circulate on a stable chip.** This is now a
      clean question for the first time — every previous answer was measured on
      a chip resetting several times a second. Re-run the old dead ends
- [x] **it is not the SSCHED block refusing our writes** — write-then-read
      after boot: `SLOW_PORT` and the visit table hold what is written, and
      `RX/TX_INIT_TOKEN` read back 0 because they are insertion ports
- [x] **`SWEEPER_CFG` word 4 is a second, independent trigger** — an earlier
      note called it harmless, which was measured after word 3 had already
      started the storm. Isolating needs a fresh boot per word
- [x] **`WATCHDOG_CFG` bit 0 holds the chip rather than sparing it** — a
      diagnostic for reading `LAST_FATAL_CODE` cleanly, not a fix. The sweeper
      trigger's code is `0xa6`
- [x] **the CRM is the mechanism, and it works, 2026-09-28.** Table 4-1 step
      12's other option. `datapath/fm6000/crm.c`, packing confirmed against the
      SDK's own encoder. `STATS`, `L2L_MAC_TABLE` and `POLICER_CFG_4K` all fill
      with **zero** self-resets where a software fill of the policer regions
      cost 82. See
      [hardware.md](hardware.md#the-crm-initialises-memory-in-hardware-and-we-were-only-doing-one-region)
- [x] **we were initialising 1 memory region of 128.** The vendor CRM-initialises
      128 named regions before anything else runs; step 12 here does `STATS`
      alone, by hand, and with 0 rather than the `0xffffffff` the vendor uses
- [x] **the full sweep is done: 114 of 129 initialise, 15 do not** — each run
      alone from a fresh boot. All fifteen are egress-path: `MOD_*`, both MCAST
      tables, `POLICER_STATE_*`, `CM_QUEUE_STATE_INIT`, `ESCHED_DRR_DC_INIT`
- [x] **the 114 run as one batch with zero self-resets**, leaving a fully
      initialised, completely stable chip. It does not start the ring, and it
      does not make the sweeper safe -- the policer sweeper walks
      `POLICER_STATE`, which is one of the fifteen
- [ ] ⇒ **THE question now: why do fifteen egress-path memories reject a
      hardware CRM walk when 114 others accept one?** The ring not circulating,
      the sweeper storming, `ESCHED` unreadable and `CM_ESCHED_STATE` at zero
      all hang off this one thing
- [ ] superseded, kept for the record -- three regions fault even under the CRM: `POLICER_STATE_4K`
      `0x138000`, `MCAST_DEST_TABLE` `0x240000`, `MCAST_VLAN_TABLE` `0x260000`.
      The pattern is that config banks initialise and *state* banks do not,
      which points at those blocks needing to be enabled or clocked first
- [ ] **run the full 128-region init, then arm the sweeper.** That is the real
      test of whether this unblocks the scheduler. The region list and each
      one's width are recoverable from the SDK's call sites; do not guess the
      width, a half-written ECC entry faults exactly like an uninitialised one
- [ ] the old software-fill chicken-and-egg, now mostly superseded: Filling the
      four policer regions took `FATAL_COUNT` from 8 to 90. Either find the
      order that works, or find what makes those regions safe to write first.
      Tables: `L2L_MAC_TABLE` `0x280000`, `L2L_MAC_TABLE_SWEEPER` `0x2c0000`,
      `POLICER_{CFG,STATE}_{4K,1K}` `0x130000`/`0x134000`/`0x138000`/`0x13c000`
- [ ] **is the ring supposed to need the sweeper at all?** `--ssched nosweep`
      is clean and still does not circulate, so either the ring needs something
      else entirely, or it needs the sweeper and the sweeper needs its tables
- [ ] read `CM_ESCHED_STATE` (`0x116c00`) around a ring init. It reads 0 now,
      and it is the only register we have that watches the egress scheduler
      from outside the block that is stuck
- [ ] `FC_MRL_UNROLL_ITER` reads 0 where the datasheet calls 4095 nominal.
      Probably just means no policer is configured; worth one look
- [ ] one thing our step 5 does *not* do: write `SCAN_SELECT` (`0x1c039`)
      before the data write. The vendor never touches a data-in register
      without setting the selector first, so our one write lands on whichever
      chain the reset default selects. Which selector step 5 wants is not
      documented and is not guessed in the code

## M3 — a documented cold init

The deliverable is not a sequence that works. It is a sequence where every write
has a reason, in code, parameterised by the board.

- [x] **the documented cold boot runs end to end, 2026-09-25** — Table 4-1
      steps 1-10, every step `ok`, verified on hardware. `BOOT_CTRL` ends at
      `0x313`, bit-for-bit what a forwarding EOS chip reads, and `SOFT_RESET`
      at `0x00`. The three addresses that were gaps are settled: `SOFT_RESET`
      word `0x9` (`0x1f` cold = all five modules held), `PLL_STATUS` `0x1c046`,
      and `BOOT_STATUS` — which is `BOOT_CTRL`, there is no second register.
      MSB is released *after* the boot commands, not with the others.
- [x] **running it fixes the EPL read hazard** — the experiment `hardware.md`
      said nobody had run. Before: reading `0x0e3b02` takes the chip off the
      bus. After: `0x00080000`, chip still answering. `fm_hazard()` now refuses
      EPL only until `fm_boot_mark_done()`.
- [x] **step 12, memory initialisation — done 2026-09-25.** The software fill,
      not the CRM. Before it, reading `0x200000` takes the chip off the bus;
      after it the read is safe. Table 4-1 now completes but for step 11.
- [x] **the bank model was wrong and is now measured.** One memory
      (`0x200000`–`0x23ffff`, twice the modelled span), not three. `0x240000`
      and `0x260000` are register blocks whose fills die at `0x240036` and
      `0x260014` — both bisected exactly.
- [ ] **what the STATS region actually holds.** The fill makes it readable but
      it does not read back what was written, and writing `0` and `0xa5a5a5a5`
      give the *same* readback, so the value is not derived from the write.
      Stable across reads, so not a counter. Needs its own look.
- [x] **the SPICO/licensing risk is settled, and favourably.** SerDes firmware
      is needed only for **copper**; a fibre-only build needs zero proprietary
      files. This board is 52 × SFP+ with fibre SR modules in it, so the
      redistributable claim holds. Copper DAC is out of scope until somebody
      reimplements SPICO. This was the open risk that could have invalidated
      the licensing shape of the whole port.
- [x] **the EPL block is mapped** — 24 EPLs × 4 lanes at stride `0x80` from
      `0x0e0400`, two structures interleaved, with `EPL_CFG_A`/`B` landing
      where independently known. ⚠ Above `0x0e6400` it is still fatal to read.
- [x] **the SBus is documented, and Table 9-4 maps EPL to SBus address.** §9.4
      gives the command sequence outright. 96 Ethernet SerDes and 24 EPLs,
      matching the block sweep exactly. ⚠ Table 9-4 prints `EPL[6]` twice and
      omits `EPL[7]`; SBus 17 is EPL[7].
- [x] **the SBUS_COMMAND field layout is confirmed on hardware** — register
      `[7:0]`, device `[15:8]`, op `[23:16]`, EXECUTE bit 24, bit 25 behaves
      as BUSY, bit 28 appears after a transaction.
- [x] **the SBus works, 2026-09-26.** All 24 EPL lane-0 SerDes answer rc=4 and
      a device that cannot exist returns rc=6. `SBUS_CFG` bit 0 is a **reset**,
      not a clock ratio — clearing it is what makes the bus run. rc 4 = ok,
      rc 6 = no device. ⚠ Register 0 reads zero on every device, so never
      judge a transaction by its data; `fm_sbus_present()` uses register 2 and
      the result code.
- [x] **lane baseline taken** — all 96 SerDes read `0x0f`=`0x0a` (not locked)
      and `0x14`=`0x14` (no signal detect), uniformly. Nothing is enabled, so
      a lane cannot yet be identified by its signal.
- [x] **the EPL numbering question is resolved for ports 1-8, and does not
      need reconciling.** The capture gives port 1 = SBus `0x49` (73) and port
      3 = `0x4a` (74); the FDL puts both on `eplId 14`, lanes 0 and 1. `74 =
      73 + 1` closes it. So FDL `eplId 14` → SBus base 73 (ports 1,3,5,7) and
      `eplId 16` → base 69 (ports 2,4,6,8), both valid 4-lane groups in Table
      9-4. ⚠ The permutation for the other EPLs is still unknown — this covers
      ports 1-8 only, which is enough, because port 1 has the optic.
- [x] **the interface map is a dead end** — `switch-interface-maps` was
      squashed to a parentless initial commit in 2022 with the 7150S-52 file
      already empty, no Wayback snapshot, and every fork postdates it. The 185
      other repos carrying `DCS-7150S-52` are NetBox device-type libraries:
      port counts and airflow, no lane data.
- [ ] **the per-port table needs a home.** EOS's FDL gives RX/TX polarity
      inversion and TX drive/pre/post per port; they are board routing facts
      and cannot be computed. `nosd-fm6000` does not read `board.yml` today,
      so how board data reaches the datapath is an unmade design decision.
- [x] **the target state for a live lane is captured** — EPL_CFG_A
      `7e1d7899`, EPL_CFG_B `00090033` (PcsSel is 4 bits per lane, two set),
      PORT_STATUS at per-lane `+0x00` reading `0x8c0`, and the fifteen words
      that differ between a live and a dark lane on the same EPL.
- [x] **the cage-to-bus mapping is restored, and properly this time.** After
      the chip had been through EOS, NOSaic sees four modules at accelerator 2
      buses 0-3 and cages 1-4 present out of all 52 scanned. Sequential, and
      on evidence that could have contradicted it.
- [x] ~~**NOSaic must power the cages itself.**~~ **It does not have to —
      settled 2026-09-27 by pulling the mains.** The concern was that `0x1DF`
      is an unconfigured cage, that a module in one is invisible, and that
      only EOS configured them. The previous note warned against being
      reassured by this switch, because its SCD had been configured by EOS
      and a NOSaic boot does not reset it. So the switch was power-cycled at
      the PDU — outlet confirmed by name and by a down-then-up transition on
      the target — and came back with **all 52 cages configured**: 4 at
      `0x180` and 48 at `0x187`, `0 not powered`, and the module EEPROMs
      agreeing exactly (1–4 answer, 5+ read `0xff`). `release-asic` does not
      disturb them either. Optics work from a cold start with no vendor OS
      involved.
      The `0x1DF` reading was real when recorded but is not reproducible on
      current software, so what produced it is unknown. The decode keeps
      handling it — reporting `cage not powered` rather than `empty` costs
      nothing and stays correct if that state ever returns.
- [x] **the EPL gates alone do not light a lane** — measured. Writing
      `CFG_A 0x7E1D7899` and `CFG_B 0x00090033` on EPL 14 with a live far end
      leaves PORT_STATUS at the dark `0x15`. The SerDes lane-enable is
      required first; this rules out the cheap path.
- [x] **port 1 transmits** -- `PORT_STATUS 0x815`, SerXmit set, under our own
      lane-enable in `datapath/fm6000/serdes.c`.
- [ ] **the receiver. ⚠ It is NOT the SerDes firmware — that was measured,
      not argued.** The prior work moved `fm6000_spico_code.bin` aside and
      cold-booted: the **fibre** port locked (`PORT_STATUS 0x8c0`,
      `LANE_STATUS 0x940`) and carried traffic end to end with zero Intel
      code present; only the DAC copper port failed. So a fibre lane comes
      up with no firmware, this board's cages are fibre, and the missing DFE
      step is not the cause. Do not re-derive this: the file-removal test is
      the evidence.
      What that leaves is a difference between our implementation and one
      that demonstrably worked on this chassis without firmware — a far
      better position than waiting on a blob, and the place to look is the
      steps our port took from the *later* prior-art generation.
- [ ] **the receiver — the gap as it was named before.** The lane bring-up is the
      SDK's 18-step `fm6000EnableSerDes`, and the prior work's own header
      records that it could not decode **steps 3-6** (regs `0x00`, `0x1d`,
      `0x36`, `0x3b` — "values produced by arithmetic in the SDK"), nor
      steps 2, 14 and 17-18. `serdes.c` writes steps 3-6 with values chosen
      here, two of which disagree with a working lane. So the task is to
      **decode that arithmetic**, which is a computation over known inputs
      (rate, reference divider, lane) — not to hunt for another register.
      ⚠ Do not try to settle it by reading: **the SBus read and write paths
      are different register sets.** Reg 31 written `0x29` reads `0x00`,
      stably, on repeated reads. The acceptance test is behavioural —
      `PORT_STATUS` bit 11 for the transmitter, `LANE_STATUS 0x940` for the
      receiver. Transplanting a working lane's values does not work, and has
      been tried on both sides of the SBus.
- [ ] **the receiver, symptoms.** The lane never locks: `+0x38` stays `0x00000000`
      against `0x940` on a lane that has, and `PORT_STATUS` is `0x815`
      against a forwarding lane's `0x8c0` — SerXmit set, RxLinkUp and
      HeartbeatOk clear. Ruled out: RX polarity, the threshold across its
      whole range, the EPL config words, the datapath enable, the DFE, and
      the PCS mode-change ordering of §6.8.9.
      ⚠ **The old wording of this item said "signal detect never asserts"
      and treated that as the fault. Drop that reasoning.** Datasheet
      Table 6-15 makes SerDes Signal Detect an *optional* link condition —
      only block lock is required for 10GBASE-R — and this port had already
      found that `reg 20` bit 6 reads the same on a forwarding lane as on a
      dark one. The indicator carries no information.
      Every port ever tested is on ETH_REFCLK4 (Table 6-7: EPL 14 and 16
      are in the same group of six), which is a blind spot worth knowing —
      but **a dead reference clock is not the explanation**: step 6 of the
      lane enable waits for SerDes PLL lock and gets it, and that PLL is
      derived from the reference clock. The clock reaches the SerDes and
      the PLL works. Do not move optics to test this.
- [x] **the DFE is implemented and is not the cause.** `fm_lane_dfe` drives
      the mailbox from the host with no SPICO firmware and it responds --
      `0x2b` moves -- but settles at `0x07`, not `0x03`. And equalisation
      refines a recovered signal rather than creating one, so it was never
      going to fix "no signal detect".
- [x] **SPICO is confirmed not running** — a posted interrupt leaves the
      SerDes' reg 4 unmoved in 200 polls, so every `spico_int` step is a
      no-op. Not the cause, though: a forwarding fibre port reads the same
      `reg 0x0f`=`0x3f` and `reg 0x14`=`0x14` our lane does.
- [x] **the acceptance test is LANE_STATUS, not signal detect.** Bit 6 of
      reg 0x14 never sets, even on a port carrying traffic. The lane's
      `+0x38` is the real one: `0x940` locked, `0` dark.
### ⚠ Correction: it is not 41 self-contained blocks

I recorded this as "link is a list of 41 blocks". Running them says
otherwise, and the files say so themselves.

**They are splices, not programs.** `modinit`'s own header: *"TABLE ONLY,
deliberately: emits the 3855 registers written exactly once and **leaves the
306 multi-write control registers in the replay** with their sequences
intact."* Each block was built to be substituted into the vendor sequence,
with the parts it omits still coming from the capture. Several are like this.

**And STANDALONE also applied a residual file.** The runner does
`fm6000_fullreplay /mnt/flash/residual.txt` when one is present — *"a site
may keep the small residual instead of the whole vendor replay"* — about
1,800 writes. The measured "BOTH PORTS UP" was with the big replays absent,
which is what the commit claims, and not with nothing but the 41.

**Measured here, 2026-09-26:** built all 41 against the SCD local bus and ran
them in order on a booted chip. Blocks 1-5 — `cminit` `safinit` `ffuinit`
`l2linit` `parserinit` — run clean. **Block 6, `modinit`, takes the chip off
the bus**, which is what a half-configured block looks like.

⚠ The first run reported *"ran 41, nonzero 0, missing 0"* **over a dead
chip**: every block exited zero because they map the BAR themselves and none
of them checks. The runner now tests liveness after each block and stops. A
sequence that reports success over a corpse is worse than one that fails.

So the real shape is: 41 partial blocks **plus** a residual of captured
writes, and the residual is load-bearing rather than leftover. That does not
sink the scaffold plan — it means the scaffold has to include the residual
too, and that the thing to be replaced is larger than 29 files.

### The order, which is still right



The prior work ran exactly this experiment — every generator directly by
MMIO with both replay files absent — and measured:

```
   STANDALONE: ran 41 generators directly (0 non-zero, 0 absent)
   et1 = 0x00000cc0 / 0x00000940     et2 = 0x000008c0 / 0x00000940
   BOTH PORTS UP
```

*"The LINK LAYER IS FULLY OURS — EPL, SerDes, PCS, both ports to clean lock
with no vendor file anywhere — and FORWARDING IS NOT."*

So link is a closed problem with a known answer, and the order is not
invented: it is the order the vendor sequence's own splice points imply.

```
   cminit      safinit     ffuinit      l2linit
   parserinit  modinit     eplseq       l2arseq
   l2arpre     l2arinit    mapperpre    mgmt2pre
   hashinit    cmwm        mapper       smalltables
   cmrest      parserfields esched      modports
   erl         sweeperinit cmminit      monitorinit
   statsarinit eaclinit    laginit      glortinit
   tbl3init    crmdrop     l3arinit     l3arslice1
   l3arslice4  l3arslice3  l3arslice2   l3artables
   sweepinit   mgmt2init   eplinit      mapperinit
   ffubstinit
```

- [ ] ⚠ **port the 41 blocks — but 29 of them are relocated capture, not
      generated code.** Classified by their own headers:

      **authored (12), 1 ported:** ~~`safinit`~~ → `datapath/fm6000/saf.c`,
      168 writes, verified on hardware. Remaining: `cmrest` `cmwm` `esched`
      `l3arslice1..4` `l3artables` `parserfields` `smalltables` `tbl3init`.

      **relocated capture (29):** everything else, and it is where the volume
      is — `l2arseq` 44,368 lines, `l2arpre` 25,482, `l2linit` 24,629,
      `eplseq` 23,135, `ffuinit` 8,751.

      `l2arseq`'s own header is explicit: *"29110 writes over 15201
      registers, emitted in the RECORDED ORDER and NOT reduced… No
      write-count saving: the win is that the block leaves EOS's file."*
      That is the vendor's captured write sequence moved into a C array.

      ⚠ **This collides with the constraint this port was started under** —
      no replay, and nothing in the tree that stops NOSaic being
      redistributable. Taking the 29 as they are would put tens of thousands
      of captured vendor writes into this repo. Needs a decision before any
      of it lands.
- [ ] ⚠ **forwarding needs more than these.** The same experiment got link
      and no transit: 5 kernel routes instead of 39, et1 rx 0, 0 frames
      through. About 1,800 residual writes no generator covers. That is M5
      and it is a different problem — the prior work's own next step was to
      bisect the residual with transit as the oracle.
- [ ] ⚠ **a runner must not iterate the whole tool directory.** The prior
      work wedged the switch hard enough to need a power cycle by running
      every `fm6000_*` with an argument the probes did not understand, so
      they fell through to their default action: writing to the chip.
- [ ] **bring a port up.** The two gates are known: `EPL_CFG_B.PortNPcsSel` = 3
      for 10GBASE-R (ours reads `PCS_DISABLE` today) and `EPL_CFG_A.Active_N`.
      Both are per-EPL registers with per-port fields. Needs the lane-enable
      algorithm — 18 steps, read-modify-write and two blocking polls — and an
      SBus op-`0x20` device reset before any SerDes write.
- [ ] **step 11, PCIe** — `fmPlatformSetupPCIe` is six registers we have
      addresses for (`0x01002`, `0x01400`, `0x01416`, `0x01418`, `0x0141d`,
      `0x01435`) and have never tried. Needed for packet DMA, not before.
- [ ] **make the scheduler ring circulate** — ⚠ **and it is not a register
      value.** Loading a forwarding chip's entire low-space and MGMT state
      onto ours (13,071 words, from the two golden dumps in the
      reverse-engineering tree) does not make the ring advance. So this needs
      something procedural — a sequence, a shift or a timing — not a setting
      we have failed to find, and the scan-chain memory configuration is the
      one procedural step we know of and cannot reproduce. See hardware.md,
      "Circulation is not reachable by setting registers at all". Blocks the
      egress scheduler: the egress scheduler (fatal to touch) and the transmit-side
      congestion watermarks `TXMP_PRIVATE`/`TXMP_HOG`, which accept 2,560
      words and keep none of them, silently. This is the port's critical
      path. It is the reason the whole `0x2000`–`0x3fff` block is fatal to
      touch (`hardware.md`, "The egress scheduler"). `ssched.c` programs the
      ring and the chip stays up; the engine never advances it. Next thing to
      try is the scan-chain memory configuration: write `0x1c039` = `0x10`,
      then per block write `0x1c039` = `t1 & 0x1f` and `t2` to `0x1c03a` when
      `t1 & 0x80` or `0x1c03b` otherwise, read `0x1c03d` (again if
      `(s & 0x300) != 0x100`) and read `0x1c03c` to advance the chain, then
      commit and settle 20 ms. ⚠ Touch *nothing* outside `0x1c039`–`0x1c03d`
      during the loop — the shift holds the banked memories inaccessible, so a
      liveness read mid-loop causes the off-bus it is there to detect. We do
      not have the `(t1, t2)` values and cannot take them; working out what
      they are, or whether they can be read from the part's own fuses, is the
      task
- [ ] **the 17 MGMT words our boot does not set** — SWEEPER `0x1c048`, the
      interrupt masks at `0x1c001`/`0x1c002`, `0x1c01e`, `0x1c049`/`4b`/`4c`/
      `50`. These are configuration rather than boot, so they belong here only
      as a list of what M4 has to account for.
- [ ] SBus master and SerDes SPICO up
- [x] **the parser Action SRAM, found**: 28 slices x 128 entries, CAM at
      `0x100000 + 0x400·s + 4·e`, action at `+0x200` (hardware.md)
- [ ] ~~measure how much works with an empty parser~~ -- overtaken: the
      generator below replaced the capture's program whole
- [x] **a parser microcode generator — install382.** `ucode.c`, Apache-2.0:
      Ethernet, two VLAN tags, F64, IPv4/IPv6 with extension headers,
      TCP/UDP/ICMP/ARP, PTP from the host port. Same FIELDS and flags as the
      capture's program over 6,768 + 336,000 frames but for five of its quirks;
      `ucode_test.c` states the conventions; forwarding unchanged on hardware
- [ ] the FFU and mapper are **tables, not microcode** — generated from the port
      map and rule set like any other board's forwarding state
- [ ] block-by-block: MGMT, CM, PARSER, MAPPER, POLICERS, L2AR, SCHED, MOD, EPL.
      Each one gets a section in `hardware.md` saying what it does and what our
      code writes into it, or it is not done

## M4 — a port comes up

- [x] **the port map is measured and in `portmap.h`** — front panel 1..52 to
      EPL instance to serdes lane, one cage at a time on the bench
- [x] `EPL_CFG_B` PCS select set to 10GBASE-R; et1 on fibre reaches clean lock
      against a known-good far end
- [x] SFP laser enable through the SCD, and cage presence/EEPROM for all 52
      cages — presence decode correlated 52/52 against the EEPROMs
- [x] **the SPICO question is settled, and by measurement**: the firmware file
      was moved aside and the chip cold booted, and fibre et1 still locked and
      carried traffic. A fibre build needs no Intel firmware, which is what
      makes this board distributable

## M5 — packets reach the CPU

- [x] packet DMA ring at BAR0+`0x5000`, TX and RX, without an IOMMU —
      working on hardware, install368
- [x] the CPU port's frame format — **8 bytes** inline at L2 offset 12, in the
      order {FTYPE `0x0100`, VLAN, SGLORT `0xff00`, DGLORT}; tag modes in the
      descriptor do not work. TX also needs a 4-byte FCS placeholder and a
      60-byte minimum
- [x] **et1 to the CPU, end to end** — ping, ARP, OSPFv2/v3 Full
- [x] **et2 to the CPU** — install369. TX was polarity-inverted (EPL SERDES_TX_CFG
      bit 30 is per port, from the FDL's txpol), and the hardware FIB had no
      entry for et2's subnet; `routed.c` now punts connected subnets to the CPU
- [x] the live et2 writes, the router MAC and `/mnt/flash/fpsetup.sh` moved into
      code — `fm_routed_port()`, the tap MAC read from the chip's DMAC CAM, and
      `interface etN up` in network.conf. A cold boot needs no manual step
- [ ] a tap per front-panel port, bridged the way `datapath/common/tapbridge.c`
      does it for every other board — exists for et1/et2 only, with per-port
      values written by hand

## M6 — it forwards

- [ ] per-port config generated from `portmap.h` for all 52 ports — glort,
      VLAN, dmask, mapper and MOD entries — not two hand-written ones
- [x] **L2 in hardware between two front-panel ports.** First by hand, then
      through the contract (install375): `nosaic vlan add 100`, et1 and et2
      `switchport … access 100` — 6/6 broadcasts each way, the routed taps
      silent.
- [x] **VLANs and SVIs through the contract (1.13) — install375.** `vlan.c`:
      access and trunk membership, one native VLAN per port (a new one
      replaces the old), a port in any VLAN is switched and its routed tap
      silent, leaving the last VLAN routes it again; an SVI is the CPU as a
      tagged member behind a `vlanN` tap with the router MAC, RX demuxed by
      the VLAN in the receive tag. Measured: ping through `vlan100`, and
      frames routed by the ASIC into the SVI's VLAN (TTL 63). Host-tested in
      `vlan_test.c`.
- [x] **tagged trunks on hardware, both directions, and ingress filtering.**
      et1 trunk 100 / et2 access 100: tagged-100 frames into et1 leave et2
      untagged 5/5; tagged-200 and untagged (no native) are dropped 0/5; with
      `native 200` untagged frames land in 200, not 100. Egress tagging shown
      by the AS5610's swp6 ingress discards rising 33 for 30 frames (it has no
      VLAN 100). ⚠ The AS5610's tap bridge strips one tag on transmit, so a
      tagged test frame has to be sent double-tagged.
- [x] **L2 learning, per port — install381.** The chip learns in hardware
      (L2L_MAC_TABLE 0x280000: MAC, FID1 = VLAN, Prec w2[9:8] = 2 for learned,
      GLORT w2[31:16]). Learning is an L2AR action -- MuxOutput_MA_WRITEBACK,
      L2AR_RAM bit 25 -- and the policy limits its three learning rules (slice
      0, rules 2/14/32) to the switch ports through the key's SMASK (bits 0..75
      of the 384-bit L2AR key, FM6000_L2AR_CAM_KEYS), leaving routed ports out:
      that is why et1, the capture's routed port, never learned.
      `fm_port_learning()` puts a port into those rules when it joins a VLAN
      and takes it out when it is routed again; it identifies them once (write-
      back rules admitting some front ports but not all) and never touches the
      per-port templates with empty port sets. Measured: both ports learn in
      VLAN 100 (GLORT 1 and 2), and leave the rules when routed again.
- [ ] nothing reads or ages the MAC table from software yet (`l2.fdb`)
- [x] **IPv4 L3 in hardware — install370.** `fib_sync()` mirrors the kernel:
      ARP neighbours on et1/et2 become next hops (MAC + the port's routed VLAN),
      gateway routes point at them, local addresses and connected subnets go
      to the CPU. The BST is flattened into disjoint ranges (host-tested against
      brute-force LPM, 400k lookups) and swapped in atomically. Measured: frames
      injected on swp7 for .25 leave et1 with TTL 63 and the neighbour's MAC,
      the CPU's counters unmoved. EOS's stale FIB is gone.
- [x] **IPv6 in hardware — install371.** A 128-bit TCAM of four cascaded CAM
      slices (15 = address bits 127:96 … 12 = 31:0, highest matching index
      wins, action in slice 15), one rule per route sorted by prefix length.
      Neighbours of both families come from netlink, and next hops are keyed by
      (MAC, port) so IPv4 .25 and its link-local share one. Measured: ICMPv6
      from swp7 to the AS5610's loopback leaves et1 with hop limit 63 and the
      neighbour's MAC; EOS's v6 rules are replaced
- [x] **ECMP — install376.** Routes come from a netlink dump now (/proc
      showed only a multipath route's first hop); an ECMP group is N
      consecutive next-hop entries at a stable base, NextHopRange encoding N as
      odd x 2^s (datasheet 5.9.3), for IPv4 and IPv6 alike. Measured: a static
      10.200.200.0/24 via .25 (et1) and .33 (et2), 200 flows injected on swp7 ->
      108 out et1, 92 out et2. Host-tested in fib_test.c.
- [ ] more than ~500 IPv4 routes (one BST partition; the root keys can split
      the space over more)
- [ ] `nosd-fm6000` answering the same switch-api socket as every other provider,
      so nothing above it knows the chip changed

## M7 — the board, not the chip

- [ ] **front-panel link lights** (asked for 2026-11-29). The port LEDs are dark
      on every port, linked or not. Find who drives them on this board -- the
      FM6000's own LED controller (`LED_CFG`, written once by the capture,
      `0x0101e848`) or the SCD -- `internal/platformhal/scd/statusled.go`
      already says the port LEDs are memory-mapped in the SCD on these Arista
      boards, which makes the SCD the likely one -- and light each port from
      its link state (and activity, if the driver allows), for all 52 ports

- [ ] **arm the watchdog**, and check this board's bit assignments for it.
      `0x0120`, bit 31 enables, `[30:29]` = 2 is a power cycle. Aboot hands over
      with it disarmed. On a board that cannot hardware-reset this is the only
      recovery that is not a human at the PDU, so it gates whether A/B rollback
      means anything here — see M0's reboot question
- [ ] LEDs, including the chassis status lamps
- [ ] sensors and a cooling curve measured on this chassis
- [ ] transceiver presence and EEPROM for 52 cages
- [ ] A/B install and rollback — gated on M0's reboot question

## Worth taking from elsewhere rather than writing

- [x] **`aristanetworks/sonic`** — checked 2026-09-23, and the useful half of
      what was hoped for is not there. **There is no `raven` support in it**:
      the platform list runs `clearlake`, `upperlake`, `lodoga`, `blackhawk`
      and newer, and the tree contains no `raven`, `norcal`, `fm6000` or `7150`
      at all. This board's platform layer has to be written, not borrowed.

      What it *did* confirm is the reset convention, from `src/scd-reset.h` and
      `src/scd-reset.c`: `RESET_SET_OFFSET 0x00`, `RESET_CLEAR_OFFSET 0x10`,
      and a release is `write (1 << bit)` to the clear offset. That is exactly
      what worked on this board, now corroborated by the vendor's own driver
      rather than inferred from the sibling port. `src/scd.c` is a generic FPGA
      driver — i2c/SMBus master, GPIO, LEDs, transceivers — with no board power
      sequencing in it, so it does not answer the M1 question
- [ ] **`aristanetworks/swi-tools`** is Arista's own SWI/SWIX packaging tooling.
      M0 should use it rather than hand-rolling the zip and `boot0`
- [ ] there is **no FM6000 SAI and the 7150 is not a SONiC platform** — Fulcrum
      was EOL around 2016. Nothing to borrow on the dataplane side, which is
      why this port writes one

## Not blocking, but write it down when it is learned

- [ ] what the `-CL-F` in the SKU changes, if anything
- [ ] whether the second unit (unit D) is identical; nothing has been read off it
- [ ] this board's `aboot_max_hwepoch` from its own prefdl
