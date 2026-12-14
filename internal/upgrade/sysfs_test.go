/* SPDX-License-Identifier: Apache-2.0 */

package upgrade

import (
	"bytes"
	"fmt"
	"os"
	"path/filepath"
	"testing"
)

func makeFakeSysfsS6000(t *testing.T, root string) {
	t.Helper()
	type spec struct {
		dev   string
		start int64
		size  int64
		name  string
	}
	parts := []spec{
		{"sda1", 2048, 2048, "GRUB-BOOT"},
		{"sda2", 4096, 262144, "ONIE-BOOT"},
		{"sda3", 266240, 262144, "PLATFORM-DIAG"},
		{"sda4", 528384, 131072, "nosaic-boot"},
		{"sda5", 659456, 1048576, "nosaic-slot-a"},
		{"sda6", 1708032, 1048576, "nosaic-slot-b"},
		{"sda7", 2756608, 2097152, "nosaic-data"},
	}
	for _, p := range parts {
		dir := filepath.Join(root, "sda", p.dev)
		if err := os.MkdirAll(dir, 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(dir, "start"), []byte(fmt.Sprintf("%d\n", p.start)), 0o644); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(dir, "size"), []byte(fmt.Sprintf("%d\n", p.size)), 0o644); err != nil {
			t.Fatal(err)
		}
		ue := fmt.Sprintf("DEVNAME=%s\nPARTNAME=%s\n", p.dev, p.name)
		if err := os.WriteFile(filepath.Join(dir, "uevent"), []byte(ue), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	// Ensure loop devices are ignored by findGPTDisk.
	if err := os.MkdirAll(filepath.Join(root, "loop0"), 0o755); err != nil {
		t.Fatal(err)
	}
}

func TestSysfsPartitionsAndFindGPTDisk(t *testing.T) {
	sysRoot := t.TempDir()
	makeFakeSysfsS6000(t, sysRoot)

	got, err := findGPTDisk(sysRoot, 0, false)
	if err != nil || got != "/dev/sda" {
		t.Fatalf("findGPTDisk() = (%q, %v), want (/dev/sda, nil)", got, err)
	}

	// Add a second disk sdb with stale NOSaic GPT partitions -> ambiguous without
	// root match, disambiguated when rootStart matches sda5 (659456).
	for _, p := range []struct {
		dev   string
		start int64
		size  int64
		name  string
	}{
		{"sdb1", 2048, 1048576, "nosaic-slot-a"},
		{"sdb2", 1050624, 1048576, "nosaic-slot-b"},
	} {
		dir := filepath.Join(sysRoot, "sdb", p.dev)
		if err := os.MkdirAll(dir, 0o755); err != nil {
			t.Fatal(err)
		}
		_ = os.WriteFile(filepath.Join(dir, "start"), []byte(fmt.Sprintf("%d\n", p.start)), 0o644)
		_ = os.WriteFile(filepath.Join(dir, "size"), []byte(fmt.Sprintf("%d\n", p.size)), 0o644)
		_ = os.WriteFile(filepath.Join(dir, "uevent"), []byte(fmt.Sprintf("DEVNAME=%s\nPARTNAME=%s\n", p.dev, p.name)), 0o644)
	}
	if _, err := findGPTDisk(sysRoot, 0, false); err == nil {
		t.Fatal("expected error when multiple disks carry NOSaic GPT slots and root is unknown")
	}
	if got, err := findGPTDisk(sysRoot, 659456, true); err != nil || got != "/dev/sda" {
		t.Fatalf("expected rootStart 659456 to disambiguate to /dev/sda, got (%q, %v)", got, err)
	}

	parts, ok, err := readSysfsPartitions(sysRoot, "/dev/sda")
	if err != nil || !ok {
		t.Fatalf("readSysfsPartitions failed: ok=%v err=%v", ok, err)
	}
	if len(parts) != 7 {
		t.Fatalf("expected 7 partitions, got %d", len(parts))
	}
	pA, ok := findPartition(parts, "nosaic-slot-a", 1)
	if !ok || pA.Start != 659456 || pA.DevPath != "/dev/sda5" {
		t.Fatalf("unexpected nosaic-slot-a: %+v (ok=%v)", pA, ok)
	}
	pB, ok := findPartition(parts, "nosaic-slot-b", 2)
	if !ok || pB.Start != 1708032 || pB.DevPath != "/dev/sda6" {
		t.Fatalf("unexpected nosaic-slot-b: %+v (ok=%v)", pB, ok)
	}
}

func TestOnlineGPTInstallWithoutSfdiskOrDebugfs(t *testing.T) {
	dir := t.TempDir()
	sysRoot := filepath.Join(dir, "sysblock")

	// Tiny 2-slot disk image backed by sysfs entries so Install seeks into diskFile
	// without needing root /dev/sda5, and with PATH emptied so sfdisk/debugfs
	// cannot be executed.
	diskFile := filepath.Join(dir, "fakedisk")
	if err := os.WriteFile(diskFile, make([]byte, 128*512), 0o644); err != nil {
		t.Fatal(err)
	}
	for _, p := range []struct {
		sub   string
		start int64
		size  int64
		name  string
	}{
		{"fakedisk1", 10, 32, "nosaic-slot-a"},
		{"fakedisk2", 50, 32, "nosaic-slot-b"},
	} {
		pdir := filepath.Join(sysRoot, "fakedisk", p.sub)
		if err := os.MkdirAll(pdir, 0o755); err != nil {
			t.Fatal(err)
		}
		_ = os.WriteFile(filepath.Join(pdir, "start"), []byte(fmt.Sprintf("%d\n", p.start)), 0o644)
		_ = os.WriteFile(filepath.Join(pdir, "size"), []byte(fmt.Sprintf("%d\n", p.size)), 0o644)
		_ = os.WriteFile(filepath.Join(pdir, "uevent"), []byte(fmt.Sprintf("PARTNAME=%s\n", p.name)), 0o644)
	}

	bootMount := filepath.Join(dir, "mntboot")
	if err := os.MkdirAll(filepath.Join(bootMount, "boot"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(bootMount, "boot", "active"), []byte("a\n"), 0o644); err != nil {
		t.Fatal(err)
	}

	img := filepath.Join(dir, "rootfs.sqsh")
	payload := append([]byte("hsqs"), bytes.Repeat([]byte{0xab}, 4092)...)
	if err := os.WriteFile(img, payload, 0o644); err != nil {
		t.Fatal(err)
	}

	origSys := sysBlockRoot
	sysBlockRoot = sysRoot
	defer func() { sysBlockRoot = origSys }()
	t.Setenv("PATH", "")

	d := Disk{Path: diskFile, Data: bootMount, Files: false}

	// Refuses overwriting active slot a.
	if err := Install(d, "a", img); err == nil {
		t.Fatal("expected refusal when installing into active slot a")
	}

	// Installs into inactive slot b using pure-Go sysfs + mounted boot state.
	if err := Install(d, "b", img); err != nil {
		t.Fatalf("Install(b) failed without sfdisk/debugfs: %v", err)
	}

	st, err := Status(d)
	if err != nil {
		t.Fatal(err)
	}
	if st.Active != "a" || st.Trial != "b" || st.Tries != 0 {
		t.Fatalf("unexpected state after install: %+v", st)
	}

	// Verify image landed at sector 50*512.
	raw, err := os.ReadFile(diskFile)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(raw[50*512:50*512+len(payload)], payload) {
		t.Fatal("slot b bytes on disk do not match installed squashfs image")
	}

	// Commit flips active -> b and clears trial.
	slot, err := Commit(d)
	if err != nil || slot != "b" {
		t.Fatalf("Commit failed: slot=%q err=%v", slot, err)
	}
	st, _ = Status(d)
	if st.Active != "b" || st.Trial != "" {
		t.Fatalf("unexpected state after commit: %+v", st)
	}
}
