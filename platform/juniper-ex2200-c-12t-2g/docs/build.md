# Building for the EX2200-C-12T-2G

The generic build is in [docs/BUILDING.md](../../../docs/BUILDING.md). This
page is what is different about this board, and today that is mostly what
does not work yet.

## Toolchain

The CPU is an ARMv5TE with no FPU, so the board needs the `armel`
architecture rather than `armhf`. Neither has been built yet:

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

`mvebu_v5_defconfig` (from the arch file), plus these, which the first
successful boot needed:

```
CONFIG_ARM_APPENDED_DTB=y       U-Boot 1.1.6 cannot pass a device tree
CONFIG_ARM_ATAG_DTB_COMPAT=y
CONFIG_BLK_DEV_INITRD=y
CONFIG_DEVTMPFS_MOUNT=y
CONFIG_DEBUG_LL=y               without it a pre-console failure is silent
CONFIG_DEBUG_MVEBU_UART0_ALTERNATE=y
```

Use `DEBUG_MVEBU_UART0_ALTERNATE`, not `DEBUG_MVEBU_UART0`. The plain option
assumes the bootloader left the internal registers at `0xd0000000`. This
U-Boot leaves them at `0xf1000000`, and the wrong choice crashes the kernel
with no output at all.

There is no `recipes/linux/config/armel.fragment` yet. These belong in it, or
in a board fragment once the build can take one.

## Device tree

[`dts/kirkwood-ex2200-c-12t-2g.dts`](../dts/kirkwood-ex2200-c-12t-2g.dts)
`#include`s mainline's `kirkwood.dtsi` and `kirkwood-6281.dtsi`, so it
compiles with the kernel's include paths:

```
cpp -nostdinc -undef -x assembler-with-cpp \
    -I $LINUX/arch/arm/boot/dts/marvell -I $LINUX/include \
    -I $LINUX/scripts/dtc/include-prefixes \
    kirkwood-ex2200-c-12t-2g.dts | dtc -I dts -O dtb -o ex2200.dtb
```

The image builder runs plain `dtc` with no preprocessor, so it cannot compile
this file as it stands. See [todo.md](todo.md).

The kernel command line is `/chosen/bootargs` in this file, because the
firmware passes none. Changing kernel arguments means rebuilding the DTB.

## The boot image

What the firmware boots, by hand until the backend can make it:

```
cat zImage ex2200.dtb > zImage-dtb
mkimage -A arm -O linux -T kernel -C none \
        -a 0x01000000 -e 0x01000000 -d zImage-dtb uImage
```

`make image BOARD=juniper-ex2200-c-12t-2g` would build a FIT, and this U-Boot
cannot load a FIT.
