# Juniper EX2200-C-12T-2G

A fanless 12-port gigabit switch: twelve copper ports and two dual-media 1G
uplinks, run by a Marvell Kirkwood 88F6281 SoC, with a Marvell Prestera DX
xCat switch core on its internal bus. Junos 12.3 is the vendor OS. The box is
end-of-life and very common second-hand.

**Status: bring-up.** A NOSaic image built from this tree (`make netboot
BOARD=juniper-ex2200-c-12t-2g`) TFTP-boots on the switch into RAM, reaches a
login, loads `xcat_kdrv` through the device tree, and `nosd-xcat` brings the
copper ports and both uplinks up and carries ARP and ping through them.
Nothing is installed to flash yet: the image runs from RAM and is gone at the
next power cycle.

| | Where | State |
|---|---|---|
| Architecture | [`arch/armel`](../../arch/armel/arch.yml) | toolchain builds and passes its test; the minimal profile builds |
| Device tree | [`dts/kirkwood-ex2200-c-12t-2g.dts`](dts/kirkwood-ex2200-c-12t-2g.dts) | flattened, plain `dtc`; boots, and binds `xcat_kdrv` |
| Boot | `uboot` backend, `u_boot_image: legacy` | a NOSaic RAM-boot image boots on the switch; no install to flash yet |
| Datapath | `nosd-xcat` + `xcat-kdrv` | **works on hardware, in the NOSaic image**: ports up, ARP/ping through the taps, `nosaic show ports` |
| Platform HAL | none | SysPLD on i2c, not yet mapped |

See [todo.md](docs/todo.md) for what is left, in the order it has to happen.

| | |
|---|---|
| SoC | Marvell Kirkwood **88F6281** rev A0, Feroceon 88FR131 core, **ARMv5TE, no FPU** |
| Memory | 512 MB DRAM, 8 MB SPI NOR (bootloaders), 1 GB USB-attached internal flash |
| ASIC | Marvell Prestera DX **xCat**, ID register `0x000dd543`, on mbus at `0xf4000000`, IRQ 113, **no PCI** |
| Ports | 12 × 1000BASE-T (three 88E1540 quad PHYs over QSGMII), 2 × 1G dual-media uplinks |
| Management | the SoC's own GbE (`mv643xx_eth`) through an 88E1118 PHY; works on mainline today |
| Bootloader | Juniper's U-Boot 1.1.6: legacy uImage, appended DTB, ignores `bootargs` |
| Console | RJ45, **9600** 8N1 |
| Vendor SDK | none used. Marvell's GPL xCat driver and the running chip are the references |

The pages:

- [install.md](docs/install.md): getting it onto a switch, which today means
  TFTP-booting a kernel by hand
- [build.md](docs/build.md): what is board-specific about building for it
- [hardware.md](docs/hardware.md): SoC, switch chip, port map, registers and
  the reads that hang it
- [todo.md](docs/todo.md): what stands between this and a switch that forwards

## Reverse engineering

The chip was mapped in a separate repository of findings against Junos 12.3R12
on one unit: static analysis of the firmware, register captures from the
running system, and Linux bring-up experiments. Pages here cite it as
"findings/N". That repository holds Junos-derived captures and sequences.
They are references to diff against and are never to be copied into this
tree, which is the same rule the Arista 7150S port works under: no replay, and
nothing vendor-derived in an image.
