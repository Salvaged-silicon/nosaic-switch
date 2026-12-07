/* SPDX-License-Identifier: Apache-2.0 */

package controller

import (
	"fmt"
	"strings"

	"github.com/salvaged-silicon/nosaic-switch/internal/frr"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

// Drift describes a single mismatch between Desired (StateDB), hardware (nosd),
// and routing control plane (FRR).
type Drift struct {
	Plane    string `json:"plane"`  // "asic" or "frr"
	Object   string `json:"object"` // e.g. "vlan 700", "vni 50100"
	Expected string `json:"expected"`
	Actual   string `json:"actual"`
}

// VerifyDrift compares desired Config against actual hardware VLANs/VXLAN state
// from nosd and EVPN VNI state from FRR.
func VerifyDrift(desired *Config, actualVLANs []switchapi.VLAN, actualVXLAN *switchapi.VXLANConfig, frrVNIs []frr.EVPNVNI) []Drift {
	var out []Drift
	if desired == nil {
		return out
	}

	// 1. VLANs and SVIs: Desired <-> ASIC.
	haveVLAN := map[int]switchapi.VLAN{}
	for _, v := range actualVLANs {
		haveVLAN[v.VID] = v
	}
	for _, vid := range desired.VLANs {
		if _, ok := haveVLAN[vid]; !ok {
			out = append(out, Drift{
				Plane:    "asic",
				Object:   fmt.Sprintf("vlan %d", vid),
				Expected: "present",
				Actual:   "missing",
			})
		}
	}
	for _, vid := range desired.SVIs {
		v, ok := haveVLAN[vid]
		if !ok || !v.SVI {
			out = append(out, Drift{
				Plane:    "asic",
				Object:   fmt.Sprintf("svi vlan%d", vid),
				Expected: "present",
				Actual:   "missing",
			})
		}
	}

	// 2. VXLAN VTEP and VNIs: Desired <-> ASIC.
	if actualVXLAN != nil {
		if desired.VXLANVTEP != "" && actualVXLAN.VTEP != desired.VXLANVTEP {
			got := actualVXLAN.VTEP
			if got == "" {
				got = "(unset)"
			}
			out = append(out, Drift{
				Plane:    "asic",
				Object:   "vxlan vtep",
				Expected: desired.VXLANVTEP,
				Actual:   got,
			})
		}
		haveVNI := map[int]switchapi.VXLANVNI{}
		for _, v := range actualVXLAN.VNIs {
			haveVNI[v.VNI] = v
		}
		for _, want := range desired.VXLANVNIs {
			got, ok := haveVNI[want.VNI]
			if !ok {
				out = append(out, Drift{
					Plane:    "asic",
					Object:   fmt.Sprintf("vni %d", want.VNI),
					Expected: fmt.Sprintf("vlan %d (l3=%v)", want.VID, want.L3),
					Actual:   "missing",
				})
				continue
			}
			if got.VID != want.VID || got.L3 != want.L3 {
				out = append(out, Drift{
					Plane:    "asic",
					Object:   fmt.Sprintf("vni %d", want.VNI),
					Expected: fmt.Sprintf("vlan %d (l3=%v)", want.VID, want.L3),
					Actual:   fmt.Sprintf("vlan %d (l3=%v)", got.VID, got.L3),
				})
			}
		}
	}

	// 3. EVPN VNIs: Desired <-> FRR (only checked when FRR reported VNIs or
	// desired config declares VNIs and frrVNIs was queried).
	if frrVNIs != nil {
		haveFRR := map[int]frr.EVPNVNI{}
		for _, fv := range frrVNIs {
			if fv.VNI == 0 {
				out = append(out, Drift{
					Plane:    "frr",
					Object:   fmt.Sprintf("evpn %s", fv.VXLANIf),
					Expected: "non-zero VNI",
					Actual:   "VNI 0",
				})
				continue
			}
			haveFRR[fv.VNI] = fv
		}
		for _, want := range desired.VXLANVNIs {
			fv, ok := haveFRR[want.VNI]
			wantType := "L2"
			if want.L3 {
				wantType = "L3"
			}
			if !ok {
				out = append(out, Drift{
					Plane:    "frr",
					Object:   fmt.Sprintf("evpn vni %d", want.VNI),
					Expected: fmt.Sprintf("%s vxlan%d", wantType, want.VNI),
					Actual:   "missing in FRR",
				})
				continue
			}
			if !strings.EqualFold(fv.Type, wantType) {
				out = append(out, Drift{
					Plane:    "frr",
					Object:   fmt.Sprintf("evpn vni %d", want.VNI),
					Expected: wantType,
					Actual:   fv.Type,
				})
			}
			if fv.VXLANIf == "" || fv.VXLANIf == "None" {
				out = append(out, Drift{
					Plane:    "frr",
					Object:   fmt.Sprintf("evpn vni %d", want.VNI),
					Expected: fmt.Sprintf("vxlan%d", want.VNI),
					Actual:   "no vxlan interface",
				})
			}
		}
	}

	return out
}
