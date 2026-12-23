# EX2200-C-12T-2G: what is left

In the order it has to happen. "Stops it working" items block a switch that
forwards; the rest do not.

**Where it is:** installed. NOSaic installs to a disk from its own RAM image
(`install.sh`), boots unattended from a power cut through Juniper's U-Boot
(`bootcmd.prior`), keeps its configuration, and upgrades A/B with automatic
commit and rollback. All shown on the switch, installed to a USB stick
([install.md](install.md)). Every front-panel port is a routed port: IPv4 and
IPv6 unicast routes and ECMP are forwarded in the chip, with the rest
trapped to the kernel, and LLDP runs on every port. Status `experimental`.
Ports can be switched too: user VLANs, access and trunk ports, SVIs and
RSTP, on the switch with a deliberate loop. What matters next: the internal
flash install, and the rest of the items below.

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
- **LLDP: done.** LACP and LLDP frames trap to the CPU (`0x02000800`
  per-protocol command and `0x02040000` bit 5, both needed), and the common
  agent (`datapath/common/lldp.c`, built without the Broadcom SDK) runs in
  nosd-xcat: `nosaic show lldp` lists the neighbours on all four cabled ports,
  and the neighbours list the switch.
- **OSPF: done**, IPv4 and IPv6. FRR's ospfd and ospf6d need nothing of the
  datapath but their hellos: nosd-xcat mirrors 224.0.0.5/6 and ff02::5/6 to
  the CPU ([hardware.md](hardware.md)). Proven with the 7050TX on both
  uplinks: both families Full on both after a chip reset, OSPFv3 also over an
  SVI, and the learned routes in the chip as two-path ECMP (32 transit flows
  in, 16 out of each uplink, none to the CPU).
- **IS-IS: done.** Level 1/2 PDUs are mirrored by the reserved-multicast
  table, and point-to-point hellos (AllISs) by a static FDB entry per routed
  port. Proven with the 7050TX: a point-to-point and a broadcast adjacency,
  both Up after a chip reset, the learned route in the chip as ECMP. The
  AllISs entry needs xcat-kdrv from the same tree (an older module refuses a
  multicast MAC; nosd logs it and goes on without it).
