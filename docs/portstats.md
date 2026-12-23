# Port statistics, CPU-punt counters, and gNMI

Two counter families, per port, and a way to stream either off the box.
Proven on the [Arista 7050SX2-72Q](../platform/arista-7050sx2-72q/README.md)
(Trident2+), 2026-11-30: `show counters` and `show cpu` reading real,
sensible numbers off live silicon, and a real gNMI client (`gnmic`-shaped,
over real gRPC) pulling both counter families from across the network.

## Two counters, not one

`PortCounters` is the chip's own MIB: packets, bytes, errors and drops, in
each direction. It has been part of the contract since switchapi 1.0 but
was never served by a real datapath -- the counter-reading code existed
only as a `--stats N` bring-up diagnostic in several ASICs' `sdk.c`. It is
finished now, as a single implementation in `datapath/common/query.c`
rather than duplicated per chip: `bcm_stat_get` is already called directly
from common code elsewhere (`tapbridge.c`, `lag.c`), so there is no
per-chip variance to shim around.

The one datapath without the Broadcom SDK that serves them is the Prestera
xCat ([EX2200-C](../platform/juniper-ex2200-c-12t-2g/README.md)):
`datapath/xcat/counters.c` reads each port MAC's MIB block itself. Those
counters clear on read, so nosd-xcat reads every block once a second and
keeps 64-bit totals; nothing else may read them.

`PortCPUCounters`, new in switchapi 1.14, is traffic to and from the
control plane: what a port sent up because the chip could not forward it
itself (flooded unicast, ARP, a protocol hello) and what the control plane
sent back out it. This needed no new instrumentation at all. Every
front-panel port already gets its own Linux tap device
([tapbridge.c](../datapath/common/tapbridge.c)); a punted frame is
delivered with `write(2)` on that tap's fd, and the kernel counts a tap's
`write(2)` side as that device's **RX** statistics, its `read(2)` side as
**TX**. So the tap's own `/sys/class/net/<tap>/statistics/*` already is
this port's CPU-punt counters, exactly -- the same read `virt`'s
`PortCounters` already does for its veths, and not a sample: it is exactly
what `ip -s link show <tap>` would print.

## Reading them back

    $ nosaic show counters
    PORT  RXPKT  TXPKT  RXBYTES  TXBYTES  RXERR  TXERR  RXDROP  TXDROP
    swp1  41203  40811  5912064  5831072  0      0      0       0

    $ nosaic show cpu
    PORT  TOCPU-PKT  TOCPU-BYTES  FROMCPU-PKT  FROMCPU-BYTES  TOCPU-DROP  FROMCPU-ERR
    swp1  312        48816        118          21024          0           0

Both CLIs. `Capabilities.Counters` and `Capabilities.CPUCounters` report
whether a datapath serves either at all -- `show caps` lists them -- and a
datapath that lacks one refuses it rather than reporting zero as if it had
measured zero.

## gNMI

    $ nosaic gnmi listen 0.0.0.0:9339
    $ nosaic gnmi tls cert /mnt/data/config/gnmi.crt key /mnt/data/config/gnmi.key
    $ nosaic gnmi insecure on          # a lab box with no certificate yet
    $ nosaic gnmi run                  # what the "gnmi" service actually runs

`listen`, `tls` and `insecure` only write a setting; the same `network.conf`
line (`gnmi listen ...`, replayed through `apply-network.sh` the way
`mac`/`lldp`/`lacp` lines already are) makes it survive a reboot. The
`gnmi` service, started for every board with the Go CLI, runs `nosaic gnmi
run` continuously; it notices a changed setting within about 30 seconds
and starts or stops its listener to match, without tearing down a correct
listener on every tick -- that would drop every open `Subscribe` stream for
no reason.

`Capabilities`, `Get` and `Subscribe` (modes `ONCE` and `STREAM` with
`SAMPLE`) are served. `Set` is refused outright: this is read-only
telemetry export, not a second configuration path. `ON_CHANGE` and `POLL`
are refused explicitly too, rather than silently behaving like `SAMPLE` --
the same rule the capability model uses everywhere else for something a
chip, or here a server, was asked for and does not do.

Paths:

| path | leaf | is |
|---|---|---|
| `/interfaces/interface[name=<port>]/state/counters/in-pkts` | | `RxPackets` |
| `.../in-octets` / `.../in-errors` / `.../in-discards` | | `RxBytes` / `RxErrors` / `RxDrops` |
| `.../out-pkts` / `.../out-octets` / `.../out-errors` / `.../out-discards` | | the `Tx*` side |
| `/interfaces/interface[name=<port>]/nosaic-cpu/state/to-cpu-pkts` | | `ToCPUPackets` |
| `.../to-cpu-octets` / `.../to-cpu-drops` | | `ToCPUBytes` / `ToCPUDrops` |
| `.../from-cpu-pkts` / `.../from-cpu-octets` / `.../from-cpu-errors` | | the `FromCPU*` side |

