# Building for the EX2200-C-12T-2G

The generic build is in [docs/BUILDING.md](../../../docs/BUILDING.md). This
page is what is different about this board, and today that is mostly what
does not work yet.

## Toolchain

The CPU is an ARMv5TE with no FPU, so the board needs the `armel`
architecture rather than `armhf`. The defconfig is seeded
(`bootstrap/configs/armel.defconfig`), and the toolchain builds and passes its test:

```
make toolchain-seed ARCH=armel
make toolchain ARCH=armel
make toolchain-test ARCH=armel
```

`toolchain-test` runs the instruction audit in
[`arch/armel/arch.yml`](../../../arch/armel/arch.yml). It should come back clean
apart from instructions behind a runtime check, which that file explains.

The Go CLI builds with `GOARCH=arm GOARM=5`, set from the arch file. A CLI
built with the default `GOARM=7` looks fine under `qemu-arm` and is an illegal
instruction on the switch.

## Kernel

`mvebu_v5_defconfig` (from the arch file), plus
[`recipes/linux/config/armel.fragment`](../../../recipes/linux/config/armel.fragment),
which carries what this board needs with the reason for each line:
`ARM_APPENDED_DTB`, `ARM_ATAG_DTB_COMPAT`, and `DEBUG_LL` with
`DEBUG_MVEBU_UART0_ALTERNATE`, among others. Use `DEBUG_MVEBU_UART0_ALTERNATE`,
not `DEBUG_MVEBU_UART0`. The plain option assumes the bootloader left the
internal registers at `0xd0000000`. This U-Boot leaves them at `0xf1000000`,
and the wrong choice crashes the kernel with no output at all.

Merged over the 6.12 defconfig with `common.fragment`, every symbol either
fragment asks for takes effect (Kirkwood has PCIe, so the common fragment's
PCI entries stay).

## Device tree

[`dts/kirkwood-ex2200-c-12t-2g.dts`](../dts/kirkwood-ex2200-c-12t-2g.dts) is
flattened: mainline's `kirkwood.dtsi` and `kirkwood-6281.dtsi` are inlined, so
the image builder's plain `dtc` compiles it. The file says how it was made and
that the result is the same DTB the preprocessed original gives.

The kernel command line is `/chosen/bootargs`, because the firmware passes
none. The image builder writes it there (console plus `kernel_params`) when it
builds the boot image, so changing kernel arguments means rebuilding the image,
not editing the tree.

## The boot image

`board.yml` sets `u_boot_image: legacy`, so the `uboot` backend builds two
files, a pair from one build:

- `NOSaic-<version>-juniper-ex2200-c-12t-2g.uImage`: the zImage with the tree
  appended, as a legacy uImage loaded at `0x01000000`;
- `NOSaic-<version>-juniper-ex2200-c-12t-2g.initramfs`: loaded to
  `0x04000000`, which the appended tree names, with its size, in `/chosen`.

`uboot-commands.txt` beside them has the commands to load both over TFTP. The
route is proven on the switch with the 6.12 rescue kernel; a NOSaic image has
not yet been built for it.
