# EX2200-C-12T-2G: what is left

In the order it has to happen. "Stops it working" items block a switch that
forwards; the rest do not.

## Stops it working

### 1. Front-panel ports: link up, far end unproven

Solved on the EX2200 side (findings/182). Each 88E1540's QSGMII side (page 4)
comes out of reset with in-band auto-negotiation off (register 0 = `0x0140`).
Turning it on (`0x1140`) takes the port MAC status from `0xe000` to `0xe83b`,
Junos's link-up value. With the PHY in loopback, frames cross the MAC in both
directions and the MIB counters count them.

Still open:
- The 7050 at the other end of ge-0/0/0 has not yet shown a frame from us,
  nor we one from it. That is the copper and the far end's configuration, not
  this side as far as the PHY.
- MAC configuration for ports 4–11 (Junos's values were never captured) and the
  two uplinks.
- A clean run of the whole sequence from a cold chip.

### 2. CPU-port transmit: works; receive to the CPU untested

Solved on hardware (findings/181). On a cold chip the DMA engine takes a frame
in 5 ms once three things are set, all of which Marvell's GPL driver sets
itself:

- **TX scheduler:** `0x2870 = 0xff` (fixed priority) or
  `0x2874 = 0xffffffc1` (WRR tokens). At reset it is WRR with parameters that
  never grant a queue.
- **Byte order:** `0x2800 = 0x8000ffc8` (TX swap off, RX swap on) and
  descriptors in host little-endian order.
- **Host decode windows** `0x30c`–`0x34c`, one per DRAM chip-select. Without
  them memory above 256 MB TxErrors.

A FROM_CPU DSA tag (device number 1) sends a frame out a chosen port
(findings/182). Still open: receive into the CPU's RX ring.

### 3. `nosd-xcat`

The datapath provider does not exist. It needs item 1's far end proven, and receive from item 2.

On licensing: Marvell's GPL driver is the usable reference. Code taken from it
belongs in a GPL kernel module (register access, SDMA, interrupts), the way the
7150S has `kmod/fm6000`, with an Apache-2.0 `nosd-xcat` above it. Junos-derived
sequences are an oracle and are not to be written to the chip from this tree.

The chip is 1G L2 with limited L3, so `show caps` will be short, and the
capability model is how the board says so.

### 4. The `uboot` backend needs a legacy-uImage mode

U-Boot 1.1.6 predates FIT. The backend has to emit a legacy uImage: a zImage
with the DTB appended, loaded at `u_boot_load`. It also has to stop relying on
`bootargs`, which this firmware never passes. The command line belongs in the
DTB's `/chosen`.

The initramfs and root filesystem then need a route in: built into the kernel
(`CONFIG_INITRAMFS_SOURCE`, which is how 6.12 was first booted here), or a
second legacy image if this `bootm` takes a ramdisk.

### 5. The device tree cannot be compiled by the image builder

`compileDeviceTree` runs plain `dtc`, and this DTS `#include`s mainline's
Kirkwood dtsi files. Either flatten it into a self-contained tree, as the
AS4610's is, or give the compile a preprocessor and the kernel's include path.

### 6. The armel toolchain

`make toolchain-seed`, `toolchain` and `toolchain-test` with `ARCH=armel`.
The arch file is written and the CPU facts are measured. Whether current gcc
and glibc still build cleanly for ARMv5TE soft-float has not been tried.

### 7. A kernel fragment for armel

`recipes/linux/config/armel.fragment` with the options in
[build.md](build.md), checked against the kernel version the fleet uses.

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
