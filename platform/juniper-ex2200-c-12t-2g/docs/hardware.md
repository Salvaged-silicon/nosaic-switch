# EX2200-C-12T-2G hardware

How this switch works, as far as NOSaic needs to know it: the SoC, the
firmware it boots through, the disks, and the switch core with the tables
NOSaic programs. [architecture.md](architecture.md) is how NOSaic's software
uses all this.

Everything on this page was read off one running unit, from Junos 12.3R12,
from mainline Linux 6.12 and from NOSaic itself, or read out of Marvell's GPL
Prestera source. Anything not established is marked `?`. "findings/N" refers
to the reverse-engineering notes this port was developed from. They are kept
privately and aren't needed to use anything here.

- [Block diagram](#block-diagram)
- [Boot chain](#boot-chain): BootROM, U-Boot, and what that U-Boot can and
  can't do
- [Storage](#storage)
- [The switch chip](#the-switch-chip): identity, register access, the
  register map, reads to avoid
- [Port map](#port-map)
- [The CPU port](#the-cpu-port)
- [The router](#the-router): the tables, as measured
- [The references](#the-references-and-what-each-is-good-for)

## Block diagram

```
  ┌──────────────────────────────────────────────────────────────────────┐
  │ Marvell Kirkwood 88F6281 rev A0                                      │
  │   Feroceon 88FR131, ARMv5TE, no VFP · TClock 200 MHz · 512 MB DRAM   │
  │                                                                      │
  │   UART0 ── console, 9600 8N1                                         │
  │   GbE0 (mv643xx_eth) ── 88E1118, MDIO addr 1 ── management RJ45      │
  │   SPI ── 8 MB NOR: two U-Boot banks, two Juniper loaders, env        │
  │   USB (EHCI) ── internal hub ─┬─ 1 GB internal flash (ST72682)       │
  │                               └─ front-panel USB port                │
  │   I2C0 ── IDPROM at 0x72, SysPLD                                     │
  │                                                                      │
  │   mbus target 0x0c attr 0x00, 64 MB at 0xf4000000, IRQ 113           │
  │   ┌──────────────────────────────────────────────────────────────┐   │
  │   │ Prestera DX xCat, 28 ports, valid bitmap 0x0f003fff          │   │
  │   │   ports 0-11   copper, QSGMII, 3 lanes of 4                  │   │
  │   │   ports 26,27  uplinks                                       │   │
  │   │   12,13,24,25  present, not wired to the front panel         │   │
  │   │   63           CPU port, SDMA into host DRAM                 │   │
  │   └─────────────┬───────────────────────────────┬────────────────┘   │
  └─────────────────┼───────────────────────────────┼────────────────────┘
          SMI 0x04004054                    SMI 0x05004054
       3 × 88E1540 quad PHY             88E1540, PHY addr 5 and 7
       PHY addrs 4-15                   ge-0/1/0, ge-0/1/1
       ge-0/0/0 … ge-0/0/11
```

No PCIe: `pcieprobe` at the U-Boot prompt reports "No PCIE supported", and the
DTS disables `pciec`. No SATA either. `kirkwood.dtsi` leaves the SATA PHYs
enabled, and probing them with their clock gated hangs the boot, so the DTS
disables both.

## Boot chain

```
  BootROM (boot from SPI; kwboot over UART at 115200 if asked)
    └─ U-Boot 1.1.6, Juniper's build of Marvell's xCat BSP, from SPI NOR
       (upgrade bank at 0x100000), relocates to RAM at about 0x00300000
         bootcmd = <bootcmd.prior>; bootelf $loadaddr    rebuilt at every boot
           ├─ bootcmd.prior unset (as shipped):
           │    bootelf 0xf8180000  → Juniper's FreeBSD loader → Junos from da0
           └─ bootcmd.prior = run nos_boot (NOSaic installed):
                usbboot + usb read → bootm → Linux, initramfs → NOSaic
                (and if any step fails, bootelf runs: Junos is the fallback)
```

The banner identifies it as `U-Boot 1.1.6 (Apr  4 2013 - 10:33:10)`, `Board:
EX2200-C-12T-2G 4.11`. The console is UART0 at 9600 8N1 throughout, BootROM
aside. After its USB scan, U-Boot waits `bootdelay=1` second for a key, with
no countdown.

### What that U-Boot can and can't do

Each of these was established by running it at the prompt (findings/211
unless noted):

| | |
|---|---|
| **Legacy uImage only** | No FIT, no `fdt`, no `bootz`. The device tree is appended to the zImage (`CONFIG_ARM_APPENDED_DTB`, with `CONFIG_ARM_ATAG_DTB_COMPAT` to take the memory size from the ATAGs). |
| **No command line, no initrd** | `setenv bootargs` has no effect, and `bootm <kernel> <initrd>` passes no ATAG_INITRD2. The device tree's `/chosen` carries both the command line and `linux,initrd-start`/`-end`, which the image builder writes. |
| **Load addresses** | U-Boot runs from about `0x00300000`. A kernel copied to `0x8000` overruns it (a data abort and a reset), so the uImage loads and runs at `0x01000000`. NOSaic stages the uImage at `0x02000000` and the initramfs at `0x04000000`. |
| **Network** | `tftpboot` works on the management port. `netmask` must be set: without it U-Boot assumes a classful /8, decides a 10.x server is on-link and never uses the gateway. |
| **No filesystem reads** | No `fatload`, `fatls`, `ext2load` or `ext2ls`. Not compiled in. |
| **`usb reset`, `usb storage`, `usb dev N`** | Scans the bus, finds both disks: device 0 is always the internal flash when it answers, device 1 the front-port stick. |
| **`usbboot <addr> <dev>:<part>`** | Reads the uImage at the first block of DOS partition `<part>`, then the rest of it by the length in its header. It ignores the partition type (every partition shows `Type: U-Boot`) and needs no filesystem. |
| **`usb read <addr> <blk> <cnt>`** | Raw block reads. `<blk>` and `<cnt>` are **hexadecimal** with or without `0x`: `usb read ... 34816 1` reads block 0x34816. |
| **`usb write`** | Exists. NOSaic never uses it. Disks are written from Linux. |
| **No GPT** | DOS partition tables only. |
| **Shell** | Hush: `&&` stops a chain at the first failing command, `;` doesn't, and `${var}` in a variable is expanded when `run` executes it. There is no `echo` command. |
| **`bootcmd` is rebuilt at every boot** | as `<bootcmd.prior>; bootelf $loadaddr`. A `bootcmd` saved with `saveenv` is back to `bootelf $loadaddr` after the next power cycle. `bootcmd.prior` is the variable that persists, and an empty one leaves stock behaviour. |
| **`saveenv`** | Writes the environment sector in SPI NOR (`Erasing Flash...Erased 1 sectors`, `Writing to Flash... done`). |

Two U-Boot banks sit in SPI NOR: a read-only golden bank at `0x000000` and an
upgrade bank at `0x100000`. The SPI partitions in the DTS mark the golden bank
read-only. NOSaic never writes SPI NOR, apart from the environment `saveenv`
writes.

## Storage

| | internal flash | front USB port |
|---|---|---|
| what | ST72682 USB-to-flash controller, 1000 MB (2,048,000 × 512 B) | any USB mass-storage stick |
| U-Boot | device 0 | device 1 |
| Linux | `/dev/sda` | `/dev/sdb` |
| Junos | `da0`, four `a5` (FreeBSD) slices, `/kernel` on `da0s1a` | `da1` |

Both sit behind the SoC's single EHCI controller (U-Boot's scan finds four
USB devices, two of them storage).

**The internal flash is old and may be failing.** On the unit this port was
developed on, Junos reported one of its slices damaged. Test it before
installing to it: from the RAM image, `doas dd if=/dev/sda of=/dev/null bs=1M`
should read 1000 MiB with no I/O errors in `dmesg`.

NOSaic's layout on either disk is in [build.md](build.md#what-make-image-produces).

## The switch chip

```
  0x4c = 0x000dd543     device 0xdd54, revision 3
  0x50 = 0x000011ab     Marvell
  dev_id[15:10] = 0x37  xCat, by Marvell's mvPrestera.h (0x39 would be xCat2)
```

The low bits of the device ID are sampled straps, so `0xdd54` is not a
catalogue number, and the 98DX part number is `?`. The family was settled
three ways (findings/177–179): the decode above, the CPSS device table inside
Junos's `chassism` (family 13 = `CPSS_PP_FAMILY_DXCH_XCAT_E`, 28 ports, bitmap
`0x0f003fff`), and U-Boot being Marvell's xCat board-support package for the
`DB-98DX4122-48G` / `RD-98DX3121-24G` reference boards.

Static analysis first called it Cheetah-3. That is wrong, and anything naming
`dxch3` should be read with that in mind.

### Register access

The 64 MB window is paged. A page register sits at window offset `0x0000`, and
an access goes through the aperture at `(addr & 0xffffff) | 0x03000000`
(findings/55). Addresses on this page are chip addresses.

### Register map, as established

| Block | Address | What | |
|---|---|---|---|
| ID | `0x4c`, `0x50` | device/revision, vendor | |
| Global control | `0x58` | Marvell's last init step writes `0x04184003` ("device enable"); Junos reads `0x041e4203` | Marvell source |
| Device config | `0x28` | Junos `0x4e840000` | |
| Host decode windows | `0x30c + 8i` base, `0x310 + 8i` size, `0x34c` enable | Junos: two 256 MB windows, DRAM CS0 and CS1 | findings/180 |
| SMI, copper | `0x04004054` | MDIO frames; reads come back shifted one bit until the chip is initialised, which is a useful test of init | findings/172 |
| SMI, uplinks | `0x05004054` | second SMI | |
| MAC table (FDB) | indirect: control `0x06000064` = index<<2 \| 1, wait for bit 0 = 0, data `0x06000054`-`0x60`; 16,384 entries; w0 valid [0], skip [1], VID [16:5], MAC 14:0 [31:17]; w1 MAC 46:15; w2 MAC 47 [0], port [20:14], static [25] | | `datapath/xcat/main.c` `xcat_fdb_dump`, checked against learned addresses |
| MIB counters | `0x04010000 + port*0x80` (0–5), `0x04810000 + (port-6)*0x80` (6–11), `0x09300000 + (port-24)*0x20000` (26, 27); 32 words each, clear on read | | measured with known traffic on ports 1, 2, 6, 26, 27 (`datapath/xcat/counters.c`); `0x04018000` stays zero |
| SerDes lanes | `0x09800000`, `…0400`, `…1000`, `…1400`, `…2000`, `…2400` | one per copper quad. `+0x00` config, `+0x08` status (`0x2e`/`0x2f` locked) | |
| Uplink lane | `0x09803000` | a seventh lane block | findings/173 |
| Port MAC | `0x0a800000 + port*0x400` | `+0x00` bit 0 port enable; `+0x08` bit 0 MAC reset; `+0x10` status, bit 0 link | findings/176, Marvell source |
| CPU port MAC | `0x0a80fc00` | port 63 | |
| VLAN table | `0x0a200000 + vid*0x20`, 8 words, written whole | `w0` [0] valid, [2] CPU member, [18] IPv4 control to the CPU; port `p`'s member bit at `24+2p` (port 27: 119) and its tagged bit right after; `w2` [14]/[16] IPv4/IPv6 routing, [31:24] spanning-tree group | findings/207, /213 |
| Port VLAN table | `0x0c001000 + port*0x10`, 4 words, written whole | PVID in `w0` [26:15] | findings/207 |
| Spanning-tree groups | `0x0a080000 + group*0x10`, 4 words, written whole | 2 bits per port: 0 off, 1 blocking, 2 learning, 3 forwarding | findings/207, /213 |
| Bridge port | `0x02000000 + port*0x1000` | [21] ingress filtering (off at reset: a non-member's tagged frames are bridged) | findings/213 |
| Bridge port, word 1 | `0x02000010 + port*0x1000` | [22:21] accepted frames: 0 all, 1 tagged only, 2 untagged only | findings/213 |
| FDB actions | `0x06000004`, `0x06000008`, `0x06000020` | [10:5] aging in 10 s; delete by port with [4:3] = 2, triggered, [1] cleared when done; VLAN and port/device filters | findings/213 |
| CPU SDMA | `0x2600`–`0x28ff` | RX/TX rings, queue commands, TX scheduler at `0x2700`–`0x2874` | findings/158, /180 |

### ⚠ Reads that hurt

- **`0x09803200`–`0x098033ff` wedges the box** under Junos and Linux alike,
  until power is cut. Marvell's init writes this range and never reads it.
  Reads in the lane group at `0x0980b000`–`0x0980bfff` do the same.
  `xcat_kdrv`'s register ioctls refuse both ranges.
- **Blind page sweeps hang the chip.** Read only ranges that are known to be
  implemented.
- **Read-to-clear:** `0x01800110`, `0x2840`–`0x285c`, and per-port MAC
  `+0x20`. A diagnostic read of these changes what the next reader sees.
- Unimplemented addresses read `0xbad0add0`, or `0x0000adad` inside a SerDes
  block.

## Port map

```
  front panel     ASIC port     PHY (SMI)
  ge-0/0/N        N XOR 1       copper quad PHY, addresses 4-15    N = 0..11
  ge-0/1/0        26            uplink SMI, PHY 5
  ge-0/1/1        27            uplink SMI, PHY 7
  (CPU)           63
```

**Every copper pair is swapped.** A driver that maps N to N addresses the
neighbouring port of each pair, and the symptom, traffic on the port next
door, reads as a cabling fault. Confirmed three ways (findings/49): PHY reads,
Junos `show phy`, and the hardware VLAN member bitmap.

## The CPU port

ASIC port 63 is the CPU. The chip moves frames to and from host DRAM by SDMA,
on rings `xcat-kdrv` sets up (`0x2600`–`0x28ff`). Every frame on it carries a
Marvell DSA tag, saying which port it came from or which port to send it out
of. Frames to the CPU are:

- ARP broadcasts: bridge global config `0x02040000` bit 7 mirrors them, and a
  VLAN's word 0 bit 18 (IPv4 control to the CPU) lets them out of the VLAN.
- Reserved multicast: `0x02000800`, a 2-bit command per reserved address,
  `2` = trap. NOSaic traps BPDUs (`…:00`), LACP (`…:02`) and LLDP (`…:0e`),
  including untagged ones on a port that accepts only tagged frames and BPDUs
  on a blocking port.
- Link-local multicast: `0x02020800` (224.0.0.x) and `0x02028800` (ff02::x),
  one bit per x, 32 per word, words `0x1000` apart, each family switched on by
  a global bit in `0x02040000` (23 for IPv4, 11 for IPv6). The frames are
  mirrored. IPv6 needs a third bit, the VLAN's word 3 bit 7 (IPv6 control to
  the CPU). Measured with OSPF hellos: none arrive with any one of the bits
  missing, all of them with every bit set. NOSaic enables x = 5, 6 (OSPF),
  9 (RIP, RIPng), 13 (PIM) and 18 (VRRP); each reached the CPU 10 of 10.
- IS-IS: the reserved-multicast table continues at `0x02001800` for
  `…:10`–`…:1f`; NOSaic mirrors `…:14` and `…:15` (all level 1 and level 2
  ISs, the broadcast-circuit hellos). Point-to-point hellos go to AllISs,
  `09:00:2b:00:00:05`, outside that table: a static FDB entry to the CPU in
  each routed port's VLAN takes them (0 of 10 without it).
- Frames to a MAC the FDB marks as the CPU's: each tap's own address, per VLAN.
- Packets the router won't forward: no route in the chip, TTL or hop limit 1,
  IPv6 link-local. See below.

The uplinks (ASIC 26 and 27) come up as **cascade ports**, which expect DSA
tags on the wire. `0x0f000004` bit P (P = 24–27) is cascade mode for port P,
and NOSaic clears 26 and 27, or the uplinks pass no ordinary traffic.

## The router

The chip has a router: a TCAM for the lookup, a lookup translation table
(LTT) that turns a match into a next hop, next hops, and an ARP table of
destination MACs. Everything below was measured by programming it, routing
a packet, and taking each write away again to show it was needed (findings
203–210). The register-level detail, with every word and bit NOSaic writes,
is in [`datapath/xcat/route.c`](../../../datapath/xcat/route.c).

| | address | what |
|---|---|---|
| TCAM | `0x0e840000 + (row×4 + col)×16` | 3328 rows × 4 columns. Each entry is X0 X1 Y0 Y1 (X = key & mask, Y = ~key & mask). A lower row matches first. At reset every entry matches everything, so all are invalidated before routing is turned on. |
| LTT | `0x0e8c0000 + row×0x20 + col×4` | one per TCAM entry: bits 21:8 the next hop, bits 3:1 the number of ECMP paths less one |
| next hop | `0x02b00000 + 16i` | egress VLAN, command (route or trap), ARP entry, decrement TTL, device and port |
| ARP table | `0x0f040000` | 48-bit destination MACs, four per 32-byte line |
| router MAC | `0x0f000108`, `0x0f00010c` | bits 47:12 of the routed frames' source MAC |
| per port | `0x02800108`, `0x02800208` | bit N: IPv4 / IPv6 unicast routing on ingress port N |
| per VLAN | VLAN entry word 2, bits 14 and 16 | IPv4 / IPv6 unicast routing in the VLAN. Both the port bit and the VLAN bit are needed. |
| exceptions | `0x02800100`, `0x02800200` | what happens to IPv4 / IPv6 packets with TTL or hop limit 1 and the like. NOSaic sets them to trap: the reset value **drops** them, which breaks traceroute through the switch (findings/210). |
| ECMP hash | `0x0c000070` | which fields pick the path. NOSaic sets IP addresses plus L4 ports (`0x000fff35`): 16 flows over two paths split 8/8. |

What the measurements showed:

- **An IPv4 entry is one TCAM column, an IPv6 entry a whole row.** NOSaic
  places IPv4 prefixes in bands of 80 rows per prefix length, longest first,
  2640 rows in all. IPv6 entries take the rows after that, sorted by length
  with gaps, 686 in all.
- **A lookup that misses is dropped, not trapped.** The last TCAM row holds
  0.0.0.0/0 to a trap next hop, and the row before it ::/0, below any default
  route the kernel has, so a miss reaches the kernel.
- **ECMP:** the LTT's path count selects consecutive next hops. 2, 3 and 4
  paths were measured, spreading 8/8, 6/5/5 and 4/4/4/4. The field allows 8.
- **Routed frames' source MAC**: bits 47:12 from the router MAC registers,
  bits 11:0 the egress VLAN ID. With a VLAN per port, that is distinct per
  port.
- **What stays with the CPU**: connected subnets are not installed as
  subnets. Their hosts come from the kernel's resolved neighbours, one host
  entry each, so an unresolved host's traffic reaches the kernel, which
  resolves it. So do routes the chip can't take: a gateway not resolved yet,
  an interface that is not a front-panel port, more than 8 paths. When a
  prefix length's band is full, routing in the chip is turned off for that
  family until it fits again, because a missing route would otherwise fall
  through to a shorter, wrong one.

## The references, and what each is good for

- **Marvell's xCat driver, GPL**, in D-Link's DGS-1500 kernel source
  (`arch/arm/plat-feroceon/mv_hal/prestera/`, Linux 2.6.22). The DGS-1500 is
  the same platform: an 88F6281 with xCat on mbus, IRQ 113. It covers the
  register map, SDMA rings and DSA tags, VLAN and FDB tables, CPU-port
  setup, link status, and a per-board init table for a 24-port QSGMII xCat
  board. **Usable as a source**, under GPL-2.0: code copied from it belongs
  in a GPL kernel module, not in an Apache-2.0 `nosd`.
- **Junos's behaviour on this unit**: register captures, and sequences
  extracted from its kernel. **An oracle only.** Never written to the chip
  from this tree, never shipped.
- **Mainline Linux**: Kirkwood SoC support, `mv643xx_eth` and the Marvell PHY
  driver are upstream and work. The mainline `prestera` driver is for later
  parts running Marvell firmware and does not apply.
