# Building for the EX2200-C-12T-2G

The generic build, including what it needs from the host and what it costs, is
in [docs/BUILDING.md](../../../docs/BUILDING.md). This page covers what is
specific to this board: the targets to run, what each one produces and why,
and how to check the result before it goes near a switch.

- [In short](#in-short)
- [The pieces](#the-pieces): toolchain, kernel, device tree, packages, the
  datapath
- [What `make image` produces](#what-make-image-produces): the installable
  build
- [What `make netboot` produces](#what-make-netboot-produces): the RAM-boot
  build
- [How the boot partition is laid out, and why](#how-the-boot-partition-is-laid-out-and-why)
- [Checking a build before using it](#checking-a-build-before-using-it)
- [Changing things](#changing-things)
- [When a build fails](#when-a-build-fails)

## In short

From a NOSaic checkout, on an x86_64 Linux host with Docker:

```
make builder                                    # the pinned build container, once
make toolchain ARCH=armel                       # the cross toolchain, once
make packages  ARCH=armel PROFILE=minimal       # every package the image needs
make image     BOARD=juniper-ex2200-c-12t-2g    # the installable disk image
make netboot   BOARD=juniper-ex2200-c-12t-2g    # the RAM-boot pair the installer runs from
```

Everything runs inside the builder container. The first full build takes hours
(the toolchain, the kernel, glibc and FRR, all for a 32-bit ARMv5). After that,
`make image` with nothing changed takes a couple of minutes. If Docker on
the host can't create a private network namespace, add
`DOCKER_NETWORK=host` (see BUILDING.md). `CPUS`, `MEMORY` and `JOBS` limit
what the build may use.

[install.md](install.md) uses both builds: `make netboot` for the system the
installer runs on, and `make image` for what it installs.

## The pieces

### Toolchain: `armel`

The CPU is a Marvell Feroceon (Sheeva) core: ARMv5TE, no FPU, no NEON, no
ARMv6 or v7 instructions. So the board uses the `armel` architecture
(soft-float EABI, `-march=armv5te`), not `armhf`, which needs an ARMv7 with
VFP. [`arch/armel/arch.yml`](../../../arch/armel/arch.yml) defines it, and
`bootstrap/configs/armel.defconfig` is the crosstool-NG configuration:

```
make toolchain-seed ARCH=armel     # only to regenerate the defconfig from upstream
make toolchain      ARCH=armel
make toolchain-test ARCH=armel
```

`toolchain-test` builds test programs and audits their instructions against
the list in `arch.yml`. It should come back clean, apart from instructions
behind a runtime check, which that file explains.

The Go CLI is built with `GOARCH=arm GOARM=5`, set from the arch file. A CLI
built with Go's default `GOARM=7` runs under `qemu-arm` and is an illegal
instruction on the switch.

### Kernel

Linux 6.12 (the `linux` recipe), from `mvebu_v5_defconfig` (named in the arch
file), with two fragments merged over it:

- [`recipes/linux/config/common.fragment`](../../../recipes/linux/config/common.fragment):
  what every NOSaic kernel needs (overlayfs, squashfs, ext4, the multipath
  routing ECMP needs, and so on).
- [`recipes/linux/config/armel.fragment`](../../../recipes/linux/config/armel.fragment):
  what this board needs, with the reason for each line. The ones that matter:
  - `ARM_APPENDED_DTB` and `ARM_ATAG_DTB_COMPAT`: the firmware has no device
    tree support, so the tree is appended to the zImage, and the kernel merges
    in the memory size the firmware passes as ATAGs.
  - `DEBUG_LL` with `DEBUG_MVEBU_UART0_ALTERNATE`, not `DEBUG_MVEBU_UART0`. The
    plain option assumes the bootloader left the SoC's internal registers at
    `0xd0000000`. This U-Boot leaves them at `0xf1000000`, and the wrong
    choice crashes the kernel before it prints anything.
  - `USB_EHCI_HCD_ORION` and `USB_STORAGE`, built in: both disks are USB, and
    the initramfs needs them before it can load a module from anywhere.

Every symbol either fragment asks for takes effect in the merged config. The
88F6281 has a PCIe controller, unused on this board, so the common fragment's
PCI entries are harmless and stay.

### Device tree

[`dts/kirkwood-ex2200-c-12t-2g.dts`](../dts/kirkwood-ex2200-c-12t-2g.dts) is
flattened: mainline's `kirkwood.dtsi` and `kirkwood-6281.dtsi` are inlined, so
the image builder's plain `dtc` compiles it without the kernel's preprocessor.
The file says how it was made, and that the result matches the DTB the
preprocessed original gives. The board-specific nodes:

- the switch core on the internal bus (`marvell,prestera-xcat`: mbus window
  0x0c/0x00, 64 MB at `0xf4000000`, IRQ 113), which `xcat-kdrv` binds;
- the management Ethernet: the SoC's own GbE MAC (`mv643xx_eth`, port 0) and
  its PHY;
- the console UART at 9600.

The image builder fills in `/chosen` itself at build time:

- `bootargs`: the console and the board's `kernel_params`, because this
  firmware passes no command line.
- `linux,initrd-start` and `linux,initrd-end`: `0x04000000` and that address
  plus this build's initramfs length, because this firmware doesn't pass the
  initramfs either.

So **the kernel and the initramfs are a pair**: the tree inside one build's
kernel names the exact length of that build's initramfs. Changing kernel
arguments means rebuilding the image, not editing the tree.

### Packages

`profile: minimal` in `board.yml`: s6 and s6-rc for init, BusyBox, doas
(with a `sudo` shim), dropbear, FRR, the Go CLI (`nosaic`), and the datapath.
Each is a recipe under [`recipes/`](../../../recipes/). `make packages
ARCH=armel PROFILE=minimal` builds them in dependency order, and the image
builder refuses to use a package whose sources are newer than its build
(BUILDING.md, "refuses to ship a stale binary").

### The datapath: `xcat-kdrv` and `nosd-xcat`

Two recipes, split along the licence line:

| recipe | what it is | licence | source |
|---|---|---|---|
| `xcat-kdrv` | kernel module, `/dev/xcat`: the paged window onto the switch core, the SMI bus to the PHYs, the chip bring-up tables, the CPU port's SDMA rings and DSA tags | GPL-2.0 | [`kmod/xcat/`](../../../kmod/xcat/) |
| `nosd-xcat` | the datapath daemon: port and PHY policy, one Linux interface per front-panel port, routes and next hops into the chip, LLDP, the `/run/nosd.sock` contract the CLI talks to | Apache-2.0 | [`datapath/xcat/`](../../../datapath/xcat/) |

No vendor SDK is involved. The register usage in `xcat-kdrv` comes from
Marvell's GPL Prestera HAL and mainline Linux. Everything `nosd-xcat` programs
was measured on the switch.
[architecture.md](architecture.md) explains how the two fit together.
`xcat-kdrv` is built against the exact kernel of the image, so a kernel change
rebuilds it.

## What `make image` produces

`make image BOARD=juniper-ex2200-c-12t-2g` builds the installable system. In
`out/images/juniper-ex2200-c-12t-2g/` (sizes from the build these docs were
checked against):

| file | size | what |
|---|---|---|
| `rootfs.sqsh` | 34 MiB | the root filesystem (squashfs). Also what `nosaic upgrade install` takes. |
| `NOSaic-<v>-<board>.uImage` | 6.2 MiB | kernel zImage + appended device tree, as a legacy uImage (load and entry `0x01000000`) |
| `NOSaic-<v>-<board>.initramfs` | 1.1 MiB | the installed system's initramfs: finds the data partition, picks the slot, mounts it with an overlay |
| `disk.img` | 936 MiB | the whole disk: partition table and all four partitions |
| `install/NOSaic-<v>-<board>-disk.img.gz` | 42 MiB | `disk.img`, compressed, which is what is downloaded |
| `install/install.sh` | | the installer, with this build's image name, size and checksums written in |
| `install/uboot-install.txt` | | the U-Boot commands for this build |
| `install/SHA256SUMS` | | the compressed image's checksum (`install.sh` also carries the uncompressed one) |
| `uboot-commands.txt`, `vmlinuz`, `*.dtb`, `initramfs.cpio.gz` | | intermediates, kept for debugging |

The disk (`board.yml`: `partition_table: dos`, `fit_mib: 32`, `slot_mib:
192`, `data_mib: 512`), as `fdisk -l disk.img` shows it:

```
Device     Start     End Sectors  Size Id Type
disk.img1   2048   67583   65536   32M 83 Linux     boot: kernel uImage, initramfs at +16 MiB (raw)
disk.img2  67584  460799  393216  192M 83 Linux     slot A: squashfs
disk.img3 460800  854015  393216  192M 83 Linux     slot B: empty until the first upgrade
disk.img4 854016 1916927 1062912  519M 83 Linux     data: ext4, label nosaic-data
```

936 MiB in all: the data partition takes `data_mib` plus whatever is left
over to the end of the image. That fits the 1000 MiB internal flash with room
to spare. The sizes are set by that flash, not by the stick: a larger USB
stick gets the same layout, and the rest of it stays unpartitioned.

Slot B is empty until the first `nosaic upgrade install`. The data partition
is formatted by the image builder and carries the slot state (`active a`) from
the start.

## What `make netboot` produces

`make netboot BOARD=juniper-ex2200-c-12t-2g` builds the same system to run
from RAM, with no disk at all. In `out/images/juniper-ex2200-c-12t-2g/netboot/`:

| file | size | what |
|---|---|---|
| `NOSaic-<v>-<board>-ramboot.uImage` | 6.2 MiB | the same kernel, with a device tree naming this initramfs |
| `NOSaic-<v>-<board>-ramboot.initramfs` | 35 MiB | the initramfs **with the whole root filesystem inside it** |
| `uboot-commands.txt` | | the TFTP commands for this pair |

It is a complete NOSaic: ports, routing, the CLI. Nothing is mounted from a
disk, and everything is lost at power-off. It is how a build is tried on a
switch without changing it, and it is what `install.sh` runs on, because the
disk being written can't be in use.

Load it only to the addresses in `uboot-commands.txt`: the uImage at
`0x02000000`, the initramfs at `0x04000000`. 35 MiB over this U-Boot's TFTP
takes a few minutes.

Don't mix the two builds' files: an installable kernel with the RAM-boot
initramfs, or the other way round, stops after `Starting kernel ...` with no
output (see [the device tree](#device-tree)).

## How the boot partition is laid out, and why

The only commands this firmware (Juniper's U-Boot 1.1.6) has for a disk are:

- `usbboot <addr> <dev>:<part>`: reads the uImage at the very start of a DOS
  partition, and sizes the read from the uImage header. It doesn't look at
  the partition type.
- `usb read <addr> <block> <count>`: reads raw 512-byte blocks. The block and
  count are **hexadecimal**, whether written with `0x` or not.

It has no `fatload`, `ext2load` or `fatls`, so it can't read a file from any
filesystem. Partition 1 is therefore raw: the image builder writes the kernel
uImage at its first byte, and the initramfs at exactly half way, 16 MiB in
(`fit_mib / 2`). The boot command loads the kernel with `usbboot`, and the
initramfs with a `usb read` of the whole second half:

```
usb read 0x04000000 0x8800 0x8000
#                   |      |
#                   |      0x8000 blocks = 16 MiB, the whole second half
#                   0x800 (partition 1's first block, 2048)
#                   + 0x8000 (16 MiB in) = 0x8800
```

Reading the whole half rather than the initramfs's exact length is
deliberate. The command typed into U-Boot doesn't change from one build to
the next, so reinstalling a newer build needs no U-Boot changes. The kernel
learns the real length from its device tree, and the rest of the read is
ignored.

The build refuses a kernel or initramfs larger than its half
(`raise fit_mib`). Today they use 6.2 of 16 MiB and 1.1 of 16 MiB.

The boot command itself is generated rather than written in `board.yml` (a
board that sets `u_boot_nos_bootcmd` with `u_boot_image: legacy` is refused).
`u_boot_nos_bootvar: bootcmd.prior` tells the builder which variable to put
it in, because this firmware rebuilds `bootcmd` at every boot.
[hardware.md](hardware.md#boot-chain) has the measurements behind each of
these choices.

## Checking a build before using it

Without the switch:

```
make test                                   # unit tests, including the install layout
make vet
```

`internal/boot` has the tests for this board's boot image: that the kernel
and initramfs land at the offsets the boot command reads, that the
compressed image decompresses to the disk, that `install.sh` carries this
build's checksums, and that a kernel too big for its half is refused.

On the build host, after `make image`:

```
cd out/images/juniper-ex2200-c-12t-2g
(cd install && sha256sum -c SHA256SUMS)
mkimage -l NOSaic-*-juniper-ex2200-c-12t-2g.uImage
fdisk -l disk.img
```

`sha256sum` should say `OK`. `mkimage -l` should show `Image Type: ARM Linux
Kernel Image (uncompressed)` with load address and entry point `01000000`.
`fdisk -l` should match the table above.

To check that partition 1 holds what the boot command will read:

```
U=$(ls NOSaic-*-juniper-ex2200-c-12t-2g.uImage); I=$(ls NOSaic-*-juniper-ex2200-c-12t-2g.initramfs)
cmp <(dd if=disk.img bs=512 skip=2048 count=$(( $(stat -c%s $U) / 512 )) 2>/dev/null) \
    <(head -c $(( $(stat -c%s $U) / 512 * 512 )) $U) && echo kernel OK
cmp <(dd if=disk.img bs=512 skip=$((0x8800)) count=$(( $(stat -c%s $I) / 512 )) 2>/dev/null) \
    <(head -c $(( $(stat -c%s $I) / 512 * 512 )) $I) && echo initramfs OK
```

There is no QEMU target for this board. QEMU has no Kirkwood with this switch
core, so the real check is the RAM boot
([install.md](install.md#trying-nosaic-without-installing)).

## Changing things

| to change | edit | then |
|---|---|---|
| the kernel command line | `kernel_params` in `board.yml` | `make image` and `make netboot`; reinstall (the kernel is in partition 1) |
| a kernel option | `recipes/linux/config/armel.fragment` (with the reason) | rebuild `linux` and `xcat-kdrv`, then reinstall |
| partition sizes | `fit_mib`, `slot_mib`, `data_mib` in `board.yml` | `make image`; reinstall. Keep the total under 1000 MiB if it must fit the internal flash. Changing `fit_mib` changes the `usb read` numbers, so the U-Boot variables must be retyped from the new `uboot-install.txt`. |
| the datapath | `datapath/xcat/`, `kmod/xcat/` | rebuild `nosd-xcat` / `xcat-kdrv`, `make image`, then `nosaic upgrade install rootfs.sqsh`: no reinstall |
| front-panel port names | `config/ports.conf` | as the datapath |
| userspace anything | its recipe | `make image`, then upgrade with `rootfs.sqsh` |

A change outside partition 1 (everything except the kernel, its device tree
and the initramfs) doesn't need a reinstall. `rootfs.sqsh` through
`nosaic upgrade install` replaces it, with rollback if it doesn't come up.
The `xcat-kdrv` module lives in the root filesystem, so it upgrades this way
too, as long as the kernel is unchanged.

## When a build fails

**`refusing to build` with a list of stale packages**: a package's recipe or
sources changed since it was built. Rebuild the ones it names (`make pkg
PKG=<name> ARCH=armel`), or all of them with `make packages ARCH=armel
PROFILE=minimal`.

**`... raise fit_mib`**: the kernel or initramfs has grown past 16 MiB. Raise
`fit_mib` in `board.yml` and retype the U-Boot variables from the new
`uboot-install.txt`.

**`u_boot_nos_bootcmd ...` refused for a legacy board**: remove it from
`board.yml`. The command is built from the layout.

**The kernel builds but the switch prints nothing after `Starting kernel`**:
first suspect a kernel and initramfs from two different builds (see above).
Otherwise, a kernel config without `DEBUG_MVEBU_UART0_ALTERNATE` or
`ARM_APPENDED_DTB`. Compare `zcat /proc/config.gz` on a working build with the
new one.

**`Illegal instruction` on the switch, for a binary that ran under
`qemu-arm`**: something was built for ARMv7. Run
`make toolchain-test ARCH=armel`, and check the Go build has `GOARM=5`.
