/* SPDX-License-Identifier: Apache-2.0 */

package main

import (
	"strings"
	"testing"

	"github.com/salvaged-silicon/nosaic-switch/internal/nosd/mem"
)

func TestSwitchportTrunkAddPreservesAndRefusesUntaggedRetag(t *testing.T) {
	sw := mem.New(mem.Config{Ports: 2, Caps: mem.DefaultCaps()})
	for _, vid := range []int{10, 20, 30, 40} {
		if err := sw.AddVLAN(vid); err != nil {
			t.Fatal(err)
		}
	}
	// Start with trunk 20 native 10 on swp1.
	if err := applySwitchportCmd(sw, []string{"swp1", "trunk", "20", "native", "10"}); err != nil {
		t.Fatal(err)
	}

	// Attempting to trunk-add the native untagged VLAN 10 must be refused
	// before any VLAN in the batch is modified.
	err := applySwitchportCmd(sw, []string{"swp1", "trunk", "add", "10,30"})
	if err == nil || !strings.Contains(err.Error(), "untagged") {
		t.Fatalf("expected error refusing to retag native vlan 10, got: %v", err)
	}

	// Adding tagged VLANs 30,40 preserves native 10 and tagged 20.
	if err := applySwitchportCmd(sw, []string{"swp1", "trunk", "add", "30,40"}); err != nil {
		t.Fatalf("trunk add 30,40 failed: %v", err)
	}
	vlans, err := sw.VLANs()
	if err != nil {
		t.Fatal(err)
	}
	got := map[int]bool{} // vid -> tagged
	for _, v := range vlans {
		for _, m := range v.Members {
			if m.Port == "swp1" {
				got[v.VID] = m.Tagged
			}
		}
	}
	if tagged, ok := got[10]; !ok || tagged {
		t.Fatalf("expected vlan 10 to stay untagged, got ok=%v tagged=%v", ok, tagged)
	}
	for _, vid := range []int{20, 30, 40} {
		if tagged, ok := got[vid]; !ok || !tagged {
			t.Fatalf("expected vlan %d tagged on swp1, got ok=%v tagged=%v", vid, ok, tagged)
		}
	}

	// Removing VLAN 30 leaves 10 (untagged), 20, 40 intact.
	if err := applySwitchportCmd(sw, []string{"swp1", "trunk", "del", "30"}); err != nil {
		t.Fatalf("trunk del 30 failed: %v", err)
	}
	vlans, _ = sw.VLANs()
	for _, v := range vlans {
		for _, m := range v.Members {
			if m.Port == "swp1" && v.VID == 30 {
				t.Fatal("vlan 30 still present on swp1 after trunk del")
			}
		}
	}
}
