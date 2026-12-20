# Installing NOSaic on the EX2200-C-12T-2G

**NOSaic runs on this switch from RAM; it does not install yet.** The board
is in `bringup`: a RAM-boot image TFTP-boots, comes up, and forwards on its
front-panel ports, and is gone at the next power cycle. This page is how to
run it.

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

## Booting NOSaic over TFTP

Build the RAM-boot image:

```
make netboot BOARD=juniper-ex2200-c-12t-2g
```

Its `netboot/` directory holds a pair from one build, and
`uboot-commands.txt` with the commands for it:

- `NOSaic-<version>-juniper-ex2200-c-12t-2g-ramboot.uImage`, the kernel with
  the device tree appended;
- `NOSaic-<version>-juniper-ex2200-c-12t-2g-ramboot.initramfs`, the whole root
  filesystem.

Put both on a TFTP server reachable from the management port, then at `=>`:

```
setenv ipaddr    <switch address>
setenv netmask   <mask>
setenv gatewayip <gateway>
setenv serverip  <tftp server>
tftpboot 0x02000000 NOSaic-<version>-juniper-ex2200-c-12t-2g-ramboot.uImage
tftpboot 0x04000000 NOSaic-<version>-juniper-ex2200-c-12t-2g-ramboot.initramfs
bootm 0x02000000
```

Load both files from the same build. The device tree inside the uImage names
where the initramfs is and how long it is, so an initramfs from another build
unpacks wrong.

`netmask` is required. Without it U-Boot assumes a classful /8, decides a
`10.x` server is on-link, never uses the gateway, and the TFTP times out with no
other explanation.

This U-Boot's TFTP is slow: several minutes for the two files over the
management port. It then boots in under half a minute:

```
NOSAIC-INITRAMFS booting from RAM, no partitions used
NOSAIC-INITRAMFS overlay assembled (persistent=no)
NOSAIC-S6 init rc=0
nosaic login:
```

Log in as `admin`; there is no password. The front-panel ports come up on their
own within about 20 seconds (`nosaic show ports`). The kernel's command line
comes from the device tree; `setenv bootargs` is ignored by this firmware.

## Recovery

- Power cycle. Nothing above survives it, and the switch boots Junos.
- If U-Boot itself is damaged: the golden bank at SPI offset `0x000000` is
  read-only and still boots, and `kwboot` over the console at 115200 loads a
  U-Boot from the host.

## Not yet possible

- Installing to the internal flash or a USB stick: whether this U-Boot build
  has working `usb` and `fatload`/`ext2load` has not been checked.
- Keeping anything across a power cycle. The image runs from RAM, and
  configuration and a password set on it are lost with it.
