# Juniper EX2200-C-12T-2G

A fanless 12-port gigabit switch: twelve copper ports and two dual-media 1G
uplinks, run by a Marvell Kirkwood 88F6281 SoC, with a Marvell Prestera DX
xCat switch core on its internal bus. Junos 12.3 is the vendor OS. The box is
end-of-life and very common second-hand.

**Status: experimental.** NOSaic installs to the switch's disk and boots on
its own, through the U-Boot already on the switch. The U-Boot isn't replaced,
and Junos stays as the fallback until its disk is overwritten. Every
front-panel port starts as a routed port, with IPv4 and IPv6 unicast
routes and ECMP forwarded in the switch chip. Ports can also be switched:
802.1Q VLANs, access and trunk ports, routed VLAN interfaces (SVIs) and
rapid spanning tree. All of this has been run on the
hardware, installed to a USB stick. The install to the internal flash uses
the same image and steps, and hasn't been run on hardware yet.

| | Where | State |
|---|---|---|
| Architecture | [`arch/armel`](../../arch/armel/arch.yml) | toolchain builds and passes its test; the minimal profile builds and runs |
| Device tree | [`dts/kirkwood-ex2200-c-12t-2g.dts`](dts/kirkwood-ex2200-c-12t-2g.dts) | flattened, plain `dtc`; boots, and binds `xcat_kdrv` |
| Boot | `uboot` backend, `u_boot_image: legacy`, `bootcmd.prior` | **boots from disk unattended** on the switch (USB stick, 57 s to login); RAM boot over TFTP for trying a build |
| Install | `install/install.sh` from the RAM image | **works on hardware** (USB stick); internal flash: same steps, not yet run |
| Upgrade | `nosaic upgrade`, A/B slots on a DOS table | **works on hardware**: trial, automatic commit, rollback from a slot that won't mount |
| Datapath | `nosd-xcat` + `xcat-kdrv` | **works on hardware**: all 14 ports, routed ports, IPv4 + IPv6 routing and ECMP in the chip, LLDP |
| Switching between ports | `datapath/xcat/vlan.c`, `common/rstp.c` | **works on hardware**: user VLANs, access and trunk ports, SVIs (routed by the CPU), RSTP (blocks a loop, fails over), MAC aging |
| Platform HAL | none | SysPLD on i2c, not yet mapped (LEDs, button); fanless, so no cooling loop is needed |

| | |
|---|---|
| SoC | Marvell Kirkwood **88F6281** rev A0, Feroceon 88FR131 core, **ARMv5TE, no FPU** |
| Memory | 512 MB DRAM, 8 MB SPI NOR (bootloaders), 1 GB USB-attached internal flash |
| ASIC | Marvell Prestera DX **xCat**, ID register `0x000dd543`, on mbus at `0xf4000000`, IRQ 113, **no PCI** |
| Ports | 12 × 1000BASE-T (three 88E1540 quad PHYs over QSGMII), 2 × 1G dual-media uplinks |
| Management | the SoC's own Ethernet (`mv643xx_eth`) through an 88E1118 PHY, `eth0` |
| Bootloader | Juniper's U-Boot 1.1.6: legacy uImage only, appended DTB, no `bootargs`, no filesystem reads |
| Console | RJ45, **9600** 8N1 |
| Vendor SDK | none used. Marvell's GPL xCat driver and the running chip are the references |

## The pages

- [install.md](docs/install.md): **installing**. Install to the internal
  flash, install to a USB stick instead, first boot, upgrades, trying it from
  RAM, going back to Junos, and what to do when it doesn't work.
- [build.md](docs/build.md): **building**. The toolchain, kernel, device tree
  and datapath for this board, what each build target produces, the disk
  layout and why, and how to check a build.
- [architecture.md](docs/architecture.md): **how NOSaic runs on it**, from
  power-on to a routed packet: the boot sequence, the slots, the kernel
  module and the daemon, ports, routes, the two packet paths, upgrades.
- [hardware.md](docs/hardware.md): **how the switch works**. SoC, the boot
  firmware and what it can do, storage, the switch chip's register map, the
  port map, the CPU port, the router's tables, and the reads that hang it.
- [todo.md](docs/todo.md): what is done, what is left, and in what order.

## In five lines

```
make netboot BOARD=juniper-ex2200-c-12t-2g && make image BOARD=juniper-ex2200-c-12t-2g
# TFTP-boot the netboot pair from U-Boot (9600 baud), log in as admin
doas sh install.sh /dev/sda http://<host>:8000     # /dev/sdb for a USB stick
# at U-Boot: setenv nos_dev 0 (1 for USB), nos_boot, bootcmd.prior; saveenv
# power-cycle: NOSaic boots on its own
```

Read [install.md](docs/install.md) before doing this. It erases the disk you
name.

## Reverse engineering

The chip was mapped in a separate repository of findings against Junos 12.3R12
on one unit: static analysis of the firmware, register captures from the
running system, and Linux bring-up experiments. Pages here cite it as
"findings/N". That repository holds Junos-derived captures and sequences.
They are references to diff against and are never to be copied into this
tree, which is the same rule the Arista 7150S port works under: no replay, and
nothing vendor-derived in an image. What NOSaic programs into the chip comes
from Marvell's GPL source or from measurements made on the switch with NOSaic
itself.
