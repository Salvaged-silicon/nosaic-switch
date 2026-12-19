/* SPDX-License-Identifier: Apache-2.0 */

package verify

import (
	"encoding/binary"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"

	nosdclient "github.com/salvaged-silicon/nosaic-switch/internal/nosd/client"
)

func TestCheckPortsVerdicts(t *testing.T) {
	ports := []nosdclient.ASICPort{
		{Name: "swp1", Enabled: 1, Link: 1, PVID: 1001, WantVLAN: 1001, STP: 4, CPUMember: 1, FrameMax: 9000},
		{Name: "swp2", Enabled: 1, Link: 1, PVID: 10, STP: 1, Switched: 1},
		{Name: "swp3", Enabled: 0, Link: 0, PVID: 1003, WantVLAN: 1003, STP: 4, CPUMember: 1},
		{Name: "swp4", Enabled: 1, Link: 1, PVID: 1004, WantVLAN: 1004, STP: 4, CPUMember: 0},
	}
	linuxFn := func(name string) LinuxPort {
		return LinuxPort{Present: true, Up: true, MTU: 1500, Addr: "10.0.0.1/24"}
	}
	checks, bad := CheckPorts(ports, linuxFn)
	if len(checks) != 4 {
		t.Fatalf("got %d checks, want 4", len(checks))
	}
	if bad != 2 {
		t.Fatalf("bad = %d, want 2 (swp3 disabled + swp4 missing CPU)", bad)
	}
	if checks[0].Problem || checks[0].Verdict != "" {
		t.Fatalf("swp1 should be clean: %+v", checks[0])
	}
	if !checks[1].Info || checks[1].Problem {
		t.Fatalf("swp2 switched+blocked should be info, not problem: %+v", checks[1])
	}
	if !checks[2].Problem || !strings.Contains(checks[2].Verdict, "DISABLED") {
		t.Fatalf("swp3 expected disabled problem: %+v", checks[2])
	}
	if !checks[3].Problem || !strings.Contains(checks[3].Verdict, "CPU NOT IN VLAN") {
		t.Fatalf("swp4 expected CPU missing problem: %+v", checks[3])
	}
}

func TestCheckRoutes(t *testing.T) {
	toHex := func(a, b, c, d byte) string {
		v := binary.NativeEndian.Uint32([]byte{a, b, c, d})
		return fmt.Sprintf("%08X", v)
	}
	content := strings.Join([]string{
		"Iface\tDestination\tGateway\tFlags\tRefCnt\tUse\tMetric\tMask",
		fmt.Sprintf("swp1\t%s\t%s\t0003\t0\t0\t0\t%s", toHex(10, 0, 0, 0), toHex(0, 0, 0, 0), toHex(255, 255, 255, 0)),
		fmt.Sprintf("swp1\t%s\t%s\t0003\t0\t0\t0\t%s", toHex(192, 0, 2, 0), toHex(10, 0, 0, 2), toHex(255, 255, 255, 0)),
		fmt.Sprintf("swp2\t%s\t%s\t0003\t0\t0\t0\t%s", toHex(198, 51, 100, 0), toHex(10, 0, 1, 2), toHex(255, 255, 255, 0)),
	}, "\n") + "\n"
	procFile := filepath.Join(t.TempDir(), "route")
	if err := os.WriteFile(procFile, []byte(content), 0o644); err != nil {
		t.Fatal(err)
	}

	chip := []nosdclient.ASICRoute{
		{Prefix: "192.0.2.0/24", ECMP: 1},
		{Prefix: "203.0.113.0/24"},
	}
	sum, err := CheckRoutes(chip, procFile)
	if err != nil {
		t.Fatalf("CheckRoutes: %v", err)
	}
	if sum.Attached != 1 || sum.Missing != 1 || sum.OnlyASIC != 1 {
		t.Fatalf("unexpected counts: %+v", sum)
	}
}
