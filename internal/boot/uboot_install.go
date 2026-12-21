package boot

import (
	"compress/gzip"
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
)

// installLegacy turns a legacy-uImage build into something that installs.
//
// The firmware this is for (Juniper's U-Boot 1.1.6 on the EX2200-C) cannot
// read a file from any filesystem: there is no fatload, no ext2load. What it
// can do is load the uImage at the start of a partition (`usbboot`) and read
// raw blocks (`usb read`). So the kernel and the initramfs go into the raw
// first partition at fixed places, and the boot command reads them back from
// there:
//
//	partition 1, first half   the kernel uImage, which usbboot sizes itself
//	partition 1, second half  the initramfs, raw, read whole with usb read
//
// The initramfs is read as the whole half rather than its exact length so the
// boot command does not depend on the build: a reinstall with a larger
// initramfs would otherwise be truncated by a command saved for the last one.
// The device tree appended to the kernel names the exact length, so the
// bytes after it are never looked at.
//
// Only the disk image is changed here, and only partition 1. The slots and
// the data partition are BuildDisk's, laid out as on every DOS board.
//
// The installer is a shell script rather than a command of ours because it
// runs on a switch booted from a RAM image, and has to work with what that
// image has: BusyBox, wget, gunzip, dd, blockdev. It writes the disk and
// nothing else. The firmware's environment is left to the operator, at the
// U-Boot prompt they are already at, because a wrong saveenv is the one
// mistake here that the switch cannot recover from by itself.
func (u uboot) installLegacy(img Image, uimage, initrd, outDir string, log io.Writer) error {
	if img.FITMiB <= 0 || img.FITOffset <= 0 {
		return fmt.Errorf("installing a legacy uImage needs a raw first partition for the kernel " +
			"and initramfs: set partition_table: dos and fit_mib in the board")
	}
	half := int64(img.FITMiB) * 1024 * 1024 / 2
	for _, f := range []struct{ what, path string }{{"kernel uImage", uimage}, {"initramfs", initrd}} {
		st, err := os.Stat(f.path)
		if err != nil {
			return err
		}
		if st.Size() > half {
			return fmt.Errorf("the %s is %.1f MiB, and half of fit_mib (%d MiB) holds it: raise fit_mib",
				f.what, float64(st.Size())/(1<<20), img.FITMiB/2)
		}
	}
	if img.FITOffset%512 != 0 {
		return fmt.Errorf("partition 1 starts at byte %d, which is not a whole block", img.FITOffset)
	}

	fmt.Fprintf(log, "==> placing the kernel and initramfs in partition 1\n")
	if err := writeAt(img.Disk, uimage, img.FITOffset); err != nil {
		return err
	}
	if err := writeAt(img.Disk, initrd, img.FITOffset+half); err != nil {
		return err
	}

	dir := filepath.Join(outDir, "install")
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	base := ubootBase(img)
	gzName := base + "-disk.img.gz"
	fmt.Fprintf(log, "==> compressing the disk image\n")
	rawSum, rawSize, gzSum, err := gzipWithSums(img.Disk, filepath.Join(dir, gzName))
	if err != nil {
		return err
	}

	stage := img.UBootStage
	if stage == "" {
		stage = "0x02000000"
	}
	bootvar := img.NOSBootVar
	if bootvar == "" {
		bootvar = "bootcmd"
	}
	// usb read takes its block number and count in hex, whatever they look
	// like: 1.1.6 parses both with simple_strtoul(..., 16). A decimal count
	// typed here reads a different number of blocks, silently.
	blk := img.FITOffset/512 + half/512
	cnt := half / 512
	nosBoot := fmt.Sprintf("usb reset; usb dev ${nos_dev}; usbboot %s ${nos_dev}:1 && "+
		"usb read %s 0x%x 0x%x && bootm %s", stage, img.RamdiskAddr, blk, cnt, stage)

	commands := fmt.Sprintf(`# Booting NOSaic %s on %s from its own disk
#
# Typed once, at the U-Boot prompt, after install.sh has written the disk.
#
# nos_dev is the disk as U-Boot numbers it: USB storage devices in the order
# the firmware finds them. `+"`usb reset; usb storage`"+` lists them; pick the one with
# the size of the disk you installed to.
setenv nos_dev <N>
setenv nos_boot '%s'
setenv %s 'run nos_boot'
saveenv
#
# The kernel is the uImage at the start of partition 1, and the initramfs is
# the second half of it, read whole (0x%x blocks from block 0x%x) to %s,
# where the device tree appended to the kernel says it is.
`, img.Version, img.Board, nosBoot, bootvar, cnt, blk, img.RamdiskAddr)
	if bootvar != "bootcmd" {
		commands += fmt.Sprintf(`#
# %s, not bootcmd: this firmware rebuilds bootcmd at every boot from %s
# and its own boot command, so a saved bootcmd does not survive a power cycle.
# If anything in nos_boot fails, the firmware's own boot runs after it.
#
# To go back: setenv %s; setenv nos_boot; setenv nos_dev; saveenv
`, bootvar, bootvar, bootvar)
	}
	if err := os.WriteFile(filepath.Join(dir, "uboot-install.txt"), []byte(commands), 0o644); err != nil {
		return err
	}

	script := fmt.Sprintf(installScript, img.Version, img.Board, gzName, gzSum, rawSum, rawSize,
		strings.TrimRight(commands, "\n"))
	if err := os.WriteFile(filepath.Join(dir, "install.sh"), []byte(script), 0o755); err != nil {
		return err
	}
	sums := fmt.Sprintf("%s  %s\n", gzSum, gzName)
	if err := os.WriteFile(filepath.Join(dir, "SHA256SUMS"), []byte(sums), 0o644); err != nil {
		return err
	}
	fmt.Fprintf(log, "    %s\n    partition 1: kernel at byte %d, initramfs at byte %d (block 0x%x)\n",
		dir, img.FITOffset, img.FITOffset+half, blk)
	return nil
}

