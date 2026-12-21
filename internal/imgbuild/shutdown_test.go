package imgbuild

import (
	"slices"
	"strings"
	"testing"
)

// The shutdown leaves the data partition read-only, so the next boot does
// not replay its journal, and does the root first, because the overlay root
// writes its upper layer onto the data partition.
func TestShutdownRemountsReadOnly(t *testing.T) {
	data := strings.Index(shutdownScript, "mount -o remount,ro /mnt/data")
	over := strings.Index(shutdownScript, "mount -o remount,ro / ")
	reboot := strings.Index(shutdownScript, "busybox reboot -f")
	if over < 0 || data < 0 {
		t.Fatal("the shutdown script does not remount the root and /mnt/data read-only")
	}
	if !(over < data && data < reboot) {
		t.Fatal("remounts must run root first, then /mnt/data, before the reboot")
	}
	if strings.Index(shutdownScript, "sync") > over {
		t.Fatal("sync must run before the remounts")
	}
}

// A login shell gets /sbin, so `doas reboot` finds /sbin/reboot: doas
// looks the command up in the caller's PATH.
func TestProfileHasSbin(t *testing.T) {
	var path []string
	for _, l := range strings.Split(loginProfile, "\n") {
		if v, ok := strings.CutPrefix(l, "export PATH="); ok {
			path = strings.Split(v, ":")
		}
	}
	for _, d := range []string{"/usr/sbin", "/sbin", "/usr/bin", "/bin"} {
		if !slices.Contains(path, d) {
			t.Fatalf("/etc/profile's PATH %v lacks %s", path, d)
		}
	}
}
