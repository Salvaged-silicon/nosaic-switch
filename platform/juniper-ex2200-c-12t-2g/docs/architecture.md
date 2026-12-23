# How NOSaic runs on the EX2200-C-12T-2G, top to bottom

[hardware.md](hardware.md) describes the switch. This page describes what
NOSaic does with it: from power-on to a routed packet, which piece of software
owns each step, and why it's split that way. Each section names the file
that does the work.

1. [The shape of it](#1-the-shape-of-it)
2. [Boot: power to login](#2-boot-power-to-login)
3. [The disk and the slots](#3-the-disk-and-the-slots)
4. [The datapath: a kernel module and a daemon](#4-the-datapath-a-kernel-module-and-a-daemon)
5. [A port becomes a Linux interface](#5-a-port-becomes-a-linux-interface)
6. [A route becomes hardware](#6-a-route-becomes-hardware)
7. [The two packet paths](#7-the-two-packet-paths)
8. [Configuration, upgrades and rollback](#8-configuration-upgrades-and-rollback)
9. [What is proven, and what is not](#9-what-is-proven-and-what-is-not)

## 1. The shape of it

```
                    ┌─────────────────────────────────────────────────────┐
  operator  ──────▶ │ nosaic CLI · FRR (zebra, bgpd, ospfd, ...) · LLDP   │
   (console, ssh)   │        │                │                           │
                    │        │ /run/nosd.sock │ netlink: routes, neighbours│
                    │        ▼                ▼                           │
                    │   nosd-xcat  ──────────────── route.c mirrors the   │
                    │   (Apache-2.0)                kernel FIB into the   │
                    │        │  taps: ge-0-0-0 ... ge-0-1-1               │
                    │        │  ioctl / read / write                      │
                    │        ▼                                            │
                    │   /dev/xcat: xcat_kdrv.ko (GPL-2.0)                 │
  Linux 6.12, armel │        │  paged window · SMI · init tables · SDMA   │
                    └────────┼────────────────────────────────────────────┘
                             ▼  mbus window, 64 MB at 0xf4000000
                    ┌─────────────────────────────────────────────────────┐
                    │ Prestera xCat: 12 copper ports, 2 uplinks, router   │
                    └─────────────────────────────────────────────────────┘
```

Linux owns the control plane: addresses, the routing table, ARP and
neighbour discovery, FRR's protocols. The chip owns forwarding. `nosd-xcat`
copies one into the other and never decides a route itself. A packet the chip
can't forward goes to the CPU, where Linux forwards it. A route missing from
the chip is slower but never wrong.

There is no vendor SDK. NOSaic programs the chip directly, at register level,
from two sources: Marvell's GPL Prestera HAL and mainline Linux for the parts
that are generic (register access, SMI, bring-up, DMA), and measurements on
this switch for everything NOSaic decides (port setup, VLANs, the router).

## 2. Boot: power to login

In order, from power-on. On the USB install the whole sequence takes 57 s to
the login prompt:

| | what | where it is decided |
|---|---|---|
| 1 | BootROM loads U-Boot from SPI NOR | the switch |
| 2 | U-Boot scans USB, waits one second, runs `bootcmd`, which is `run nos_boot; bootelf $loadaddr` | `bootcmd.prior`, set at install ([install.md](install.md#8-point-u-boot-at-the-disk)) |
| 3 | `usbboot 0x02000000 ${nos_dev}:1` loads the kernel uImage from partition 1. `usb read 0x04000000 0x8800 0x8000` reads the initramfs from its second half. | the layout ([build.md](build.md#how-the-boot-partition-is-laid-out-and-why)) |
| 4 | `bootm`: the zImage decompresses, takes its command line and initramfs location from the appended device tree | `internal/boot/uboot_legacy.go` writes `/chosen` |
| 5 | The initramfs waits for USB storage, finds the partition labelled `nosaic-data`, reads the slot state, mounts the slot's squashfs with an overlay, and switches root | `internal/imgbuild/initramfs.go` |
| 6 | s6-rc brings up services: switch MAC, network config, `nosd-xcat`, FRR, dropbear, the console getty | `internal/imgbuild/s6init.go`, `imgbuild.go` |
| 7 | `nosaic login:`. The front-panel ports follow within about 20 s, once `nosd-xcat` has initialised the chip and the PHYs have negotiated | |

If any step in `nos_boot` fails (no disk, no uImage), the `&&` chain stops and
U-Boot carries on to `bootelf $loadaddr`, Juniper's loader. The switch falls
back to Junos rather than stopping.

Why the kernel and initramfs are a matched pair: the firmware passes neither
a command line nor an initrd, so both live in the device tree appended to the
kernel, and `linux,initrd-end` is this build's initramfs length.

## 3. The disk and the slots

```
 partition 1   raw     kernel uImage | initramfs (at +16 MiB)    U-Boot reads it
 partition 2   squashfs  slot A ┐
 partition 3   squashfs  slot B ┘ one is active, the other takes the next upgrade
 partition 4   ext4 nosaic-data
                 slot state        which slot to boot, trial attempts
                 config/           network.conf, frr.conf (nosaic config save)
                 slot-a/, slot-b/  each slot's overlay upper and work dirs
```

The running root is an overlay: the active slot's squashfs, read-only,
underneath, and `/mnt/data/slot-<x>/upper` on top, so `/etc` and everything
else is writable and kept. An upgrade writes a whole new squashfs into the
other slot and starts it with an empty overlay.

**How the initramfs finds the slots.** On a GPT board slots are found by
partition name. A DOS table has no names, so the data partition is found by
its filesystem label and the slots are taken to be partitions 2 and 3 **of the
same disk**. That matters here because there are two disks: on a USB install
the internal flash, `sda`, still holds Junos, and its `sda2` is a FreeBSD
slice. Guessing `sda2` would try to boot Junos's slice as a NOSaic root
(`internal/imgbuild/initramfs.go`, `slotdev`).

**How the upgrader finds them.** The same rule, in `internal/upgrade/dos.go`:
the disk the data partition is mounted from, used only when it has exactly
four partitions with data fourth. Another NOSaic board with a DOS table (the
Nexus 3172TQ, data in partition 3) gets no such guess.

## 4. The datapath: a kernel module and a daemon

Two pieces, split along the licence line rather than by function:

**`xcat_kdrv.ko`** (`kmod/xcat/`, GPL-2.0): what comes from GPL sources.
- The paged register window, under one lock: select the page, access,
  restore. Done anywhere else, two users interleave and read the wrong page.
- SMI to the PHYs, as mainline `mvmdio.c`.
- Marvell's chip bring-up tables (`xcat_tables.h`), run by `XCAT_IOC_INIT`.
- The CPU port: SDMA rings in DRAM, DRAM decode windows (as `mv643xx_eth`),
  DSA tags on and off.
- FDB entries that point a MAC at the CPU, plain or as a router MAC.

It refuses register reads in the ranges that hang the chip. It binds the
device tree's `marvell,prestera-xcat` node and exposes `/dev/xcat`: ioctls for
registers, SMI, init and the FDB, and `read`/`write` for frames through the
CPU port.

**`nosd-xcat`** (`datapath/xcat/`, Apache-2.0): everything NOSaic decides.
- `main.c`: PHY and MAC setup per port, the uplinks out of cascade mode, a
  VLAN per port, the CPU traps (ARP, LLDP, own MACs), one tap per port, link
  to carrier.
- `route.c`: the router.
- `sock.c`: `/run/nosd.sock`, the contract the CLI and gNMI talk to (`ports`,
  `port.status`, `port.admin`, `l3.routes`, `lldp`, and so on). Anything else
  answers "unsupported" rather than pretending.
- LLDP is NOSaic's common implementation (`datapath/common`), sending and
  receiving through the taps.

The interface is versioned (`XCAT_IOC_VERSION`), and both packages carry an
identical copy of `xcat_uapi.h`, so a mismatch shows up at start rather than
as a misread structure.

## 5. A port becomes a Linux interface

`config/ports.conf` lists each front-panel port as
`tap_<name>=<asic port>:<vlan>`:

```
tap_ge-0-0-0=1:1001          ge-0/0/0 is ASIC port 1 (N XOR 1), VLAN 1001
tap_ge-0-0-1=0:1002
...
tap_ge-0-1-0=26:1013         the uplinks
tap_ge-0-1-1=27:1014
```

For each one, `nosd-xcat`:

1. Sets up the PHY (copper quad PHYs on SMI0, uplink PHYs on SMI1) and the
   port MAC, and enables the port.
2. Puts the port, untagged, in a VLAN of its own, with the CPU as a member,
   and points the port's PVID at it. **Each port is a routed port.** Nothing is
   switched between ports, which is what a router's ports should do, and
   frames arriving on one port only reach that port's Linux interface.
3. Creates a tap named after the port, with a stable MAC derived from the
   switch's base MAC (`02:` plus its low bytes plus the port's index), and adds
   an FDB entry sending that MAC, in that VLAN, to the CPU as a router MAC.
4. Follows the port's link (MAC status bit 0) and sets the tap's carrier to
   match, so Linux and FRR see a link go down.

Then Linux owns the interface: `ip addr add ... dev ge-0-0-0` gives the port an
address, and FRR can run protocols on it.

## 6. A route becomes hardware

`route.c` reads the kernel's main routing table and neighbour table over
netlink, and mirrors them into the chip's router once a second.

```
 kernel: <prefix>/24 via <gw> dev ge-0-0-0
                         │
                         ▼   <gw> resolved?     ── no ──▶ leave it to the CPU
 next hop i:   egress VLAN 1001, port 1, decrement TTL, ARP entry j
 ARP entry j:  <gw>'s MAC
 TCAM row/col: <prefix> & /24 mask, IPv4, virtual router 0
 LTT row/col:  next hop i, 1 path
```

- **Placement.** IPv4 entries go in bands of 80 rows per prefix length,
  longest first, so the TCAM's first match is the longest prefix. IPv6 entries
  take a whole row each, sorted by length in the rows after IPv4's bands.
- **Order of writes.** A next hop and its ARP entry are written before the
  TCAM entry that points at them. A TCAM line commits when its last word is
  written, so a lookup never sees half an entry. A moved IPv6 entry is written
  in its new row before the old row is reused.
- **ECMP.** A route with n paths gets n consecutive next hops, and the LTT
  entry says how many. The chip hashes IP addresses and L4 ports to choose
  one (`0x0c000070`). The kernel needs `CONFIG_IP_ROUTE_MULTIPATH`, or it
  refuses multipath routes before anything reaches the chip.
- **Connected subnets** aren't installed as subnets. Each resolved neighbour
  becomes a host entry, and the rest go to the CPU, which resolves them.
- **When it doesn't fit,** routing in the chip is turned off for that family,
  and the kernel routes everything until it fits again. Half a routing table
  in the chip would send a missing route's traffic to a shorter, wrong prefix.

`nosaic show ip route` lists the kernel's table. `l3.routes` on the socket
lists what is in the chip, with the TCAM row of each.

## 7. The two packet paths

**Forwarded in the chip.** A packet arrives on a port, in that port's VLAN,
addressed to the port's MAC. The FDB marks that MAC a router MAC, so the
router looks up the destination, rewrites the MACs, decrements TTL, and sends
it out of the next hop's port. The CPU never sees it. Measured: 16 routed
frames out, 16 counted at the egress port, 0 at the kernel, for IPv4, IPv6
and two-path ECMP.

**Through the CPU.** The chip sends the CPU:
- ARP and neighbour discovery;
- LLDP and the other reserved multicast it is told to trap;
- the routing protocols' multicast: OSPF, RIP, PIM and VRRP's link-local
  groups (224.0.0.x and ff02::x) and IS-IS's PDUs;
- frames to the switch's own addresses (ssh, BGP, ping of the switch);
- routed packets it won't forward itself: no route in the chip, TTL or hop
  limit 1, IPv6 link-local.

These come up the SDMA rings with a DSA tag naming the ingress port.
`xcat_kdrv` strips the tag, `nosd-xcat` reads the frame from `/dev/xcat`, and
writes it into that port's tap. Linux handles it like any packet on that
interface: answers it, forwards it in software, or sends an ICMP time
exceeded. The way back is the reverse: Linux writes to a tap, `nosd-xcat`
writes the frame to `/dev/xcat` naming the port, and the module adds a
FROM_CPU DSA tag.

The chip resets with TTL/hop-limit-1 packets set to **drop**. NOSaic sets
them to trap, so the kernel can send time exceeded and traceroute through the
switch works.

The management port (`eth0`) is separate from all this: the SoC's own
Ethernet MAC (`mv643xx_eth`), 100 Mb/s to its PHY, with no connection to the
switch chip.

## 8. Switched ports: VLANs, SVIs, spanning tree

The commands and rules are NOSaic's own, the same on every board
([vlan.md](../../../docs/vlan.md), [stp.md](../../../docs/stp.md)):

    nosaic vlan add 100
    nosaic switchport ge-0-0-0 trunk 100
    nosaic switchport ge-0-1-1 access 100
    nosaic svi add 100
    nosaic stp on

A port is routed until it joins a user VLAN. When it joins
(`datapath/xcat/vlan.c`):

- It leaves its service VLAN, and its tap goes carrier-off and silent.
- It is written into the user VLAN's entry: member, plus tagged for a
  trunk. A trunk with no native VLAN accepts tagged frames only. An access
  port's PVID is its VLAN.
- Every user VLAN is in spanning-tree group 1, and the spanning tree writes
  a port's state there. Ingress filtering is on for every port, routed ones
  too, so a frame tagged for a VLAN can't enter through a port outside it.

Switching between the VLAN's ports is the chip's.

**An SVI** (`vlan<VID>`) is a tap. The VLAN's entry gets the CPU as a
member, and the SVI's MAC gets an FDB entry to the CPU in that VLAN.

- **Frames for it** come up the CPU port, and the module puts back the
  802.1Q tag they arrived with. `nosd-xcat` strips it, notes which port the
  source was on, and writes the frame to the SVI.
- **Frames from it** go to the port their destination was last heard on.
  Otherwise one copy goes to every member that has link and is forwarding,
  each tagged or not as its membership says. The module sets the FROM_CPU
  tag's TrgTagged bit for this (ABI 5, `XCAT_PKT_TAGGED`).
- Because the datapath makes those copies, a port spanning tree has blocked
  gets none of the CPU's frames either.
- The CPU routes for SVIs; the chip routes only between routed ports.

**Spanning tree** is NOSaic's common RSTP (`datapath/common/rstp.c`, built
without the Broadcom SDK).

- BPDUs trap to the CPU by the reserved-multicast command for
  `01:80:c2:00:00:00`, also from a port that is blocking. They go out of a
  switched port untagged, in a VLAN it is in.
- A port leaving the forwarding state has its learned MACs deleted by the
  FDB delete action, filtered to that port.
- MAC aging is the FDB's own automatic aging, 10 to 630 s in 10 s steps
  (`nosaic mac aging`).

## 9. Configuration, upgrades and rollback

**Configuration.** `nosaic config save` writes the running management
address and default route to `/mnt/data/config/network.conf`, and FRR's
configuration to `/mnt/data/config/frr.conf`. Both are on the data partition,
outside any slot, so they survive an upgrade. At boot the `network-config`
service applies them (the `NOSAIC-NET` lines on the console). Front-panel
addresses set from FRR or the CLI are put back by `network-reconcile` if the
datapath restarts.

**Upgrade.** `nosaic upgrade install rootfs.sqsh` writes the squashfs into the
inactive slot's partition (refusing one that is mounted), clears that slot's
overlay, and marks it as a trial with three attempts.

**Trial and commit.** At boot the initramfs sees the trial, counts the
attempt (`NOSAIC-BOOT-TRIAL slot b attempt 1 of 3`), and boots it. The
`trial-confirm` service waits for the datapath to answer on its socket (up to
15 minutes, because chip bring-up through a vendor SDK takes minutes on other
boards) and then commits: the trial becomes the active slot.

**Rollback.** A trial slot that won't mount as squashfs is abandoned at once
(`NOSAIC-BOOT-ROLLBACK ... returning to a`). One that mounts but never commits
is abandoned after its third attempt. Either way the previous slot boots, and
it was never touched.

**Shutdown.** `reboot` stops services in order, syncs, and reboots. The
console getty stops on SIGHUP: a logged-in console shell ignores SIGTERM, and
until that was fixed, a reboot with the console in use waited out the stop
timeout and rebooted with the data partition still mounted.

What isn't upgraded this way: partition 1 (kernel, device tree, initramfs).
A new kernel is a reinstall.

## 10. What is proven, and what is not

Proven on the switch (USB install, NOSaic 0.1.0):

- install with `install.sh`, read-back verified, from the RAM image;
- unattended boot from a power cut, 57 s to login;
- configuration kept across reboots; `/etc` changes kept across reboots;
- upgrade into slot B, trial, automatic commit;
- rollback from a trial slot that won't mount;
- all twelve copper ports and both uplinks linked at 1000 Mb/s with the right
  front-panel names;
- IPv4 and IPv6 unicast routing in the chip, TTL/hop-limit 1 to the CPU,
  two-path ECMP for both;
- LLDP: neighbours seen and advertised to on the front-panel ports;
- user VLANs, access and trunk ports, an SVI reached tagged and untagged,
  and RSTP blocking a deliberate loop, failing over and re-blocking.

Not proven, or not done:

- **The internal flash install.** The same image and installer, but not yet
  run on hardware (the development unit's flash is failing).
- **Routing through an SVI in the chip.** An SVI works, but the CPU routes
  for it; only routed ports are routed by the chip.
- LACP, MLAG, QinQ, VXLAN.
- Multicast routing, ACLs, QoS, per-port counters through the CLI.
- **Fibre in the uplink cages.** The uplinks were tested as copper RJ45.
- Long-term running. Status is `experimental`.

[todo.md](todo.md) is the full list.
