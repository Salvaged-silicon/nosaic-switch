/* SPDX-License-Identifier: Apache-2.0 */

package frr

import (
	"reflect"
	"strings"
	"testing"
)

func TestReloadPlanNoChange(t *testing.T) {
	cfg := `Building configuration...
!
frr version 10.2
frr defaults traditional
hostname sw01
service integrated-vtysh-config
!
vrf tenant-a
 vni 50100
exit-vrf
!
router bgp 65001
 bgp router-id 10.255.0.1
 neighbor 10.255.0.2 remote-as 65002
 !
 address-family l2vpn evpn
  neighbor 10.255.0.2 activate
  advertise-all-vni
 exit-address-family
exit
!
end
`
	if plan := ReloadPlan(cfg, cfg); len(plan) != 0 {
		t.Fatalf("expected empty plan for identical configs, got %v", plan)
	}
}

func TestReloadPlanIncrementalBGPAndEVPN(t *testing.T) {
	running := `
vrf tenant-a
 vni 50100
exit-vrf
router bgp 65001
 bgp router-id 10.255.0.1
 neighbor 10.255.0.2 remote-as 65002
 neighbor 10.255.0.3 remote-as 65003
 address-family l2vpn evpn
  neighbor 10.255.0.2 activate
  neighbor 10.255.0.3 activate
  advertise-all-vni
 exit-address-family
exit
`
	target := `
vrf tenant-a
 vni 50100
exit-vrf
router bgp 65001
 bgp router-id 10.255.0.1
 neighbor 10.255.0.2 remote-as 65002
 neighbor 10.255.0.2 bfd
 address-family l2vpn evpn
  neighbor 10.255.0.2 activate
  advertise-all-vni
  autort rfc8365-compatible
 exit-address-family
exit
`
	plan := ReloadPlan(running, target)
	want := []string{
		"router bgp 65001",
		"no neighbor 10.255.0.3 remote-as 65003",
		"neighbor 10.255.0.2 bfd",
		"exit",
		"router bgp 65001",
		"address-family l2vpn evpn",
		"no neighbor 10.255.0.3 activate",
		"autort rfc8365-compatible",
		"exit-address-family",
		"exit",
	}
	if !reflect.DeepEqual(plan, want) {
		t.Fatalf("plan mismatch:\n got: %#v\nwant: %#v", plan, want)
	}
}

func TestReloadPlanRemovesVRFBGPBeforeDefaultBGP(t *testing.T) {
	running := `
router bgp 65001
 bgp router-id 10.255.0.1
exit
router bgp 65001 vrf tenant-a
 address-family ipv4 unicast
  redistribute connected
 exit-address-family
exit
`
	plan := ReloadPlan(running, "")
	joined := strings.Join(plan, "\n")
	vrfIdx := strings.Index(joined, "no router bgp 65001 vrf tenant-a")
	defIdx := strings.Index(joined, "no router bgp 65001\n")
	if vrfIdx < 0 || (defIdx >= 0 && vrfIdx > defIdx) {
		t.Fatalf("expected VRF BGP instance to be removed before default BGP instance, got: %v", plan)
	}
}

func TestReloadPlanAddsNewBFDBlock(t *testing.T) {
	target := `
bfd
 profile fast
  receive-interval 300
  transmit-interval 300
  detect-multiplier 3
 exit
exit
`
	plan := ReloadPlan("", target)
	want := []string{
		"bfd",
		"profile fast",
		"receive-interval 300",
		"transmit-interval 300",
		"detect-multiplier 3",
		"exit",
		"exit",
	}
	if !reflect.DeepEqual(plan, want) {
		t.Fatalf("plan mismatch:\n got: %#v\nwant: %#v", plan, want)
	}
}
