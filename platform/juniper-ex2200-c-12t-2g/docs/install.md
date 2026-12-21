# Installing NOSaic on the EX2200-C-12T-2G

This page takes a switch running Junos to one that boots NOSaic from its own
disk, and back again. It assumes a console cable, a Linux host on the same
network as the management port, and the build outputs from
[build.md](build.md). Every command is given in full with the output it
should produce, so a step that went wrong is visible at that step.

- [Before you start](#before-you-start): what is destroyed, what isn't, and
  which disk
- [What you need](#what-you-need)
- [The two disks](#the-two-disks): internal flash and USB, and how each piece
  of software numbers them
- [Install to the internal flash](#install-to-the-internal-flash): the normal
  install
- [Install to a USB stick instead](#install-to-a-usb-stick-instead)
- [First boot](#first-boot), [Upgrading](#upgrading)
- [Trying NOSaic without installing](#trying-nosaic-without-installing)
- [Going back to Junos](#going-back-to-junos)
- [When it does not work](#when-it-does-not-work)

## Before you start

**An install erases one disk completely.** Every partition on the disk you
install to is replaced by NOSaic's four. On the internal flash that means
Junos is gone, along with its configuration and its recovery slices.

**What an install does not touch:**

- The 8 MB SPI NOR flash: both U-Boot banks and Juniper's loaders. U-Boot is
  not replaced. NOSaic boots through the U-Boot already on the switch.
- The other disk. Installing to a USB stick leaves Junos on the internal
  flash, and it stays bootable.
- Anything in the U-Boot environment except three variables you set yourself
  at the end (`nos_dev`, `nos_boot`, `bootcmd.prior`), which are easy to remove
  again. Junos's own boot command stays in place behind them as the
  fallback.

**Check the internal flash before trusting it.** This is a 2010s-era 1 GB USB
flash module, and on the unit this port was developed on it is failing: Junos
reported one of its slices damaged. If yours is suspect, install to a USB
stick instead. That install is the one that has been run end to end on
hardware (see the note under [the flash install](#install-to-the-internal-flash)).

**Keep a way back.** Before replacing Junos, either keep a Junos install image
for this model (from Juniper, with a support contract), or take a raw image
of the internal flash first. [Step 3](#3-optional-image-the-internal-flash-first)
shows how, from NOSaic itself, without writing anything.

## What you need

| | |
|---|---|
| Console | the RJ45 console port on the front panel, with an RJ45-to-serial console cable (Cisco-style pinout). **9600 baud**, 8N1, no flow control. 115200 shows nothing. The front panel also has a USB console port; only the RJ45 one was used for this page. |
| Power | The switch has no power switch. You power-cycle it at the outlet, so a switched PDU makes this much easier. |
| Network | the dedicated management Ethernet port (`me0` under Junos, `eth0` under NOSaic, not one of the twelve switch ports) cabled to a network your host can reach. |
| A host with | a TFTP server (for the RAM image U-Boot loads) and an HTTP server (for the disk image the installer fetches). Any will do; examples below use `in.tftpd` and `python3 -m http.server`. |
| Build outputs | from one checkout, `make netboot` and `make image` (see [build.md](build.md)): the RAM-boot pair and the `install/` directory. |
| For a USB install | a USB stick of at least 1 GB, in the USB port on the front panel. Everything on it is erased. |

The RAM-boot image and the install image don't have to come from the same
build. The RAM image only runs the installer.

## The two disks

The switch has two USB mass-storage devices, and three pieces of software
number them three ways:

| disk | U-Boot (`usb storage`) | Linux | holds |
|---|---|---|---|
| internal 1 GB flash (an ST72682 USB controller, 2,048,000 sectors) | **device 0** | `/dev/sda` | Junos, as shipped |
| a stick in the front USB port | **device 1** | `/dev/sdb` | whatever you put there |

U-Boot numbers USB storage devices in the order its scan finds them, and
the internal flash comes first. **Check this on your own switch before you
install**, because the boot command names the device number. At the U-Boot
prompt:

```
=> usb reset
(Re)start USB...
USB:   scanning bus for devices... 4 USB Device(s) found
       scanning bus for storage devices... 2 Storage Device(s) found
=> usb storage
  Device 0: Vendor: ST       Prod.: ST72682          Rev: 2.10
            Type: Removable Hard Disk
            Capacity: 1000.0 MB = 0.9 GB (2048000 x 512)
  Device 1: Vendor: SanDisk Prod.: Cruzer Glide Rev: 1.00
            Type: Removable Hard Disk
            Capacity: 29952.0 MB = 29.2 GB (61341696 x 512)
```

Under Linux, `cat /sys/block/sda/device/model /sys/block/sdb/device/model`
says which is which (`ST72682` and the stick's own model).

What NOSaic puts on the disk (DOS partition table; 936 MiB, so it fits the
1000 MiB internal flash):

| partition | size | contents | read by |
|---|---|---|---|
| 1 | 32 MiB, raw (no filesystem) | the kernel uImage at its start; the initramfs 16 MiB in | U-Boot, with `usbboot` and `usb read` |
| 2 | 192 MiB | root filesystem slot A (squashfs) | the initramfs |
| 3 | 192 MiB | root filesystem slot B, empty until the first upgrade | the initramfs |
| 4 | 512 MiB, ext4, label `nosaic-data` | configuration, passwords, logs, slot state, each slot's writable overlay | the initramfs and the running system |

Why it is laid out this way: this U-Boot cannot read files, from FAT or from
ext2, so the kernel and initramfs have to sit at known blocks it can read
raw. [hardware.md](hardware.md#boot-chain) has the details.

## Install to the internal flash

> **Status.** These steps install the same disk image, the same way, as the
> [USB install](#install-to-a-usb-stick-instead), which has been run end to end
> on hardware: installed from the RAM image, booted unattended from a power
> cut, upgraded A to B and rolled back. The only differences here are the
> target, `/dev/sda`, and `nos_dev 0`. The flash install has not yet been run
> on the unit this port was developed on, because that unit's internal flash
> is failing and needs a separate test. Until it has run, expect to be the
> first.

### 1. Build

On the build host, in a NOSaic checkout:

```
make netboot BOARD=juniper-ex2200-c-12t-2g
make image   BOARD=juniper-ex2200-c-12t-2g
```

Building from nothing takes hours (the toolchain, the kernel, FRR);
[build.md](build.md) has the details. The outputs are under
`out/images/juniper-ex2200-c-12t-2g/`:

```
netboot/NOSaic-<version>-juniper-ex2200-c-12t-2g-ramboot.uImage      6.2 MiB
netboot/NOSaic-<version>-juniper-ex2200-c-12t-2g-ramboot.initramfs    35 MiB
netboot/uboot-commands.txt
install/NOSaic-<version>-juniper-ex2200-c-12t-2g-disk.img.gz          42 MiB
install/install.sh
install/uboot-install.txt
install/SHA256SUMS
```

### 2. Serve the files

Put the two `netboot/` files where your TFTP server serves them, and serve
`install/` over HTTP:

```
sudo cp out/images/juniper-ex2200-c-12t-2g/netboot/*.uImage \
        out/images/juniper-ex2200-c-12t-2g/netboot/*.initramfs /srv/tftp/
cd out/images/juniper-ex2200-c-12t-2g/install
python3 -m http.server 8000
```

Check from another shell that the bundle is reachable:
`curl -sI http://<host>:8000/install.sh` should return `200 OK`.

### 3. Optional: image the internal flash first

If you want Junos back later and have no Junos install image, take a copy of
the whole flash now. This needs NOSaic running from RAM (do
[step 4](#4-reach-the-u-boot-prompt) and [step 5](#5-boot-the-installer-from-ram)
first, then come back here). It only reads the flash.

On the host, listen:

```
nc -l <host-ip> 9000 > ex2200-internal-flash.img.gz
```

On the switch:

```
doas sh -c 'dd if=/dev/sda bs=1M' | gzip -1 | nc <host-ip> 9000
```

1000 MiB through the switch's CPU and its 100 Mb/s management port takes
around 25 minutes. Run it in the foreground. A pipeline backgrounded from the
console dies when the console session ends. Check the result on the host with
`gzip -t ex2200-internal-flash.img.gz`.

### 4. Reach the U-Boot prompt

Connect the console at 9600 8N1 and power-cycle the switch. U-Boot prints its
banner and scans USB, then gives a **one-second, silent** chance to stop:
no countdown and no "press a key" message. Press any key repeatedly from the
moment power is applied. The prompt is `=>`:

```
U-Boot 1.1.6 (Apr  4 2013 - 10:33:10)
Board: EX2200-C-12T-2G 4.11
...
USB:   scanning bus for devices... 4 USB Device(s) found
       scanning bus for storage devices... 2 Storage Device(s) found
=>
```

If you see `ELF file is 32 bit` and `FreeBSD/arm U-Boot loader`, you were too
late: the Junos loader is running. Power-cycle and try again. (At the loader's
`Hit [Enter] to boot immediately, or space bar for command prompt` you can
press space and type `reboot`, which comes back round to U-Boot without
starting Junos.)

Save the environment as it is now, so it can be put back exactly. At the
prompt, `printenv`, and copy the output somewhere off the switch. The lines that
matter:

```
bootcmd=bootelf $loadaddr
bootdelay=1
loadaddr=0xf8180000
```

### 5. Boot the installer from RAM

At `=>`, with the switch's management address, mask, gateway and your TFTP
server:

```
setenv ipaddr    <switch-ip>
setenv netmask   <netmask>
setenv gatewayip <gateway>
setenv serverip  <tftp-server>
tftpboot 0x02000000 NOSaic-<version>-juniper-ex2200-c-12t-2g-ramboot.uImage
tftpboot 0x04000000 NOSaic-<version>-juniper-ex2200-c-12t-2g-ramboot.initramfs
bootm 0x02000000
```

- **Set `netmask`** even if the server is on the same subnet. Without it,
  this U-Boot assumes a classful /8, decides a 10.x server is on-link, never
  uses the gateway, and the TFTP times out with no other explanation.
- **Don't `saveenv` here.** Nothing in this step needs to survive a reboot.
- **Load both files to exactly these addresses.** The device tree inside the
  uImage names 0x04000000, and the initramfs's exact length, as where the
  initramfs is.
- **Expect TFTP to be slow:** a few minutes for the two files.

It then boots in under half a minute:

```
## Booting image at 02000000 ...
   Image Name:   NOSaic <version>
   Verifying Checksum ... OK
Starting kernel ...
Booting Linux on physical CPU 0x0
...
NOSAIC-INITRAMFS booting from RAM, no partitions used
NOSAIC-INITRAMFS overlay assembled (persistent=no)
NOSAIC-S6 init rc=0
nosaic login:
```

Log in as `admin`. There is no password. Nothing on either disk is mounted:
`mount | grep /dev/sd` prints nothing.

### 6. Give the RAM system a management address

The RAM image has no saved configuration, so set the address by hand
(`/sbin/ip`, because `admin`'s PATH has no `/sbin`):

```
doas /sbin/ip link set eth0 up
doas /sbin/ip addr add <switch-ip>/<prefix> dev eth0
doas /sbin/ip route add default via <gateway>
```

The link comes up at 100 Mb/s:
`mv643xx_eth_port mv643xx_eth_port.0 eth0: link up, 100 Mb/s, full duplex`.

### 7. Write the disk

Fetch the installer and run it against the internal flash:

```
cd /tmp
wget http://<host>:8000/install.sh
doas sh install.sh /dev/sda http://<host>:8000
```

It shows the target and asks you to type its name:

```
target:  /dev/sda, ST       ST72682         , 1000 MiB
image:   NOSaic-<version>-juniper-ex2200-c-12t-2g-disk.img.gz, 936 MiB written
everything on /dev/sda will be erased. Type the disk name (/dev/sda) to go on: /dev/sda
fetching http://<host>:8000/NOSaic-<version>-juniper-ex2200-c-12t-2g-disk.img.gz
download checked
writing /dev/sda (a few minutes over USB)
written and read back: checksum matches
 sda: sda1 sda2 sda3 sda4
```

What it does:
- Refuses a disk with anything mounted from it, a partition instead of a
  whole disk, or a disk smaller than the image.
- Downloads the compressed image to RAM first, and checks its SHA-256 before
  it touches the disk.
- Writes the disk, then reads it back from the device (not the cache) and
  checks it against the uncompressed image's SHA-256.
- Prints the U-Boot commands for the next step.

If any check fails it stops and says so. A failure before "writing" has
changed nothing.

The whole step takes about 10 minutes: 42 MiB downloaded, 936 MiB written,
936 MiB read back.

### 8. Point U-Boot at the disk

Power-cycle, stop at `=>` as in [step 4](#4-reach-the-u-boot-prompt), and type
the commands `install.sh` printed (they are also in `install/uboot-install.txt`).
For the internal flash, `nos_dev` is **0**:

```
setenv nos_dev 0
setenv nos_boot 'usb reset; usb dev ${nos_dev}; usbboot 0x02000000 ${nos_dev}:1 && usb read 0x04000000 0x8800 0x8000 && bootm 0x02000000'
setenv bootcmd.prior 'run nos_boot'
saveenv
```

Type the `nos_boot` line exactly. The single quotes keep `${nos_dev}` from
being expanded until boot time. Check it:

```
=> printenv nos_boot
nos_boot=usb reset; usb dev ${nos_dev}; usbboot 0x02000000 ${nos_dev}:1 && usb read 0x04000000 0x8800 0x8000 && bootm 0x02000000
=> saveenv
Saving Environment to Flash...
Un-Protected 1 sectors
Erasing Flash...Erased 1 sectors
Writing to Flash... done
Protected 1 sectors
```

What each part does:

- `usbboot 0x02000000 0:1` loads the kernel uImage from the start of
  partition 1 and sizes the read from the uImage's own header.
- `usb read 0x04000000 0x8800 0x8000` reads the initramfs: 0x8000 blocks
  (16 MiB, the whole second half of partition 1) starting at block 0x8800.
  **Both numbers are hexadecimal.** This U-Boot parses `usb read`'s arguments
  as hex whether or not they say so.
- `bootm` boots the kernel, which finds the initramfs where its device tree
  says.
- **`bootcmd.prior`, not `bootcmd`.** Juniper's U-Boot rebuilds `bootcmd` at
  every boot as `<bootcmd.prior>; bootelf $loadaddr`, so a `bootcmd` you save
  is back to `bootelf $loadaddr` at the next power-on, and Junos boots with no
  error. `bootcmd.prior` is the hook it keeps. If anything in `nos_boot` fails
  (no disk, a bad image), `&&` stops the chain and `bootelf $loadaddr` runs
  after it: the switch falls back to the Junos loader.

### 9. Boot it

Power-cycle and press nothing:

```
U-Boot 1.1.6 (Apr  4 2013 - 10:33:10)
...
(Re)start USB...
USB:   scanning bus for devices... 4 USB Device(s) found
       scanning bus for storage devices... 2 Storage Device(s) found
Loading from USB device 0, partition 1: ...
   Image Name:   NOSaic <version>
USB read: device 0 block # 34816, count 32768 ... 32768 blocks read: OK
## Booting image at 02000000 ...
Starting kernel ...
...
NOSAIC-INITRAMFS data partition mounted (/dev/sda4)
NOSAIC-INITRAMFS slot state on the data partition
NOSAIC-INITRAMFS slot a (/dev/sda2)
NOSAIC-INITRAMFS image mounted
NOSAIC-BOOT-SLOT a
NOSAIC-INITRAMFS overlay assembled (persistent=yes)
NOSAIC-S6 init rc=0
nosaic login:
```

From power-on to `nosaic login:` takes about a minute. Then go to
[First boot](#first-boot).

## Install to a USB stick instead

The same image and installer, written to a stick in the front USB port. Junos
stays on the internal flash, untouched and still bootable. This is the
install that has been run on hardware, start to finish:

1. Steps 1 to 6 above, unchanged. Leave out step 3: the internal flash isn't
   touched. Plug the stick in before powering on.
2. Check which Linux disk is the stick. Its model is not `ST72682`:

   ```
   $ cat /sys/block/sdb/device/vendor /sys/block/sdb/device/model
   SanDisk
   Cruzer Glide
   ```

3. Write it. The target is `/dev/sdb`:

   ```
   doas sh install.sh /dev/sdb http://<host>:8000
   ```

   ```
   target:  /dev/sdb, SanDisk  Cruzer Glide    , 29952 MiB
   image:   NOSaic-<version>-juniper-ex2200-c-12t-2g-disk.img.gz, 936 MiB written
   everything on /dev/sdb will be erased. Type the disk name (/dev/sdb) to go on: /dev/sdb
   ...
   written and read back: checksum matches
    sdb: sdb1 sdb2 sdb3 sdb4
   ```

   Only the first 936 MiB of a larger stick is used. The rest stays
   unpartitioned.

4. At the U-Boot prompt, the same commands with **`nos_dev 1`**:

   ```
   setenv nos_dev 1
   setenv nos_boot 'usb reset; usb dev ${nos_dev}; usbboot 0x02000000 ${nos_dev}:1 && usb read 0x04000000 0x8800 0x8000 && bootm 0x02000000'
   setenv bootcmd.prior 'run nos_boot'
   saveenv
   ```

5. Power-cycle. The boot reads `Loading from USB device 1` and
   `USB read: device 1 block # 34816, count 32768 ... OK`. Linux mounts
   `/dev/sdb4` and boots slot A from `/dev/sdb2`. On the development unit:
   57 seconds from power-on to `nosaic login:`.

Things to know about a USB install:

- **Pull the stick and the switch boots Junos.** `usbboot 1:1` fails, the
  chain stops, and the Junos loader runs.
- **If the internal flash stops responding, the stick becomes device 0.**
  The firmware finds only one disk then, and `nos_dev 1` no longer names it:
  the switch tries Junos, which isn't there either. Set `nos_dev 0` at the
  prompt.
- Under Linux the stick is `/dev/sdb` because the internal flash is `sda`.
  NOSaic finds its partitions by the data partition's label, not by name, so
  this needs no configuration.

## First boot

Log in on the console as `admin`. There is no password.

**Set a password**, because the management port is on a network:

```
passwd
```

It is kept on the data partition, in the slot's overlay, so it survives
reboots.

**Give the management port an address and save it**, so it comes back at
every boot:

```
doas /sbin/ip link set eth0 up
doas /sbin/ip addr add <switch-ip>/<prefix> dev eth0
doas /sbin/ip route add default via <gateway>
doas nosaic config save
```

```
saved running configuration to /mnt/data/config/network.conf (2 directive(s))
saved FRR configuration to /mnt/data/config/frr.conf
```

At the next boot the console shows it being applied:

```
NOSAIC-NET using /mnt/data/config/network.conf
NOSAIC-NET eth0 <switch-ip>/<prefix>
NOSAIC-NET route default via <gateway>
NOSAIC-NET done
```

**The front-panel ports** come up on their own, about 20 seconds after the
login prompt:

```
$ nosaic show ports
PORT       ADMIN  OPER  SPEED  MTU
ge-0-0-0   up     up    1000   1500
ge-0-0-1   up     up    1000   1500
ge-0-0-2   up     down  0      1500
...
ge-0-1-0   up     up    1000   1500
ge-0-1-1   up     up    1000   1500
```

`ge-0-0-N` is the front panel's ge-0/0/N, the twelve copper ports, and
`ge-0-1-0`/`ge-0-1-1` are the two uplinks. `nosaic show lldp neighbors` lists
what is plugged in. What the ports can do today (routed ports, IPv4 and IPv6
routing in the chip, ECMP, LLDP) is in [todo.md](todo.md).

**Rebooting.** Use `doas /sbin/reboot`, with the full path, because `admin`'s
PATH has no `/sbin`. A reboot takes about a minute to come back.

## Upgrading

An upgrade replaces only the root filesystem, into the slot that isn't
running, and the switch boots it as a trial:

```
cd /tmp
wget http://<host>/rootfs.sqsh          # from out/images/juniper-ex2200-c-12t-2g/
doas nosaic upgrade install /tmp/rootfs.sqsh
```

```
writing slot b to /dev/sdb3 (34.2 MiB)
cleared slot b's upper layer
cleared slot b's work layer
installed rootfs.sqsh into slot b, marked for trial
it becomes active only after it boots and is committed
```

Then `doas /sbin/reboot`. The next boot shows
`NOSAIC-BOOT-TRIAL slot b attempt 1 of 3` and runs slot B. Once `nosd` is
answering (a minute or two after the login prompt) the trial commits itself:

```
$ doas nosaic upgrade status
active  b
trial   none
```

**Wait for that before rebooting again.** A reboot before the trial has
committed counts as one of its three attempts. To commit by hand:
`doas nosaic upgrade commit`.

**If the new slot will not boot, the switch goes back on its own.** A slot
that will not mount rolls back at once:
`NOSAIC-BOOT-ROLLBACK /dev/sdb2 would not mount as squashfs; returning to b`.
One that mounts but never commits rolls back after three attempts.

**What an upgrade does not change:** the kernel and initramfs in partition 1,
and the data partition. A new slot starts with a fresh overlay, so changes made
under `/etc` on the old slot (a password set with `passwd`, for one) aren't
carried over. `nosaic config save` output is on the data partition itself and
is. A new kernel means a reinstall, steps 5 to 9, which erases the data
partition too.

## Trying NOSaic without installing

[Step 5](#5-boot-the-installer-from-ram) on its own is a complete NOSaic
running from RAM: ports, routing and the CLI all work, and nothing on either
disk is touched. A power-cycle returns the switch to whatever it booted before.
The bundle's `netboot/uboot-commands.txt` has the commands for that build.
This is the way to try a build on a switch you don't want to change.

## Going back to Junos

**If NOSaic is on a USB stick:** pull the stick out. The switch boots Junos
from the internal flash. To make that permanent, remove NOSaic's variables at
the U-Boot prompt:

```
setenv bootcmd.prior
setenv nos_boot
setenv nos_dev
saveenv
```

`printenv` should then match what you saved in
[step 4](#4-reach-the-u-boot-prompt), and `bootcmd` is `bootelf $loadaddr`.

**If NOSaic is on the internal flash:** Junos has to be written back.

- From the image you took in [step 3](#3-optional-image-the-internal-flash-first):
  boot the RAM image (step 5), give it an address (step 6), and stream the
  image back. On the host:

  ```
  nc -l <host-ip> 9000 < ex2200-internal-flash.img.gz
  ```

  On the switch:

  ```
  nc <host-ip> 9000 | gunzip | doas dd of=/dev/sda bs=1M conv=fsync
  ```

  Then remove the three variables as above and power-cycle.
- From a Junos install package: Juniper's USB recovery procedure for the
  EX2200 (a USB stick prepared from the Junos install media, booted from the
  Junos loader) reinstalls the internal flash. That procedure is Juniper's
  and isn't covered here.

**If U-Boot itself is damaged** (nothing NOSaic does writes it): the
read-only golden bank at SPI offset 0 still boots, and `kwboot` at 115200 over
the console loads a U-Boot from a host.

## When it does not work

Symptom first.

**Junos boots instead of NOSaic.**
- `bootcmd` was set instead of `bootcmd.prior`. `printenv bootcmd` shows
  `bootelf $loadaddr` whatever you saved. Use `bootcmd.prior`.
- `nos_dev` names the wrong disk, or the disk is missing. The boot shows
  `** Bad Magic Number **` (device 0 is the internal flash, which holds Junos's
  slices) or no `Loading from USB` line at all. Check `usb storage`.
- `saveenv` was not run, so the variables were lost at power-off.

**`** Bad Magic Number **` after `Loading from USB device N, partition 1`.**
Partition 1 of that disk doesn't start with a uImage. Either it is the wrong
disk, or the install didn't finish. `install.sh` says
`written and read back: checksum matches` only when it did.

**It stops after `Starting kernel ...` with no more output.** The kernel
and initramfs don't match. The device tree inside the kernel names the
initramfs's exact length, so a kernel from one build with an initramfs from
another unpacks garbage. An install always writes a matched pair. This happens
with a RAM boot whose two TFTP files came from different builds.

**`data abort` and a register dump, then a reset, while loading.** Something
was loaded where U-Boot runs (around `0x00300000`). Use exactly the addresses
on this page: kernel staged at `0x02000000`, initramfs at `0x04000000`.

**TFTP times out.** `netmask` isn't set (see step 5), or `serverip` is wrong.
U-Boot's `ping <tftp-server>` checks the path.

**`NOSAIC-INITRAMFS-WARN no data partition after ...s; booting stateless`.**
The initramfs found no partition labelled `nosaic-data`: the disk wasn't
written by `install.sh`, the write was interrupted, or the disk is slow to
appear. It boots anyway, from RAM state, and nothing is kept. Reinstall if
it keeps happening.

**`NOSAIC-INITRAMFS-FAIL ...` and `dropping to a shell`.** The active slot
would not mount (`slot a does not contain a mountable image`). A trial slot
that won't mount never gets this far: it is rolled back in the same boot
(`NOSAIC-BOOT-ROLLBACK ... returning to a`). The active slot itself is damaged,
so reinstall. On the internal flash, suspect the flash.

**`install.sh` stops with an error.**
- `has mounted partitions`: you're not running the RAM image, or picked the
  disk the running system uses.
- `does not match its checksum; nothing written`: the download was
  incomplete or the HTTP server is serving another build's file. Nothing was
  written.
- `does not read back as written; do not boot it`: the disk didn't keep
  what was written. On the internal flash this is the failing flash. Use a
  USB stick.

**`doas: reboot: command not found`.** Use `doas /sbin/reboot`.

**A reboot pauses about 15 s at `NOSAIC-S6 shutting down` and prints
`s6-rc: fatal: timed out`.** An image built before the console getty learned
to stop on SIGHUP: a shell logged in on the console held the shutdown. Fixed in
current builds. On an old one, log out of the console before rebooting, or
`sync` first.