// writeAt copies a file into the disk image at a byte offset, leaving the rest
// of the image alone.
func writeAt(disk, src string, off int64) error {
	b, err := os.ReadFile(src)
	if err != nil {
		return err
	}
	f, err := os.OpenFile(disk, os.O_WRONLY, 0)
	if err != nil {
		return err
	}
	if _, err := f.WriteAt(b, off); err != nil {
		f.Close()
		return err
	}
	return f.Close()
}

// gzipWithSums compresses src to dst and returns the sha256 and size of what
// went in and the sha256 of what came out. The raw sum is what the installer
// checks the disk against after writing it, which is the check that matters:
// the compressed sum proves only that the download arrived.
func gzipWithSums(src, dst string) (raw string, size int64, gz string, err error) {
	in, err := os.Open(src)
	if err != nil {
		return "", 0, "", err
	}
	defer in.Close()
	out, err := os.Create(dst)
	if err != nil {
		return "", 0, "", err
	}
	defer out.Close()
	gzHash := sha256.New()
	zw, err := gzip.NewWriterLevel(io.MultiWriter(out, gzHash), gzip.BestSpeed)
	if err != nil {
		return "", 0, "", err
	}
	rawHash := sha256.New()
	n, err := io.Copy(io.MultiWriter(zw, rawHash), in)
	if err != nil {
		return "", 0, "", err
	}
	if err := zw.Close(); err != nil {
		return "", 0, "", err
	}
	return hex.EncodeToString(rawHash.Sum(nil)), n, hex.EncodeToString(gzHash.Sum(nil)), nil
}

