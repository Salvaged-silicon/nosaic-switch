# Installing NOSaic on the EX2200-C-12T-2G

**There is no NOSaic image for this switch yet.** The board is `planned`: no
armel toolchain has been built, and the `uboot` backend builds FIT images,
which this firmware cannot boot. This page records the boot path that has
worked for a hand-built mainline kernel. An installer will start from it.

## Before you start

Nothing on this page writes to the switch. The kernel is loaded into RAM over
TFTP and run from there. Junos on the internal flash, both U-Boot banks and
the U-Boot environment are left alone, and a power cycle returns the switch to
Junos.

**Do not `saveenv`.** Every variable below is set for one boot. A saved
environment changes how the switch boots Junos.

Keep the Junos image for this model before experimenting. The internal flash
is old, and on the unit this was mapped on, Junos reports one of its slices
damaged.

## Console

RJ45 console on the front, **9600 8N1**, no flow
control. 9600 is not a typo, and 115200 shows nothing. The Kirkwood BootROM
answers at 115200, but only for `kwboot` recovery.

## Reaching the U-Boot prompt

U-Boot gives a silent one-second autoboot window: no countdown and no prompt
is printed. Press any key repeatedly during power-on. The prompt is `=>`.

The switch has no power button. Cycle it at the outlet.

## Booting a kernel over TFTP

Build a legacy uImage with the device tree appended (see [build.md](build.md)),
put it on a TFTP server reachable from the management port, then at `=>`:

```
setenv ipaddr    <switch address>
setenv netmask   <mask>
setenv gatewayip <gateway>
setenv serverip  <tftp server>
tftpboot 0x2000000 uImage
bootm 0x2000000
```

`netmask` is required. Without it U-Boot assumes a classful /8, decides a
`10.x` server is on-link, never uses the gateway, and the TFTP times out with no
other explanation.

What you should see:

```
Booting Linux on physical CPU 0x0
Linux version 6.12 ...
CPU: Feroceon 88FR131 [56251311] revision 1 (ARMv5TE), cr=0005397f
...
mvebu-soc-id: MVEBU SoC ID=0x6281, Rev=0x2
```

The kernel's command line comes from the device tree. `setenv bootargs` is
ignored by this firmware.

## Recovery

- Power cycle. Nothing above survives it, and the switch boots Junos.
- If U-Boot itself is damaged: the golden bank at SPI offset `0x000000` is
  read-only and still boots, and `kwboot` over the console at 115200 loads a
  U-Boot from the host.

## Not yet possible

- Installing to the internal flash or a USB stick: whether this U-Boot build
  has working `usb` and `fatload`/`ext2load` has not been checked.
- Anything on the front-panel ports. They do not link under NOSaic's own
  initialisation yet. The management port works.
