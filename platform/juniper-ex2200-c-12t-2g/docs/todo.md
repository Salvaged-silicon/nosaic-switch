# EX2200-C-12T-2G: what is left

In the order it has to happen. "Stops it working" items block a switch that
forwards; the rest do not.

**Where it is:** a NOSaic RAM-boot image (`make netboot`) boots on the switch
and forwards: ports up, ARP and ping through the taps, `nosaic show ports`
from the chip. Linux on the switch routes between its ports through the CPU
(ip_forward and static routes; 100/100 each way between ge-0-0-0 and
ge-0-1-1). What is left is below; installing to flash, VLANs beyond 1 and
routing in the chip are what matter next.

## Stops it working

### 1. Front-panel ports: done

All twelve copper ports and both uplinks link from a cold chip under our own
initialisation and pass traffic with the 7050 at the far end (item 3). The
copper PHYs need in-band auto-negotiation on their QSGMII side (page 4
register 0, reset `0x0140`); the MACs need in-band auto-negotiation on
(`+0x0c` = `0xb0e4`). The uplinks need their stacking ports out of HGS mode
(`0x28` bits 28/29 clear) and out of cascade mode, and their combo PHYs set up.

### 2. CPU port: done

Transmit and receive both work (item 3). The DMA engine needs host decode
windows, a TX scheduler that grants a queue, and the GPL driver's byte order;
the chip delivers to the CPU what an FDB entry with destination port 63
traps, and ARP broadcasts once the bridge mirrors them.

### 3. `nosd-xcat`: works on hardware; not yet a full nosd

Written and proven on the switch (rescue kernel, cold chip each time):
`kmod/xcat` (`xcat-kdrv`, GPL-2.0) and `datapath/xcat` (`nosd-xcat`,
Apache-2.0). All twelve copper ports and both uplinks link. A neighbour on
ge-0/0/0 and on ge-0/1/1 gets ARP and ping answered through the taps: 500/500
at 10 ms, and 1400-byte frames.

The split:
- **The module** holds everything from GPL sources: the paged register window,
  SMI (as mainline `mvmdio.c`), Marvell's GPL chip bring-up as two tables (the
  network ports: the xCat 24GE board's sequence with the xCat2 board's
  62.5 MHz lane values; the uplinks: the 2SFP board's 1000Base-X lanes), the
  CPU port's SDMA rings and DSA tags (`mvPrestera.c`), DRAM decode windows (as
  `mv643xx_eth.c`), and FDB entries to the CPU (`setCPUAddressInMACTAble`).
  It refuses the reads that hang the chip.
- **The daemon** holds port policy, each setting measured on the hardware: the
  device number, ARP to the CPU, PHY power-up and QSGMII in-band
  auto-negotiation, MAC in-band auto-negotiation, the uplinks out of cascade
  mode and into VLAN 1, the uplink combo PHYs' setup, one tap per front-panel
  port from `config/ports.conf`, carrier from MAC link, and an FDB entry per
  tap MAC.

It serves `/run/nosd.sock` (`datapath/xcat/sock.c`) and passes
`nosaic verify contract` on the switch. It claims ports, port status and
admin state (admin down powers the PHY's line side down); every other
operation answers unsupported, which the controller tolerates.

Not done:
- **VLANs other than 1, learning and aging policy, counters, STP/LACP/LLDP to
  the CPU.** The chip bridges every front-panel port in VLAN 1 by itself.
- **Routing in the chip.** The xCat has a router engine; nothing programs
  it, so every routed packet goes through the CPU and back. The capability
  model reports routing unsupported.
- **Port MTU.** Status reports it from the MAC's frame limit (1522 bytes at
  reset, so 1500); setting it is unsupported.
- **The interrupt.** The CPU port is polled every 500 µs.
- **ge-0/1/0 receive** (its neighbour sends nothing) and **ge-0/0/2-11 labels**
  (the `N XOR 1` map is proven for ge-0/0/0 and 1 only).

The chip is 1G L2 with limited L3, so `show caps` will be short, and the
capability model is how the board says so.

### 4. The `uboot` backend's legacy-uImage mode: done

`u_boot_image: legacy` builds a legacy uImage of the zImage with the tree
appended, and the initramfs beside it as a plain file. The backend writes
`/chosen/bootargs` (console plus `kernel_params`) and
`linux,initrd-start`/`-end` (`u_boot_ramdisk_addr` plus the initramfs's size)
into the tree it appends, and refuses addresses whose contents would overlap.
Shown on the switch with the 6.12 rescue kernel: the command line came from
the tree and a second archive loaded to 0x04000000 was unpacked.

### 5. The device tree: done

The DTS is flattened: mainline 6.12's `kirkwood.dtsi` and `kirkwood-6281.dtsi`
inlined verbatim, `MBUS_ID()` expanded, so plain `dtc` compiles it to the same
DTB the kernel's preprocessor gives the unflattened tree. Booted on the switch
appended to the 6.12 rescue zImage: model, command line and management MAC as
before, and `xcat_kdrv` bound to the switch node through the tree (no
`standalone=1`), after which `nosd-xcat` brought the ports up and passed
`verify contract`.

### 6. The armel toolchain: done

`make toolchain ARCH=armel` builds (37 minutes at 4 jobs) and
`make toolchain-test ARCH=armel` passes. The audit found ten VFP instructions,
all in libgcc's unwinder and glibc's setjmp/longjmp and printf, each behind a
`HWCAP_ARM_VFP` test; arch.yml excuses those functions by name, with the
evidence.

On a host where Docker cannot give a container its own network namespace (an
unprivileged LXC), run the container targets with `DOCKER_NETWORK=host`.

### 7. The armel kernel: done

`recipes/linux/config/armel.fragment`, from the 6.12 kernel that has run on the
switch, merged over `mvebu_v5_defconfig` with `common.fragment`. The linux
recipe builds it as the fleet's 6.12.105, and that kernel is the one in the
netboot image that runs the switch. `CONFIG_TMPFS_XATTR` was added after that
build (it silences overlayfs at boot); the package has not been rebuilt with
it.

## Does not stop it working

- **Installing to flash.** It is not known whether this U-Boot has working
  `usb` and `fatload`/`ext2load`. Check at the prompt before designing an
  installer. Until then, TFTP is the only way in.
- **The SysPLD.** It sits on i2c and carries resets (eight on registers
  `0x0a`/`0x0b`, one on GPIO 39), the LEDs and the front button. Its i2c
  address is `?`. A platform HAL driver needs it. The box is fanless, so
  there is no cooling loop to run.
- **The board watchdog** is disarmed at power-on and needs nothing during
  bring-up. The SoC's own watchdog (`marvell,orion-wdt`) is separate.
- **The 98DX part number.** The chip ID cannot give it, because its low bits
  are straps.
- **The management PHY** links at 100 Mb/s. Whether that is the PHY's limit
  or the cabling is `?`.