// installScript runs on the switch, as root, from a NOSaic booted into RAM.
// BusyBox sh: no arrays, no process substitution, no pipefail.
const installScript = `#!/bin/sh
# Install NOSaic %s for %s onto a disk.
#
# Run as root on the switch, booted from the RAM image (make netboot), so
# that nothing is running from the disk being replaced:
#
#   sh install.sh <disk> <url-of-this-directory> [--yes]
#   sh install.sh <disk> <local-directory> [--yes]
#
# It writes the whole disk: every partition on it, and whatever OS was there,
# is gone. It checks the download, writes, reads the disk back and checks it,
# and then prints the U-Boot commands that make the switch boot it.
set -u

IMAGE=%s
GZ_SHA256=%s
RAW_SHA256=%s
RAW_BYTES=%d

die() { echo "install: $*" >&2; exit 1; }

[ $# -ge 2 ] || die "usage: sh install.sh <disk> <url-or-directory> [--yes]"
DISK=$1 FROM=$2 YES=${3:-}
[ "$(id -u)" = 0 ] || die "run as root (doas sh install.sh ...)"
[ -b "$DISK" ] || die "$DISK is not a block device"
case "$DISK" in /dev/*[0-9]) die "$DISK is a partition; give the whole disk" ;; esac

# Nothing on the target may be in use: the root of a RAM-booted system is not
# on any disk, so a mounted partition means this is the wrong system or the
# wrong disk.
if grep -q "^$DISK" /proc/mounts; then
    die "$DISK has mounted partitions; boot the RAM image, or pick another disk"
fi

name=${DISK#/dev/}
bytes=$(blockdev --getsize64 "$DISK") || die "cannot read the size of $DISK"
[ "$bytes" -ge "$RAW_BYTES" ] || die "$DISK holds $bytes bytes and the image is $RAW_BYTES"
model="$(cat /sys/block/$name/device/vendor 2>/dev/null) $(cat /sys/block/$name/device/model 2>/dev/null)"
echo "target:  $DISK, $model, $((bytes / 1048576)) MiB"
echo "image:   $IMAGE, $((RAW_BYTES / 1048576)) MiB written"
if [ "$YES" != "--yes" ]; then
    printf "everything on %%s will be erased. Type the disk name (%%s) to go on: " "$DISK" "$DISK"
    read -r answer
    [ "$answer" = "$DISK" ] || die "not confirmed; nothing written"
fi

# The download goes to RAM first so it is checked before a byte of the disk
# changes. Compressed, it is a small fraction of the disk.
case "$FROM" in
    http://*|https://*|ftp://*)
        echo "fetching $FROM/$IMAGE"
        wget -q -O "/tmp/$IMAGE" "$FROM/$IMAGE" || die "download failed"
        SRC=/tmp/$IMAGE ;;
    *)  SRC=$FROM/$IMAGE ;;
esac
[ -f "$SRC" ] || die "no $SRC"
sum=$(sha256sum "$SRC" | cut -d' ' -f1)
[ "$sum" = "$GZ_SHA256" ] || die "$IMAGE does not match its checksum; nothing written"
echo "download checked"

echo "writing $DISK (a few minutes over USB)"
gunzip -c "$SRC" | dd of="$DISK" bs=1M conv=fsync 2>/dev/null || die "writing $DISK failed"
sync

# Read back what is on the disk, not what is in the page cache: flushbufs
# drops the disk's cached blocks, so the read below goes to the device.
blockdev --flushbufs "$DISK" || die "cannot flush the cache of $DISK to read it back"
mib=$(( (RAW_BYTES + 1048575) / 1048576 ))
sum=$(dd if="$DISK" bs=1M count=$mib 2>/dev/null | head -c "$RAW_BYTES" | sha256sum | cut -d' ' -f1)
[ "$sum" = "$RAW_SHA256" ] || die "$DISK does not read back as written; do not boot it"
echo "written and read back: checksum matches"
blockdev --rereadpt "$DISK" 2>/dev/null
[ "$SRC" = "/tmp/$IMAGE" ] && rm -f "$SRC"

cat <<'COMMANDS'

Now power-cycle the switch, stop at the U-Boot prompt, and type:

%s
COMMANDS
`
