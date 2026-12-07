/* SPDX-License-Identifier: Apache-2.0 */

package controller

import (
	"testing"

	"github.com/salvaged-silicon/nosaic-switch/internal/frr"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

func TestVerifyDriftClean(t *testing.T) {
	desired, _ := ParseNetworkConf(`
vlan 700
svi 700
vxlan vtep 10.255.0.1
vxlan vni 10700 vlan 700
vxlan vni 50100 vrf tenant-a vlan 1400
`)
	vlans := []switchapi.VLAN{{VID: 700, SVI: true}}
	vxlan := &switchapi.VXLANConfig{
		VTEP: "10.255.0.1",
		VNIs: []switchapi.VXLANVNI{
			{VNI: 10700, VID: 700, L3: false},
			{VNI: 50100, VID: 1400, VRF: "tenant-a", L3: true},
		},
	}
	frrVNIs := []frr.EVPNVNI{
		{VNI: 10700, Type: "L2", VXLANIf: "vxlan10700", TenantVRF: "default"},
		{VNI: 50100, Type: "L3", VXLANIf: "vxlan50100", TenantVRF: "tenant-a"},
	}

	if drift := VerifyDrift(desired, vlans, vxlan, frrVNIs); len(drift) != 0 {
		t.Fatalf("expected 0 drift items, got %+v", drift)
	}
}

func TestVerifyDriftDetectsMissingAndMismatch(t *testing.T) {
	desired, _ := ParseNetworkConf(`
vlan 700
svi 700
vxlan vtep 10.255.0.1
vxlan vni 10700 vlan 700
vxlan vni 50100 vrf tenant-a vlan 1400
`)
	vlans := []switchapi.VLAN{} // missing vlan 700 & svi
	vxlan := &switchapi.VXLANConfig{
		VTEP: "10.255.0.1",
		VNIs: []switchapi.VXLANVNI{
			{VNI: 10700, VID: 700, L3: false},
			// 50100 missing in ASIC
		},
	}
	frrVNIs := []frr.EVPNVNI{
		{VNI: 0, Type: "L2", VXLANIf: "vxlan10700"},     // BusyBox VNI-0 bug
		{VNI: 50100, Type: "L2", VXLANIf: "vxlan50100"}, // L3 VNI showing as L2 in FRR
	}

	drift := VerifyDrift(desired, vlans, vxlan, frrVNIs)
	if len(drift) < 5 {
		t.Fatalf("expected at least 5 drift items (vlan, svi, asic vni 50100, frr vni 0, frr vni 10700 missing, frr 50100 L2!=L3), got %d: %+v", len(drift), drift)
	}
}
