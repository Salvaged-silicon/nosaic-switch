# Juniper EX2200-C-12T-2G

A fanless 12-port gigabit switch: twelve copper ports and two dual-media 1G
uplinks, run by a Marvell Kirkwood 88F6281 SoC, with a Marvell Prestera DX
xCat switch core on its internal bus. Junos 12.3 is the vendor OS. The box is
end-of-life and very common second-hand.

**Status: planned.** Nothing has been built for it in this tree. Mainline
Linux has run on it outside NOSaic (6.12, TFTP-booted, with the management
port up), and most of the switch chip is mapped. The front-panel ports do not
link yet under our own initialisation, so there is no datapath to package.

| | Where | State |
|---|---|---|
| Architecture | [`arch/armel`](../../arch/armel/arch.yml) | written; never compiled |
| Device tree | [`dts/kirkwood-ex2200-c-12t-2g.dts`](dts/kirkwood-ex2200-c-12t-2g.dts) | compiles against Linux 6.12; has booted |
| Boot | `uboot` backend, `u_boot_image: legacy` | builds a legacy uImage + initramfs pair; the route is shown on the switch with the rescue kernel, a NOSaic image is not built yet |
| Datapath | `nosd-xcat` + `xcat-kdrv` | **works on hardware** (rescue kernel): 12 copper + 2 uplinks, ARP/ping through the taps |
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
