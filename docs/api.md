# Management API (Connect-RPC)

NOSaic exposes a strongly-typed management API over **Connect-RPC**
(`proto/nosaic/mgmt/v1/`). A single listener serves **Connect JSON** (plain
HTTP/1.1, usable with `curl`), **gRPC**, and **gRPC-Web**, plus `GET /healthz`
and `PUT /v1/upgrade/image`.

The `api` service runs on every board that ships the Go CLI (`x86_64`,
`aarch64`, `armhf`, `virt-x86_64`) and stays idle until `api_listen` is
configured. 32-bit big-endian PowerPC (`AS5610-52X`) has no Go target and
omits the service, matching `gnmi` ([docs/portstats.md](portstats.md)).

## Configuring it

```sh
nosaic api listen 0.0.0.0:8443
nosaic api vrf mgmt
nosaic api tls cert /mnt/data/secrets/api/server.crt key /mnt/data/secrets/api/server.key
nosaic api tls client-ca /mnt/data/secrets/api/ca.crt      # optional mTLS
nosaic api token add ops role admin                        # prints token once
nosaic api token add monitor role viewer                   # read-only role
nosaic show api
```

For a lab box without certificates:

```sh
nosaic api listen 0.0.0.0:8443
nosaic api insecure on
```

To survive reboots, place the non-secret settings in `/mnt/data/config/network.conf`:

```text
api listen 0.0.0.0:8443
api vrf mgmt
api tls cert /mnt/data/secrets/api/server.crt key /mnt/data/secrets/api/server.key
api tls client-ca /mnt/data/secrets/api/ca.crt
```

## Security model

- **Fail-closed by default:** `nosaic api run` refuses to bind unless both TLS
  (`cert` + `key`) and at least one authentication method (a bearer token or a
  `client-ca` for mTLS) are configured, or `nosaic api insecure on` is
  explicitly set.
- **Management VRF isolation:** `api vrf mgmt` binds the listening socket via
  `SO_BINDTODEVICE`, preventing `tcp_l3mdev_accept=1` from exposing the API on
  front-panel routed ports.
- **Secrets stay off `network.conf`:** bearer tokens are stored as salted
  SHA-256 hashes in `/mnt/data/secrets/api/tokens` (mode `0600`), surviving A/B
  upgrades and rollbacks without appearing in `config running` or `config save`.
- **Roles:** `viewer` tokens (and mTLS certificates with `OU=viewer`) may call
  read-only RPCs (`option idempotency_level = NO_SIDE_EFFECTS`); mutating RPCs
  and `PUT /v1/upgrade/image` require `admin`.
- **Honest capabilities:** operations unsupported by the running datapath
  (`switchapi.ErrUnsupported`) return `unimplemented` (HTTP 501 / gRPC
  `UNIMPLEMENTED`).

## Services (`nosaic.mgmt.v1`)

- **`SystemService`**: `GetSystemInfo`, `VerifyPorts`, `VerifyRoutes`, `VerifyDrift`.
- **`PortService`**: `ListPorts`, `GetPort`, `GetPortCounters`, `GetPortCPUCounters`, `SetPortAdmin`, `SetPortMTU`, `SetPortBreakout`.
- **`VLANService`**: `ListVLANs`, `AddVLAN`, `DeleteVLAN`, `SetPortVLAN`, `DeletePortVLAN`, `SetPortTunnel`, `SetPortTPID`, `AddSVI`, `DeleteSVI`.
- **`LAGService`**: `ListLAGs`, `AddLAG`, `DeleteLAG`, `SetLAGMembers`, `SetLAGOptions`, `SetLACPSystemPriority`.
- **`STPService`**: `GetSTP`, `SetSTP`, `SetSTPPort`.
- **`MLAGService`**: `GetMLAG`, `SetMLAG`, `SetLAGMLAG`.
- **`MACService`**: `ListFDB`, `GetMACAging`, `SetMACAging`.
- **`LLDPService`**: `ListLLDPNeighbors`, `GetLLDPConfig`, `SetLLDP`.
- **`VXLANService`**: `GetVXLAN`, `SetVTEP`, `AddVNI`, `DeleteVNI`.
- **`RouteService`**: `AddAddress`, `DeleteAddress`, `ListRoutes`, `AddRoute`, `DeleteRoute`.
- **`GatewayService`**: `ListVirtualGateways`, `SetVirtualMAC`, `AddVirtualGateway`, `DeleteVirtualGateway`.
- **`ACLService`**: `ListACLs`, `SetACL`, `DeleteACL`.
- **`FRRService`**: `GetFRRConfig`, `ConfigureFRR`, `GetBGPSummary`, `ListEVPNVNIs`, `ListBFDPeers`.
- **`ConfigService`**: `ListSettings`, `GetSetting`, `SetSetting`, `UnsetSetting`, `GetRunningConfig`, `GetStartupConfig`, `GetConfigDiff`, `ApplyConfig` (`dry_run` + `confirm_secs`), `ConfirmConfig`, `RollbackConfig`, `SaveConfig`.
- **`UpgradeService`**: `GetUpgradeStatus`, `CommitUpgrade`, `ConfirmUpgrade`, plus raw HTTP `PUT /v1/upgrade/image` (`?slot=a|b`, defaults to the inactive slot).
- **`TelemetryService`**: server-streaming `StreamCounters` (periodic ASIC + optional CPU-punt counters) and `WatchEvents` (port link, STP, and MLAG state-change events) over Connect, gRPC, and gRPC-Web.
- **`PlatformService`**: `GetPlatformStatus` (board identity, thermal sensors, fans, PSUs, locator beacon), `ListTransceivers` (SFF-8472/SFF-8636 DOM), and admin-only `SetBeacon` — serialized across processes with the `thermal` cooling loop via `/run/nosaic-platform.lock`.

## Hardware smoke check

Run the non-destructive smoke script from a management workstation against a
live switch:

```sh
TOKEN=<token> VIEWER_TOKEN=<viewer-token> \
  bash boot/virt/api-hw-smoke.sh https://<switch-mgmt-ip>:8443
```

Pass `FRONTPANEL_URL=https://<front-panel-ip>:8443` to also verify `api vrf mgmt`
isolation, and restart `nosd` on the switch between runs to confirm `api`
reconnects without restarting.

## Examples

Connect JSON query:

```sh
curl -fsS -H "Authorization: Bearer $TOKEN" \
  -H "Content-Type: application/json" \
  -d '{}' \
  https://switch:8443/nosaic.mgmt.v1.PortService/ListPorts
```

Stream a new squashfs image into the inactive A/B slot:

```sh
curl -fsS -X PUT -H "Authorization: Bearer $ADMIN_TOKEN" \
  --data-binary @rootfs.sqsh \
  https://switch:8443/v1/upgrade/image
```
