/* SPDX-License-Identifier: Apache-2.0 */

package upgrade

import (
	"bufio"
	"os"
	"path/filepath"
	"strings"
)

// mountsPath is the kernel's mount table, overridden in unit tests.
var mountsPath = "/proc/mounts"

// dosDataDisk finds the disk whose slots a running DOS-table board boots, from
// the partition its data filesystem is mounted from.
//
// A DOS table has no partition names, so findGPTDisk sees nothing, and Local()
// used to fall back to writing the slot as a file on the data filesystem: the
// install reported success, and the initramfs booted the file -- warning that
// it is not where a slot belongs -- while the slot partition the installer
// laid out sat unused. Found on the EX2200-C, a board with a raw first
// partition for the firmware, slots in 2 and 3 and data in 4.
//
// The data partition is found by its filesystem label at boot, wherever it is,
// and the slots were written beside it, so its disk is the answer. Not "sda":
// the EX2200-C's sda is its internal flash, holding Junos, and NOSaic is on
// the USB stick, sdb.
//
// Only the layout every DOS board with a raw boot partition uses is accepted:
// exactly four unnamed partitions, data the fourth. Anything else returns ""
// and changes nothing, because a guess here is a write. The Nexus 3172TQ's
// loader needs data in partition 3 and slot B in 4, and the conventional slot
// indexes would put slot B on its data partition.
func dosDataDisk(mounts, sysRoot string) string {
	src := mountSource(mounts, "/mnt/data")
	if !strings.HasPrefix(src, "/dev/") {
		return ""
	}
	part := filepath.Base(src)
	entries, err := os.ReadDir(sysRoot)
	if err != nil {
		return ""
	}
	for _, e := range entries {
		disk := e.Name()
		if _, err := os.Stat(filepath.Join(sysRoot, disk, part)); err != nil {
			continue
		}
		parts, ok, err := readSysfsPartitions(sysRoot, "/dev/"+disk)
		if !ok || err != nil || len(parts) != 4 {
			return ""
		}
		for _, p := range parts {
			if p.Name != "" {
				return "" // named partitions are GPT, and findGPTDisk's to find
			}
		}
		if filepath.Base(parts[3].DevPath) != part {
			return ""
		}
		return "/dev/" + disk
	}
	return ""
}

// mountSource is the device mounted at dir, or "".
func mountSource(mounts, dir string) string {
	f, err := os.Open(mounts)
	if err != nil {
		return ""
	}
	defer f.Close()
	sc := bufio.NewScanner(f)
	for sc.Scan() {
		fields := strings.Fields(sc.Text())
		if len(fields) >= 2 && fields[1] == dir {
			return fields[0]
		}
	}
	return ""
}

// isMounted reports whether a device is the source of any mount.
func isMounted(mounts, dev string) bool {
	f, err := os.Open(mounts)
	if err != nil {
		return false
	}
	defer f.Close()
	sc := bufio.NewScanner(f)
	for sc.Scan() {
		fields := strings.Fields(sc.Text())
		if len(fields) >= 1 && fields[0] == dev {
			return true
		}
	}
	return false
}
