# EX2200-C-12T-2G hardware

Everything on this page was read off one running unit, from Junos 12.3R12 and
from mainline Linux 6.12, or read out of Marvell's GPL Prestera source.
Anything not established is marked `?`. "findings/N" refers to the
reverse-engineering repository named in the board README.

## Block diagram

```
  ┌──────────────────────────────────────────────────────────────────────┐
  │ Marvell Kirkwood 88F6281 rev A0                                      │
  │   Feroceon 88FR131, ARMv5TE, no VFP · TClock 200 MHz · 512 MB DRAM   │
  │                                                                      │
  │   UART0 ── console, 9600 8N1                                         │
  │   GbE0 (mv643xx_eth) ── 88E1118, MDIO addr 1 ── management RJ45      │
  │   SPI ── 8 MB NOR: two U-Boot banks, two Juniper loaders, env        │
  │   USB ── 1 GB internal flash (Junos da0), and the front USB port     │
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
  BootROM (115200, kwboot only)
    └─ U-Boot 1.1.6 from SPI NOR, upgrade bank at 0x100000, runs at ~0x00300000
         bootcmd = bootelf $loadaddr      (Juniper's loader at 0xf8180000)
           └─ Junos kernel from the internal flash
```

What NOSaic has to live with in that firmware:

- **Legacy uImage only.** There is no FIT, `fdt` or `bootz`. The device tree
  goes on the end of the zImage, which needs `CONFIG_ARM_APPENDED_DTB` and
  `CONFIG_ARM_ATAG_DTB_COMPAT`.
- **No command line reaches the kernel.** `setenv bootargs` has no effect, so
  the DTS's `/chosen/bootargs` is the command line.
- **Load at `0x01000000`.** U-Boot runs from RAM at about `0x300000`, and a
  kernel copied to `0x8000` overruns it.
- **`netmask` must be set before TFTP.** Without it U-Boot assumes a classful
  /8, decides the server is on-link and never uses the gateway.
- Two U-Boot banks: a read-only golden bank at `0x000000` and an upgrade bank
  at `0x100000`. The SPI partitions in the DTS mark the golden bank read-only.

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
| MIB counters | `0x04010000 + port*0x80` (0–5), `0x04018000 + (port-6)*0x80` (6–11) | | findings/132 |
| SerDes lanes | `0x09800000`, `…0400`, `…1000`, `…1400`, `…2000`, `…2400` | one per copper quad. `+0x00` config, `+0x08` status (`0x2e`/`0x2f` locked) | |
| Uplink lane | `0x09803000` | a seventh lane block | findings/173 |
| Port MAC | `0x0a800000 + port*0x400` | `+0x00` bit 0 port enable; `+0x08` bit 0 MAC reset; `+0x10` status, bit 0 link | findings/176, Marvell source |
| CPU port MAC | `0x0a80fc00` | port 63 | |
| CPU SDMA | `0x2600`–`0x28ff` | RX/TX rings, queue commands, TX scheduler at `0x2700`–`0x2874` | findings/158, /180 |

### ⚠ Reads that hurt

- **`0x09803200`–`0x098033ff` wedges the box** under Junos and Linux alike,
  until power is cut. Marvell's init writes this range and never reads it.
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
