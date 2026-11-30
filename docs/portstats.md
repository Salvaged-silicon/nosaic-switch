# Port statistics, CPU-punt counters, and gNMI

Two counter families, per port, and a way to stream either off the box.
Built and passing `make check` and the conformance suite against `mem` and
`virt`; **not yet run against real silicon.** This line changes to say where
and when it is, the way every other feature here does.

## Two counters, not one

`PortCounters` is the chip's own MIB: packets, bytes, errors and drops, in
each direction. It has been part of the contract since switchapi 1.0 but
was never served by a real datapath -- the counter-reading code existed
only as a `--stats N` bring-up diagnostic in several ASICs' `sdk.c`. It is
finished now, as a single implementation in `datapath/common/query.c`
rather than duplicated per chip: `bcm_stat_get` is already called directly
from common code elsewhere (`tapbridge.c`, `lag.c`), so there is no
per-chip variance to shim around.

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

Not yet. This section gets dated numbers once this has run against a real
switch, the way [acl.md](acl.md) and every other feature doc here does.