- **RIP, PIM, VRRP:** their link-local groups reach the CPU (measured with
  frames, not with the daemons, which the image doesn't run). PIM's routing in
  the chip is not done.
- **User VLANs, SVIs, RSTP and MAC aging: done** (`datapath/xcat/vlan.c`,
  `common/rstp.c` built with `NOSAIC_RSTP_NO_BCM`). Same rules as the other
  datapaths ([vlan.md](../../../docs/vlan.md), [stp.md](../../../docs/stp.md)):
  a port is routed, alone in its service VLAN (ports.conf, 1001 onwards),
  until it joins a user VLAN. User VLANs sit in spanning-tree group 1, BPDUs
  trap by the reserved-multicast command, every port has ingress filtering,
  and a trunk without a native VLAN accepts tagged frames only. An SVI is a
  `vlan<VID>` tap: the CPU sends to the port a destination was heard on, else
  one copy to every forwarding member. Proven with the 7050TX: switching both
  ways, an SVI reached by ARP and TCP tagged and untagged, and a deliberate
  loop that RSTP blocks, fails over and re-blocks, with the VLAN quiet
  throughout. MAC aging 10-630 s in 10 s steps; a port's learned MACs are
  flushed on a topology change.
- **SVIs are routed by the CPU.** The chip doesn't route into or out of a
  user VLAN yet.
- **Counters: done** (`datapath/xcat/counters.c`). `nosaic show counters`
  reads each port MAC's MIB block, which clears on read, so nosd-xcat folds
  every block into 64-bit totals once a second and `asic.reg` refuses the
  counter words. Packets are unicast + multicast + broadcast (the chip's frame
  counters are unicast only). 50 pings of 166 bytes added 51 packets and
  8,390 bytes each way on ge-0/0/0 (one neighbour discovery frame).
  `nosaic show cpu` reads the taps. Bridge (egress) drops aren't counted yet.
- **The MAC table: done** (`xcat_fdb_dump`, `l2.fdb`). `nosaic show mac` walks
  all 16,384 entries through the indirect window (`0x06000064`, data
  `0x06000054`-`0x60`) in about 0.3 s, and lists what each port learned with
  its VLAN. The taps' own entries (static, to the CPU) are left out. Checked
  against six addresses learned on ge-0/0/0 and one on ge-0/1/1, every byte
  position of the MAC included.
- **LACP:** not done.
- **Restarting nosd-xcat needs the module reloaded.** After a plain stop and
  start the copper ports stay down (their PHYs have link, the MACs don't);
  `rmmod xcat_kdrv; insmod` first brings them up. A boot always loads the
  module first, so only a datapath restart is affected.
- **Routing in the chip: IPv4 done** (`datapath/xcat/route.c`). The kernel's
  main table is mirrored once a second, and a TTL-2 test routes 50 of 50 both ways
  between an uplink and a copper port with nothing reaching the CPU. A route
  the chip can't take (connected, multipath, unresolved, off the front panel)
  traps to the CPU. A routed frame's source MAC is the base's top 36 bits plus
  the egress VLAN id (measured in VLANs 1 and 1013), not the tap's MAC.
  **ECMP: done**, up to 8 paths. A kernel route with three next hops is put in
  the chip as a group of next hops: 64 pings split 23/20/21 over three ports
  and 16 UDP flows 5/5/6, with nothing reaching the CPU. Removing one path's
  neighbour sends the whole route to the kernel (all 64 forwarded there), and
  restoring it puts the route back in the chip. The packet hash covers the
  IP addresses and L4 ports (`0x0c000070`); at reset it covers only the MACs.
  The kernel needs `CONFIG_IP_ROUTE_MULTIPATH`, which the armel defconfig
  leaves off.
  **IPv6: done**, the same way: the kernel's main IPv6 table, multipath
  included, in whole TCAM rows (686 of them, after IPv4's bands of 80),
  sorted by prefix length. 16 of 16 routed in the chip with nothing to the
  CPU, 8/8 over two paths. `fe80::/10` always goes to the CPU, and a
  link-local gateway is resolved on its own interface.
  **TTL and hop limit 1 go to the CPU** (`0x02800100`/`0x02800200` bits
  23:21 = 2): at reset the chip drops them silently, so time exceeded is
  never sent. Not done: MTU exceeded (its command and which MTU applies are
  unmeasured; every port is 1500 for now), user VLANs.
- **ge-0/1/0 receive works** (its neighbour answers).
- **Port MTU.** Status reports it from the MAC's frame limit (1522 bytes at
  reset, so 1500); setting it is unsupported.
- **The interrupt.** The CPU port is polled every 500 µs.
- **ge-0/0/2-11 labels**
  (the `N XOR 1` map is proven for ge-0/0/0 and 1 only).
- **Loop protection** for routed ports is the service VLAN, with ingress
  filtering on: measured, a flood in on one port reaches no other, and a
  frame tagged for a user VLAN doesn't enter one through a routed port.
  Switched VLANs have RSTP (above).
- **Table entries are written whole** (VLAN, port VLAN, spanning-tree group).
  A word written alone commits the entry from the table's write buffer,
  which can be another entry's words. Port 27's
  member bit is word 3 bit 23 on this revision (the GPL's 104 is the flood VIDX).
- `nosaic verify routes` reports the router's own-address traps as "in the chip
  only".

Found here, outside this board:
- `datapath/common/l3sync.c` keys IPv6 hosts on the address alone. A
  link-local address seen on two routed ports that share a broadcast domain is
  treated as a move on every poll and re-added with `BCM_L3_REPLACE`, which
  churns the host table and logs each time. Link-local hosts should stay on the
  CPU, or be keyed on (interface, address).
- On a Trident II board, after its own frames looped back to it, the routed ports
  discarded every unicast frame (ARP replies included) until nosd restarted.
  Suspected cause: its own MAC learned dynamically on the front port. A
  router MAC should be a static entry the chip can't relearn.
- `nosaic show mac` printed an empty table on the same board while traffic
  flowed.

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

**Installing: done, on USB.** With `fit_mib` set and a DOS disk, the build
writes the uImage at the start of partition 1 and the initramfs at its half
way point, and emits `install/`: the compressed disk image, `install.sh` and
the U-Boot commands. The boot command is generated, and goes in the variable
`u_boot_nos_bootvar` names (`bootcmd.prior`, because this firmware rebuilds
`bootcmd` at every boot). Shown on the switch: written to a USB stick from the
RAM image and read back matching, then a power cut boots it unattended (57 s
to login), with Junos as the fallback if the stick is pulled. The A/B upgrade
writes the slot partitions (`internal/upgrade/dos.go`), commits a healthy
trial, and rolls back from one that won't mount. Configuration
(`nosaic config save`) and `/etc` changes survive reboots.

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

- **The internal flash install.** The same image, installer and boot command
  as the USB install, with `/dev/sda` and `nos_dev 0`, but not yet run on
  hardware. The development unit's flash is failing (Junos reported a damaged
  slice), so it needs its own test: a full read of `/dev/sda` first, then the
  install, then the same boot, upgrade and rollback checks as on USB.
- **When the internal flash dies, the stick becomes U-Boot device 0** and
  `nos_dev 1` no longer finds it. A boot command that tries device 1 and then
  device 0 would cover it, but must not boot Junos's disk by mistake (its
  partition 1 has no uImage, so `usbboot` would fail there, which is safe).
  Unmeasured.
- **A new kernel needs a reinstall.** `nosaic upgrade` replaces the root
  filesystem only. Writing partition 1 from a running system (both halves,
  then a read-back) would let a kernel upgrade keep the data partition.
- **An upgrade starts the new slot with an empty overlay**, so `passwd` and
  other `/etc` changes stay with the old slot. `nosaic config save` output is
  kept. Carrying the password across is a NOSaic-wide question, not this
  board's.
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
