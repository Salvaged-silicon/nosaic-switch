# Running NOSaic on the 7050SX2-72Q without installing it

This is the development loop: the image is fetched by Aboot over HTTP and run
from RAM, and **flash is never written**. The switch reverts to whatever
`boot-config` already said on the next power cycle, so a broken image costs a
reboot rather than a recovery session.

It is not how the board normally runs. NOSaic is **installed on this switch's
own flash**, in A/B slots, and survives a cold power cut —
[install.md](install.md) is that route and it is proven here. Use the page you
are reading when you are changing the image every few minutes and do not want
to write flash each time.

---

## What you need

- The switch's **serial console**: ttyS0, **9600** 8N1, no flow control. Aboot
  prints on the same port, so a wrong baud looks like a dead box.
- A **web server** the switch's management network can reach.
- The switch's **management address**, and a gateway.
- This board's `portmap.conf` and `polarity.conf`. **These are not in the
  repository** — see [Site configuration](#4-site-configuration) below.

---

## 1. Build and serve

```sh
make image BOARD=arista-7050sx2-72q PROFILE=minimal
```

Plain `make image`, with **no** `--ram-boot`: that flag is for boards whose
loader bundles a netboot image itself, and Aboot does not — passing it here
skips the installer step and no `.swi` comes out at all. What keeps flash
untouched is Aboot's own `boot http://...` below, not a build flag; the `.swi`
this loop serves is the same one `install.md` writes to flash, just never
written here.

```sh
mkdir -p ~/serve
cp out/images/arista-7050sx2-72q/NOSaic-*-arista-7050sx2-72q.swi ~/serve/nosaic.swi
cd ~/serve && python3 -m http.server 8080
```

---

## 2. Catch Aboot

Reboot the switch and interrupt the countdown with **Ctrl-C**:

```
Press Control-C now to enter Aboot shell
^C
Aboot#
```

If the box is already running NOSaic, `reboot` from its shell is enough.

---

## 3. Give Aboot a network and boot the image

Aboot is a separate environment from EOS and comes up with nothing configured,
so an HTTP boot fails with "Network is unreachable" before it fetches anything:

```
Aboot# initnetdev
Aboot# ifconfig ma1 10.10.32.2 netmask 255.255.255.0 up
Aboot# route add default gw 10.10.32.1
Aboot# ping -c 2 10.22.1.5
Aboot# boot http://10.22.1.5:8080/nosaic.swi
```

**Wait for the link before the fetch.** The first ping after `ifconfig up`
regularly fails while a gigabit link negotiates. A script that treats that as an
error turns an expected few seconds into a failed boot — retry rather than give
up.

Configure the address at the prompt rather than setting `NETIP`/`NETGW` in
`boot-config`, which writes flash. A runtime address disappears at the next
reboot, which is exactly what you want.

The console then shows the chip coming up:

```
releasing the switch chip from reset...
  scd: reset register before: 0xffffffff
  scd: after clearing core (bit 0): 0xfffffffe
  scd: after clearing pcie (bit 1): 0xfffffffc
54 of 54 transmitters on.
  scd: pci COMMAND: 0x0000 -> 0x0002 (memory space enabled)
the switch chip is on the bus.
```

Log in as `admin`, no password.

---

## 4. Site configuration

Two files the datapath cannot start without are **deliberately not in the
repository**:

| File | What it is |
|---|---|
| `portmap.conf` | logical port to physical lane map |
| `polarity.conf` | per-lane SerDes TX/RX polarity inversions |

The numbers are the vendor's, read off the machine that already has them, so
they are yours and not ours to ship. Generate them once from a switch running
EOS:

```sh
platform/arista-7050sx2-72q/tools/mkportmap.sh  <switch-ip> > portmap.conf
platform/arista-7050sx2-72q/tools/mkpolarity.sh <switch-ip> > polarity.conf
```

**Put them in the board's `config/` directory and they ship in the image.** The
image builder copies `platform/<board>/config/` into `/etc/nosaic`, which is the
first place the datapath looks, and `.gitignore` keeps these two files out of
the repository:

```sh
cp portmap.conf polarity.conf platform/arista-7050sx2-72q/config/
make image BOARD=arista-7050sx2-72q PROFILE=minimal ARGS=--ram-boot
```

The build says how many it took: `4 board configuration file(s) into
/etc/nosaic`. An image built without them boots and has no datapath — `nosd`
exits and s6 restarts it in a loop, with the log naming the file it wanted.

They are board data, not per-unit data: every 7050SX2-72Q has the same lane map
and the same PCB polarity, so one generation serves every switch of this model
you own. Keeping them out of the repository is about provenance — the numbers
were read off a machine running the vendor's OS — not about them being specific
to one box.

If you would rather not rebuild, `/mnt/data/config` is still searched. On the
net-boot path described here that is a tmpfs and you must repopulate it after
every boot; on an installed switch it is the ext4 data image and survives both
a reboot and an upgrade, which is the whole point of keeping configuration out
of the slot.

**Chip initialisation takes about 50 s** on a datapath restart; early images,
logging every SDK message, took around six minutes. Wait for it before
concluding anything:

```sh
doas s6-svstat /run/service/nosd
grep -E "^tap:|datapath is up" /var/log/nosd.log
```

```
tap: et1 port 1 in vlan 1006, untagged
tap: et1 <-> port 1
tap: et2 port 2 in vlan 1007, untagged
tap: et2 <-> port 2
nosd: the datapath is up on unit 0
```

---

## 5. Address the ports and start routing

The taps are recreated whenever `nosd` restarts, so addresses go on afterwards.
`ip` and `ifconfig` are not on the login shell's `PATH` in the minimal image;
`doas busybox ip` works.

```sh
doas busybox ip addr add 10.101.101.42/29 dev et1
doas busybox ip addr add 10.101.101.57/29 dev et2
doas busybox ip -6 addr add 2001:db8:1040::42/64 dev et1
doas busybox ip link set et1 up
doas busybox ip link set et2 up
```

Addresses here are examples: the v4 ones are RFC 1918 and the v6 one is the
RFC 3849 documentation prefix. Substitute your own.

Then OSPF, through `vtysh`:

```sh
doas vtysh -c "conf t" \
  -c "router ospf" \
  -c "ospf router-id 10.101.101.42" \
  -c "network 10.101.101.40/29 area 0.0.0.0" \
  -c "network 10.101.101.56/29 area 0.0.0.0" \
  -c "exit" \
  -c "router ospf6" -c "ospf6 router-id 10.101.101.42" -c "exit" \
  -c "interface et1" -c "ipv6 ospf6 area 0.0.0.0" -c "exit" \
  -c "interface et2" -c "ipv6 ospf6 area 0.0.0.0" -c "end"
```

None of this persists in a RAM boot: the overlay is a tmpfs. That is the point
of this mode.

**A flash-installed image does not need any of the above.** The switch's own
`network.conf` and `frr.conf` live on its data partition, in
`/mnt/data/config/`, not in the image (`config/network.conf.example` shows the
shape). After a power cycle it comes back with its loopback, every routed port
addressed, its VLANs, LAGs and the rest of its switching configuration, and
`zebra`/`ospfd` already running against them. Changing an address is an edit to
that file or a `nosaic` command, not an image rebuild.

Note the ordering that makes it work. Front-panel interfaces do not exist until
`nosd` has created them, minutes after boot, so `apply-network.sh` **waits** for
each named interface rather than skipping it. It used to skip, which meant every
front-panel address in the file was silently never applied on a normal boot.
Anything that retries like that must also be safe to run when there is nothing
to do: an earlier version reconfigured interfaces that were already correct, and
carried the management port down and up over a hundred times in one boot until
it came back `NO-CARRIER` and stayed there.

---

## 6. Check it worked

```sh
doas vtysh -c "show ip ospf neighbor"
doas vtysh -c "show ipv6 ospf6 neighbor"
```

```
Neighbor ID     Pri State      Address        Interface
10.101.101.241    1 Full/DR    10.101.101.41  et1:10.101.101.42
10.101.1.241      1 Full/DR    10.101.101.58  et2:10.101.101.57
```

The routes reaching the chip, from the chip's own accounting:

```sh
grep -E "^l3: v4|^l3: v6|CHIP" /var/log/nosd.log | tail -3
```

```
l3: v4 42 routes / 2 next hops (moved 0, gone 0, failed 0, unresolved 0), 2 hosts
l3: v6 31 routes / 2 next hops (moved 5, gone 0, failed 0, unresolved 0), 2 hosts
l3: CHIP route 96/8192  intf 3/12287  host 16/16384
```

The v4 count should match the kernel's gateway routes exactly; the v6 count is
the kernel's less the default route, which is deliberately not programmed.

```sh
doas busybox ip route | grep -c via
doas busybox ip -6 route | grep -c via
```

---

## 7. Proving the chip is forwarding, not the CPU

"The routes are installed" and "the chip is forwarding" are different claims.
The second one needs traffic that transits the box and a comparison of two
counters.

Nothing routes through a switch that is a stub, so give a neighbour one
temporary reason to:

```sh
# on the neighbour -- runtime only, not written to disk
ip route add 10.101.101.58/32 via 10.101.101.42 dev swp8
ping -c 100 -i 0.05 10.101.101.58
ip route del 10.101.101.58/32 via 10.101.101.42 dev swp8
```

Take both counters either side of that:

```sh
cat /sys/class/net/et1/statistics/rx_packets          # what the CPU saw
grep -A40 "^port: et1 (port 1) link" /var/log/nosd.log \
  | grep -oE "(in|out)=[0-9]+" | tail -2               # what the chip saw
```

The chip's `in` should rise by the number of packets sent. The CPU's should
not — it should rise only by the background protocol traffic, a hello per
adjacency every ten seconds. Measured here: chip **+101**, CPU **+44**, with
four adjacencies over a four-minute window.

`nosd` prints the chip counters once a minute. The SDK's own tracing interleaves
with them, which is why the greps above use a context window rather than
matching a single line.

---

## 8. Updating just the datapath

A full image rebuild and reboot is about fifteen minutes. Replacing `nosd`
alone is about two, and the root filesystem is a writable overlay.

**Rebuild the package first.** `make image` composes from `out/packages/` and
does not notice changed source, so an image built without this step contains
the previous binary — silently:

```sh
make pkg PKG=nosd-td2p ARCH=x86_64
```

```sh
doas s6-svc -d /run/service/nosd
doas busybox wget -q -O /usr/sbin/nosd-td2p http://10.22.1.5:8080/nosd-td2p
doas chmod 755 /usr/sbin/nosd-td2p
doas s6-svc -u /run/service/nosd
```

Check the md5 against the build host. The chip is fully reinitialised on
restart, which takes about 50 s here — but not the boot.

---

## Gotchas

- **`reboot` needs no `-f`.** PID 1 handles the signal, brings services down
  with a bounded wait, and calls the kernel. Earlier images had no handler and
  hung with services dead and the shell still answering.
- **Runtime addresses are lost on every `nosd` restart**, because the tap
  devices are recreated. Anything in `network.conf` comes back on its own: the
  `network-reconcile` service puts back whatever is missing. An address added
  by hand with `ip` does not.
- **There is a window after configuring an address** where traffic to it is
  dropped: `MY_STATION` is already routing packets aimed at us and the
  self-punt entry has not been installed yet. `l3sync` closes it within a
  second. Testing faster than that looks exactly like a broken port.
- **`vtysh` needs `doas`.** The socket directory belongs to the `frr` account.
- **A large transfer over a front-panel port is fine now, and was not.** The
  punt path used to manage about twenty packets a second and a bulk transfer
  took the datapath down until it finished. It now carries 500/s at zero loss
  and stays responsive throughout. If you are on an image from before that
  fix, throttle the sender.
- **Verify an image before you boot it.** `make image` will happily compose one
  containing the previous binary. Extract it and grep for a string from your
  change; see [BUILDING.md](../../../docs/BUILDING.md).
- **The SCD survives a warm reboot.** A `devmem` poke at a transceiver or reset
  register persists across `reboot`, so an unfixed image can look fixed. Put
  the register back to its broken state, confirm the symptom returns, and only
  then reboot to test.
- **The console drops characters** when the thermal service is logging to it,
  so long commands arrive corrupted. Keep them short, and check what actually
  happened rather than trusting the echo.
- **A port that links and carries nothing is a DECODE failure, not a dead far
  end.** `in-uc=0 in-nuc=0` together with **`in-err=0`** does not mean nothing
  arrived — it means nothing ever got far enough to be counted as a frame. Not
  one corrupt frame is the tell: a genuinely marginal link produces errors. The
  usual causes are a wrong SerDes lane map or wrong polarity, both of which let
  each lane lock individually so the cage reports up at full speed and every
  status the SDK offers says the port is healthy.

  **Check the never-read list first.** Every start prints `config N of M
  properties were NEVER read by the SDK`, followed by the names. That list is
  the cheapest diagnostic in the system and it names inert configuration
  directly — a key the SDK never asked for is loaded, counted, reported, and
  has no effect, which looks identical to a wrong value. On 2026-09-21 it had
  been naming the exact two cages that would not pass traffic, at every boot,
  for a day before anyone read it.

  For the truth rather than a guess, boot EOS on the board and read its live
  SDK configuration: `platform trident shell`, then `config show <substring>`
  (`config show lane_map`, `config show _53.` for everything about one port).
  That gives both the correct values and their correct key spelling, and the
  spelling is the half more likely to be wrong. `tools/mkpolarity.sh` captures
  it for you.

## Getting back in when the management port is down

The management port is one NIC on one cable, and when that link goes down the
only shell is a 9600-baud console — which cannot carry an image, which is the
one thing you need to recover a switch.

The front panel is the way back — as a **manual** step, not shipped config:

```sh
doas busybox ip route add 10.22.1.0/24 via 10.101.101.41 dev et1
```

so the switch reaches its own build host through the ports it exists to route
on. Control traffic only, for the reason in the gotcha above.

It was briefly a `route` line in the board's `network.conf`, and that was a
mistake worth recording. A static /24 beats a default route by longest-prefix
match, so shipping it silently moved **every** build-host transfer off the
healthy management NIC and onto the punt path — including image downloads,
which is exactly the traffic that path cannot carry. No metric fixes that;
longest prefix wins regardless. A recovery route belongs in the hands of
somebody recovering, not in the image.

Remember to delete it afterwards.

If the box is wedged rather than unreachable, power-cycle it. Before doing that,
rule out the local side: unbinding and rebinding the NIC re-initialises the
driver and PHY without a reboot, and if the link is still `NO-CARRIER`
afterwards the fault is at the far end, not here.

```sh
doas sh -c "echo 0000:04:00.0 > /sys/bus/pci/drivers/tg3/unbind"
doas sh -c "echo 0000:04:00.0 > /sys/bus/pci/drivers/tg3/bind"
```
