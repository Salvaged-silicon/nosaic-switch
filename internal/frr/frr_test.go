/* SPDX-License-Identifier: Apache-2.0 */

package frr

import "testing"

func TestParseBGPSummary(t *testing.T) {
	in := []byte(`{
  "routerId": "10.255.0.1",
  "as": 65001,
  "peers": {
    "10.255.0.2": {
      "remoteAs": 65002,
      "msgRcvd": 47,
      "msgSent": 55,
      "peerUptime": "00:05:12",
      "state": "Established",
      "pfxRcd": 2,
      "pfxSnt": 3
    }
  }
}`)
	s, err := ParseBGPSummary(in)
	if err != nil {
		t.Fatal(err)
	}
	if s.RouterID != "10.255.0.1" || s.LocalAS != 65001 || len(s.Peers) != 1 {
		t.Fatalf("unexpected summary: %+v", s)
	}
	if s.Peers[0].Neighbor != "10.255.0.2" || s.Peers[0].State != "Established" || s.Peers[0].PfxRcd != 2 {
		t.Fatalf("unexpected peer: %+v", s.Peers[0])
	}
}

func TestParseEVPNVNIs(t *testing.T) {
	in := []byte(`{
  "10700": {"vni": 10700, "type": "L2", "vxlanIf": "vxlan10700", "numMacs": 2, "numArpNd": 1, "numRemoteVteps": 1, "tenantVrf": "default"},
  "50100": {"vni": 50100, "type": "L3", "vxlanIf": "vxlan50100", "numMacs": 1, "numArpNd": 1, "numRemoteVteps": "n/a", "tenantVrf": "tenant-a"}
}`)
	vnis, err := ParseEVPNVNIs(in)
	if err != nil {
		t.Fatal(err)
	}
	if len(vnis) != 2 || vnis[0].VNI != 10700 || vnis[0].NumRemoteVT != "1" ||
		vnis[1].VNI != 50100 || vnis[1].NumRemoteVT != "n/a" || vnis[1].TenantVRF != "tenant-a" {
		t.Fatalf("unexpected vnis: %+v", vnis)
	}
}

func TestParseBFDPeers(t *testing.T) {
	in := []byte(`[
  {"peer": "10.0.0.2", "interface": "vlan4090", "vrf": "default", "status": "up", "receive-interval": 300, "transmit-interval": 300, "detect-multiplier": 3}
]`)
	peers, err := ParseBFDPeers(in)
	if err != nil {
		t.Fatal(err)
	}
	if len(peers) != 1 || peers[0].Peer != "10.0.0.2" || peers[0].Status != "up" {
		t.Fatalf("unexpected peers: %+v", peers)
	}
}

func TestDiffConfig(t *testing.T) {
	saved := "Building configuration...\n!\nrouter bgp 65001\n bgp router-id 10.255.0.1\nend\n"
	running := "Current configuration:\n!\nrouter bgp 65001\n bgp router-id 10.255.0.1\n neighbor 10.255.0.2 remote-as 65002\nend\n"
	diff := DiffConfig(saved, running)
	want := "+  neighbor 10.255.0.2 remote-as 65002\n"
	if diff != want {
		t.Fatalf("got %q, want %q", diff, want)
	}
	if d := DiffConfig(saved, saved); d != "" {
		t.Fatalf("expected empty diff, got %q", d)
	}
}
