# QinQ Access Port — Hardware Test Results

**Branch:** `feature/qinq-access-port`
**Switch:** Arista 7050SX2-72Q (td2p), 10.10.32.2
**Date:** 2026-12-03

## Summary

Untagged ingress on a customer port, double-tagged (customer VLAN inside,
service VLAN outside) on the way out to a provider uplink, confirmed on real
hardware. The pre-existing single-VLAN tunnel path was also re-tested after
the fix below and still works.

## Test setup

- Proxmox VM (`10.22.1.55`) with a dual-port 10GbE NIC, two fibres to the
  switch.
- `ens16` ↔ `et5` (customer port), `ens16d1` ↔ `et6` (provider trunk) —
  confirmed by flapping each VM port and watching which `et` port's link
  state followed, via `sudo nosaic verify ports`.
- Config under test:
  ```
  sudo nosaic switchport et5 tunnel 2000 access 100
  sudo nosaic switchport et6 trunk 2000 tpid 0x88a8
  ```
- Untagged test frames sent via raw `AF_PACKET` sockets from `ens16`,
  captured with `tcpdump -nn -e` on `ens16d1`.

## Result 1 — first attempt: failed

A genuinely untagged frame sent on `et5` never arrived on `et6`. The
switch's L2 table showed the source MAC learned under VLAN 100 (the customer
VLAN) only — it was never translated to the service VLAN at all.

```
l2: learned entries:
l2:   00:07:43:0c:4a:88 vlan 100 mod 0 port 5 (local 5)
```

**Root cause**, found by reading the Broadcom SDK (OpenBCM 6.5.24)
`bcm_port_dtag_mode_set` / `bcm_vlan_dtag_add` implementations:

1. `BCM_PORT_DTAG_ADD_EXTERNAL_TAG` was never set, so the chip's ingress
   action never synthesizes an inner tag for an untagged frame — only for
   one that already carries a tag on the wire.
2. Even with that flag, nothing ever wrote `new_inner_vlan` — port
   membership used the customer VLAN as PVID, and `bcm_port_dtag_mode_set`
   takes no VLAN parameter at all.

**Fix** (`datapath/common/vlan.c`): port membership/PVID always uses the
*service* VLAN; a new `dtag_inner_vlan_set()` helper writes
`new_inner_vlan = cvid` via `bcm_vlan_port_default_action_get`/`_set`.

## Result 2 — after the fix: passed

```
10:49:08.886985 00:07:43:0c:4a:88 > ff:ff:ff:ff:ff:ff,
  ethertype 802.1Q-QinQ (0x88a8), length 70:
  vlan 2000, p 0, ethertype 802.1Q (0x8100), vlan 100, p 0,
  ethertype Unknown (0x88b5),
	0x0000:  5149 4e51 5445 5354 0000 0000 ...  QINQTEST........
```

Outer tag `0x88a8` / VLAN 2000 (service), inner tag `0x8100` / VLAN 100
(customer) — exactly as configured, from a frame that left the test VM
untagged. 10/10 test frames captured correctly double-tagged.

## Result 3 — regression check: passed

Re-tested the pre-existing single-VLAN tunnel (`tunnel 2000`, no `access`)
with a frame pre-tagged VLAN 100 on ingress — still produces the same
correctly double-tagged output after the fix:

```
10:49:31.401330 ... vlan 2000, ethertype 802.1Q, vlan 100, ...
```

## Summary table

| Path                              | Config                           | Result |
|------------------------------------|-----------------------------------|--------|
| Single VLAN (pre-existing)         | `tunnel 2000` + pre-tagged frame  | PASS |
| Access port, before fix            | `tunnel 2000 access 100` + untagged frame | FAIL (0 packets) |
| Access port, after fix             | `tunnel 2000 access 100` + untagged frame | PASS |
| Single VLAN, re-tested after fix   | `tunnel 2000` + pre-tagged frame  | PASS (no regression) |

## Switch left in

```
VLAN  SVI  UNTAGGED  TAGGED       TUNNEL
100   -    -         -            -
2000  -    -         et6(0x88a8)  et5
```