`/interfaces/interface[name=<port>]/state/counters` with no leaf, or the
port alone, returns every leaf of whichever group(s) it covers; a bare port
or `/interfaces` covers both and silently leaves out a group the datapath
does not have, since it was not asked for by name. Asking for a group by
name (`.../state/counters` or `.../nosaic-cpu/state`) on a datapath that
refuses it is a different answer: an error, since that ask was specific.

The ASIC counter path deliberately mirrors OpenConfig's
`openconfig-interfaces` shape, so a collector that already knows that path
(`gnmic`, Telegraf's `gnmi` input) needs nothing special. CPU-punt counters
have no OpenConfig equivalent, so they live under a clearly namespaced
`nosaic-cpu` rather than overloading a path that means something else.

This is the project's first network listener anywhere -- `nosd` itself only
ever binds a Unix socket -- and `internal/gnmi`'s first dependency beyond
one YAML package: `google.golang.org/grpc` and the official
`github.com/openconfig/gnmi` wire types. Fetched the same way, through the
module proxy inside the pinned builder.

## The contract, and where each piece is

Finishing `PortCounters` is not a version bump: `Counters` and the method
were switchapi 1.0. `PortCPUCounters` is 1.14, gated by
`Capabilities.CPUCounters`, checked by the conformance suite
(`internal/switchapi/conformance.go`) the same `wantSupport` way every
other capability is: the call must succeed exactly when the capability is
claimed, and refuse with `ErrUnsupported` otherwise.

| datapath | `PortCounters` | `PortCPUCounters` |
|---|---|---|
| `mem` (the reference) | claims it, returns zero -- it forwards nothing to have real numbers for | claims it, returns zero, for the same reason |
| `virt` (veth) | genuine: reads the veth's own sysfs statistics | refused: `virt` has no separate front-panel-vs-control-plane path to report honestly, only one veth per port |
| the Broadcom datapaths | genuine: `bcm_stat_get` in `datapath/common/query.c`, the same SNMP enums the `--stats` diagnostic already used | genuine: `/sys/class/net/<tap>/statistics/*` on the port's own tap, read by the same `query.c` |

`nosaic show counters` and `show cpu` are the `port.counters` and
`port.cpu.counters` operations on the datapath socket, in both CLIs. `gnmi
listen|tls|insecure|run` and `show gnmi` are Go-only: the AS5610's C CLI
has no gRPC stack to build one with, and 32-bit big-endian PowerPC is not
getting one.

## What was measured

On the 7050SX2-72Q, 2026-11-30, A/B-installed and confirmed as a trial before
being committed (`nosaic upgrade confirm`), the way every upgrade is:

- `show counters` on all 54 ports read real numbers, not zeroes: the five
  cabled ports (et3, et4, et49, et52-et54) carried nonzero RX/TX packets and
  bytes, every uncabled port read exactly zero across the board -- the chip's
  own MIB, not a guess.
- `show cpu` on the same boot: the five cabled ports also showed nonzero
  `TOCPU-PKT`/`TOCPU-BYTES` (their neighbours' LLDP and similar control
  traffic, punted up), while every port -- cabled or not -- showed a small,
  uniform `FROMCPU-PKT`/`FROMCPU-BYTES` (the switch's own per-port LLDP
  transmissions going out). Exactly the shape the design predicts: punted
  traffic only from a live link, locally-originated traffic from every port
  regardless of link.
- A real gNMI client, over real gRPC/TLS-capable transport (run insecure for
  this test), connected across the network and got back `Capabilities`,
  `Get` on both `.../state/counters` and `.../nosaic-cpu/state` for a live
  port, and a `Subscribe` with mode `ONCE` -- an `Update` followed by
  `sync_response`, both correctly typed.
- Found on this run, not before: a long-running gNMI client holding one
  connection to nosd for its whole life broke for good the first time nosd
  itself restarted underneath it (`internal/nosd/client` had never needed to
  reconnect, because every caller before this one was a one-shot CLI
  invocation). Fixed and reverified on the same switch: killed nosd under a
  *live* `gnmi run` process, same PID throughout, and queried it again with
  no restart of the gNMI service -- `Capabilities`, both `Get`s and
  `Subscribe(ONCE)` all answered correctly, automatically, afterward.

Separately, and **not fixed here**: on both of this session's cold boots of
this board (not on a plain `nosd` restart once already up), the query
socket answered nothing at all for a noticeable stretch right after the
VLAN/L2 bring-up log looked finished -- every thread in `nosd` sitting idle
except one stuck mid-read, matching a connection whose peer should have
closed and apparently had not. Recoverable both times by restarting `nosd`
(s6 brings it back in well under a minute). This reproduced on code this
feature did not touch (VLAN/L2 bring-up), so it reads as pre-existing
rather than something this PR introduced -- but it was never characterized
before either, and it deserves its own investigation rather than a guess
folded into this one.
