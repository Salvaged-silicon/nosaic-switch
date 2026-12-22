#!/usr/bin/env bash
# Non-destructive hardware validation for NOSaic's Connect-RPC Management API.
#
# Run from a workstation that can reach the switch's management VRF address:
#
#   TOKEN=<viewer-or-admin-token> \
#   bash boot/virt/api-hw-smoke.sh https://<mgmt-ip>:8443
#
# Optional environment variables:
#   CACERT=/path/to/ca.crt      verify server TLS against a custom CA (or CURL_INSECURE=1 for self-signed)
#   VIEWER_TOKEN=<token>        if set, also verifies viewer is refused on write RPCs (permission_denied)
#   FRONTPANEL_URL=https://...  if set, verifies VRF binding refuses connections on front-panel IP
set -euo pipefail

URL="${1:-}"
[ -n "$URL" ] || { echo "usage: TOKEN=<token> $0 https://<switch-mgmt-ip>:8443" >&2; exit 2; }
[ -n "${TOKEN:-}" ] || { echo "TOKEN environment variable is required" >&2; exit 2; }

CURL_ARGS=(-sS --connect-timeout 5 --max-time 15)
if [ -n "${CACERT:-}" ]; then
    CURL_ARGS+=(--cacert "$CACERT")
elif [ "${CURL_INSECURE:-0}" = "1" ]; then
    CURL_ARGS+=(-k)
fi

pass() { printf "  OK    %s\n" "$1"; }
fail() { printf "  FAIL  %s\n" "$1" >&2; exit 1; }

echo "=== NOSaic Management API hardware smoke check ($URL) ==="

# 1. Public liveness probe.
out=$(curl "${CURL_ARGS[@]}" "$URL/healthz")
echo "$out" | grep -q '"ok":true' && pass "GET /healthz" || fail "GET /healthz: $out"

# 2. Unauthenticated Connect call must be refused.
out=$(curl "${CURL_ARGS[@]}" -H 'Content-Type: application/json' -d '{}' \
    "$URL/nosaic.mgmt.v1.SystemService/GetSystemInfo")
echo "$out" | grep -q '"code":"unauthenticated"' \
    && pass "unauthenticated GetSystemInfo rejected" \
    || fail "expected unauthenticated error, got: $out"

# 3. Authenticated read calls across core subsystems.
call_ok() {
    local svc="$1" body="${2:-{}}" expect="$3"
    local res
    res=$(curl "${CURL_ARGS[@]}" -f \
        -H "Authorization: Bearer $TOKEN" \
        -H 'Content-Type: application/json' \
        -d "$body" "$URL/$svc") || fail "$svc HTTP error"
    echo "$res" | grep -q "$expect" && pass "$svc" || fail "$svc unexpected body: $res"
}

call_ok "nosaic.mgmt.v1.SystemService/GetSystemInfo" '{}' '"capabilities"'
call_ok "nosaic.mgmt.v1.PortService/ListPorts" '{}' '"ports"'
call_ok "nosaic.mgmt.v1.PortService/GetPortCounters" '{}' '"ports"'
call_ok "nosaic.mgmt.v1.ConfigService/ListSettings" '{}' '"settings"'
call_ok "nosaic.mgmt.v1.UpgradeService/GetUpgradeStatus" '{}' '"activeSlot"'

# PlatformService is optional (virt has no platform HAL -> unimplemented).
plat=$(curl "${CURL_ARGS[@]}" \
    -H "Authorization: Bearer $TOKEN" \
    -H 'Content-Type: application/json' \
    -d '{}' "$URL/nosaic.mgmt.v1.PlatformService/GetPlatformStatus")
if echo "$plat" | grep -Eq '"temperatures"|"fans"|"identity"|"code":"unimplemented"'; then
    pass "PlatformService/GetPlatformStatus"
else
    fail "PlatformService/GetPlatformStatus unexpected: $plat"
fi

# 4. Viewer role must be refused on mutating RPCs.
if [ -n "${VIEWER_TOKEN:-}" ]; then
    res=$(curl "${CURL_ARGS[@]}" \
        -H "Authorization: Bearer $VIEWER_TOKEN" \
        -H 'Content-Type: application/json' \
        -d '{"name":"api_hw_smoke_noop","value":"1"}' \
        "$URL/nosaic.mgmt.v1.ConfigService/SetSetting")
    echo "$res" | grep -q '"code":"permission_denied"' \
        && pass "viewer token refused on ConfigService/SetSetting" \
        || fail "expected permission_denied for viewer, got: $res"
fi

# 5. Optional VRF isolation check against a front-panel IP.
if [ -n "${FRONTPANEL_URL:-}" ]; then
    if curl -sS --connect-timeout 3 -k "$FRONTPANEL_URL/healthz" >/dev/null 2>&1; then
        fail "management API unexpectedly answered on front-panel URL $FRONTPANEL_URL"
    else
        pass "front-panel isolation ($FRONTPANEL_URL unreachable)"
    fi
fi

echo "OK — management API hardware smoke check passed"
