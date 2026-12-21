/* SPDX-License-Identifier: Apache-2.0 */

package upgrade

import (
	"fmt"
	"os"
	"path/filepath"
	"testing"
)

// fakeDOS lays out /sys/block/<disk>/<disk><n> for unnamed (DOS) partitions.
func fakeDOS(t *testing.T, root, disk string, n int) {
	t.Helper()
	for i := 1; i <= n; i++ {
		dir := filepath.Join(root, disk, fmt.Sprintf("%s%d", disk, i))
		if err := os.MkdirAll(dir, 0o755); err != nil {
			t.Fatal(err)
		}
		for f, v := range map[string]string{
			"start":  fmt.Sprintf("%d\n", 2048*i),
			"size":   "2048\n",
			"uevent": fmt.Sprintf("DEVNAME=%s%d\nPARTN=%d\n", disk, i, i),
		} {
			if err := os.WriteFile(filepath.Join(dir, f), []byte(v), 0o644); err != nil {
				t.Fatal(err)
			}
		}
	}
}

func mounts(t *testing.T, lines string) string {
	t.Helper()
	p := filepath.Join(t.TempDir(), "mounts")
	if err := os.WriteFile(p, []byte(lines), 0o644); err != nil {
		t.Fatal(err)
	}
	return p
}

// The EX2200-C: Junos's internal flash is sda (four FreeBSD slices), NOSaic is
// on the USB stick, sdb. The slots are the stick's, because its data is.
func TestDOSDataDiskIsTheDiskTheDataIsOn(t *testing.T) {
	root := t.TempDir()
	fakeDOS(t, root, "sda", 4)
	fakeDOS(t, root, "sdb", 4)
	m := mounts(t, "/dev/sdb4 /mnt/data ext4 rw 0 0\noverlay / overlay rw 0 0\n")
	if got := dosDataDisk(m, root); got != "/dev/sdb" {
		t.Errorf("dosDataDisk = %q, want /dev/sdb", got)
	}
}

// The Nexus 3172TQ keeps data in partition 3 and slot B in 4. The
// conventional indexes would write slot B over its data, so its layout must
// not be taken for this one.
func TestDOSDataDiskRefusesDataOutsidePartitionFour(t *testing.T) {
	root := t.TempDir()
	fakeDOS(t, root, "sda", 4)
	m := mounts(t, "/dev/sda3 /mnt/data ext4 rw 0 0\n")
	if got := dosDataDisk(m, root); got != "" {
		t.Errorf("dosDataDisk = %q for data on partition 3, want nothing", got)
	}
}

func TestDOSDataDiskRefusesOtherShapes(t *testing.T) {
	root := t.TempDir()
	fakeDOS(t, root, "sda", 5)
	if got := dosDataDisk(mounts(t, "/dev/sda4 /mnt/data ext4 rw 0 0\n"), root); got != "" {
		t.Errorf("five partitions: dosDataDisk = %q, want nothing", got)
	}
	if got := dosDataDisk(mounts(t, "tmpfs /mnt/data tmpfs rw 0 0\n"), root); got != "" {
		t.Errorf("a RAM boot's tmpfs data: dosDataDisk = %q, want nothing", got)
	}
}

func TestIsMounted(t *testing.T) {
	m := mounts(t, "/dev/sdb4 /mnt/data ext4 rw 0 0\n")
	if !isMounted(m, "/dev/sdb4") || isMounted(m, "/dev/sdb3") {
		t.Error("isMounted does not read the mount table")
	}
}
