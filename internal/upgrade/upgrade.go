// Package upgrade installs an image into a slot and manages the boot pointer.
//
// The same operations serve two callers: a factory writing a disk image before
// anything has booted, and a switch upgrading itself. Both write to the slot
// that is not running and mark it for a trial; neither ever overwrites the
// slot it booted from, which is what makes an upgrade reversible.
//
// State lives on the boot partition as three small files:
//
//	boot/active   the committed slot, booted when nothing else applies
//	boot/trial    a slot on trial, present only between install and commit
//	boot/tries    how many times the trial has been attempted
//
// They live on the boot partition rather than the data partition because that
// filesystem carries no journal: ext4 replays its journal when the kernel
// mounts it, silently undoing anything written offline.
//
// Plain files rather than a binary format on purpose: the state a switch will
// fall back on should be readable and repairable with the tools present in an
// initramfs.
package upgrade

import (
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
)

// Sentinel errors returned by Install and Commit so callers (such as the
// management API) can classify failures with errors.Is instead of matching
// error text.
var (
	ErrUnknownSlot   = errors.New("unknown slot")
	ErrNotSquashfs   = errors.New("not a squashfs image")
	ErrImageTooLarge = errors.New("image exceeds slot size")
	ErrActiveSlot    = errors.New("slot is currently active")
	ErrNoTrial       = errors.New("no trial in progress")
)

// State is the boot pointer.
type State struct {
	Active string
	Trial  string
	Tries  int
}

// Disk is a NOSaic disk, addressed offline by file or online by device.
//
// Path names a block device or a disk image when the slots are partitions,
// and a directory when they are files on the bootloader's own filesystem.
// See filebacked.go for why that second layout exists.
type Disk struct {
	Path string

	// Data is the mounted persistent filesystem holding the boot state
	// (e.g. /mnt/boot on a partitioned board, or /mnt/data on a file-backed
	// board). Empty on offline host builds.
	Data string

	// OverlayDir, when set by Local() on a board whose boot state lives on
	// /mnt/boot while per-slot overlays live on /mnt/data, names that
	// separate overlay parent directory. Empty on offline/explicit disks so
	// rescue-shell invocations never touch an unrelated /mnt/data.
	OverlayDir string

	// Files says the slots and state are plain files on a mounted filesystem.
	// Normally inferred from Path being a directory; set explicitly when the
	// layout is known but the bootloader's filesystem is not mounted.
	Files bool

	// Log receives progress. Nil is silent, which is what the offline
	// callers want.
	Log io.Writer
}

// Override returns d with its slot-file location moved to path, leaving Data
// untouched.
//
// --disk exists for a board whose boot partition has no room for a slot
// file: the slot moves to another disk, but the three bookkeeping files do
// not move with it, and must not -- they stay wherever Local()'s own
// detection (which the initramfs boot script's detection is meant to agree
// with) already put them. A caller that instead rebuilt the whole Disk
// around path, the way a bare Disk{Path: path} literal does, resets Data to
// empty and silently redirects bookkeeping to dataDir()'s "/mnt/data"
// default -- which may not be where this board's boot script reads from.
// Found on the Nexus 3172TQ: --disk /mnt/data moved the slot file correctly,
// but trial state ended up invisible to the boot script, which read
// /mnt/boot/boot. A trial installed that way reported success and then
// silently rolled back on every single boot.
func (d Disk) Override(path string) Disk {
	d.Path = path
	if fi, err := os.Stat(path); err == nil && fi.Mode()&os.ModeDevice != 0 {
		d.Files = false
	}
	return d
}

type partition struct {
	Start   int64  `json:"start"`
	Size    int64  `json:"size"`
	Name    string `json:"name"`
	PartNum int    `json:"-"`
	DevPath string `json:"-"`
}

// sysBlockRoot is the sysfs block directory, overridden in unit tests.
var sysBlockRoot = "/sys/block"

// readSysfsPartitions reads a block device's partition table from Linux sysfs
// (/sys/block/<disk>/<part>/{start,size,uevent}) so online upgrades on minimal
// images work without sfdisk installed.
func readSysfsPartitions(sysRoot, devPath string) ([]partition, bool, error) {
	base := filepath.Base(devPath)
	diskDir := filepath.Join(sysRoot, base)
	fi, err := os.Stat(diskDir)
	if err != nil || !fi.IsDir() {
		return nil, false, nil
	}
	entries, err := os.ReadDir(diskDir)
	if err != nil {
		// Fall back to sfdisk if sysfs cannot be read.
		return nil, false, err
	}
	var parts []partition
	for _, e := range entries {
		if !e.IsDir() || !strings.HasPrefix(e.Name(), base) || e.Name() == base {
			continue
		}
		pdir := filepath.Join(diskDir, e.Name())
		startBytes, err1 := os.ReadFile(filepath.Join(pdir, "start"))
		sizeBytes, err2 := os.ReadFile(filepath.Join(pdir, "size"))
		if err1 != nil || err2 != nil {
			continue
		}
		start, err1 := strconv.ParseInt(strings.TrimSpace(string(startBytes)), 10, 64)
		size, err2 := strconv.ParseInt(strings.TrimSpace(string(sizeBytes)), 10, 64)
		if err1 != nil || err2 != nil {
			continue
		}
		p := partition{
			Start:   start,
			Size:    size,
			DevPath: filepath.Join("/dev", e.Name()),
		}
		if ue, err := os.ReadFile(filepath.Join(pdir, "uevent")); err == nil {
			for _, line := range strings.Split(string(ue), "\n") {
				if k, v, ok := strings.Cut(line, "="); ok {
					switch k {
					case "PARTNAME":
						p.Name = strings.TrimSpace(v)
					case "DEVNAME":
						if dv := strings.TrimSpace(v); dv != "" {
							p.DevPath = filepath.Join("/dev", dv)
						}
					case "PARTN":
						if n, nerr := strconv.Atoi(strings.TrimSpace(v)); nerr == nil {
							p.PartNum = n
						}
					}
				}
			}
		}
		parts = append(parts, p)
	}
	// Sort by partition number (matching sfdisk's table-order listing even on
	// DOS tables where numeric order != sector order), falling back to sector
	// start when PARTN is absent.
	for i := 0; i < len(parts); i++ {
		for j := i + 1; j < len(parts); j++ {
			less := false
			if parts[i].PartNum > 0 && parts[j].PartNum > 0 {
				less = parts[j].PartNum < parts[i].PartNum
			} else {
				less = parts[j].Start < parts[i].Start
			}
			if less {
				parts[i], parts[j] = parts[j], parts[i]
			}
		}
	}
	return parts, true, nil
}

// findGPTDisk scans sysfs for block devices containing a NOSaic GPT slot
// partition (nosaic-slot-a or nosaic-slot-b). When multiple disks qualify, it
// disambiguates using rootStart (when hasRoot is true); if still ambiguous, it
// returns an error rather than silently targeting the first disk in directory
// order.
func findGPTDisk(sysRoot string, rootStart int64, hasRoot bool) (string, error) {
	entries, err := os.ReadDir(sysRoot)
	if err != nil {
		return "", nil
	}
	type candidate struct {
		dev         string
		matchesRoot bool
	}
	var cands []candidate
	for _, e := range entries {
		name := e.Name()
		if strings.HasPrefix(name, "loop") || strings.HasPrefix(name, "ram") {
			continue
		}
		dev := filepath.Join("/dev", name)
		parts, ok, err := readSysfsPartitions(sysRoot, dev)
		if err != nil || !ok {
			continue
		}
		hasSlot := false
		matchesRoot := false
		for _, p := range parts {
			if p.Name == "nosaic-slot-a" || p.Name == "nosaic-slot-b" {
				hasSlot = true
				if hasRoot && p.Start == rootStart {
					matchesRoot = true
				}
			}
		}
		if hasSlot {
			cands = append(cands, candidate{dev: dev, matchesRoot: matchesRoot})
		}
	}
	if len(cands) == 0 {
		return "", nil
	}
	if len(cands) == 1 {
		return cands[0].dev, nil
	}
	var matched []string
	var all []string
	for _, c := range cands {
		all = append(all, c.dev)
		if c.matchesRoot {
			matched = append(matched, c.dev)
		}
	}
	if len(matched) == 1 {
		return matched[0], nil
	}
	return "", fmt.Errorf("multiple disks contain NOSaic GPT slot partitions (%s); "+
		"pass --disk explicitly to choose which one to upgrade", strings.Join(all, ", "))
}

func (d Disk) partitions() ([]partition, error) {
	if parts, ok, err := readSysfsPartitions(sysBlockRoot, d.Path); ok {
		if err != nil {
			return nil, fmt.Errorf("reading sysfs partitions of %s: %w", d.Path, err)
		}
		if len(parts) > 0 {
			return parts, nil
		}
	}
	out, err := exec.Command("sfdisk", "--json", d.Path).Output()
	if err != nil {
		return nil, fmt.Errorf("reading the partition table of %s: %w", d.Path, err)
	}
	var doc struct {
		PartitionTable struct {
			Partitions []partition `json:"partitions"`
		} `json:"partitiontable"`
	}
	if err := json.Unmarshal(out, &doc); err != nil {
		return nil, err
	}
	return doc.PartitionTable.Partitions, nil
}

// slotIndex maps a slot letter to its default partition index when GPT names
// are absent (e.g. a DOS partition table).
func slotIndex(slot string) (int, error) {
	switch slot {
	case "a":
		return 1, nil
	case "b":
		return 2, nil
	}
	return 0, fmt.Errorf("%w %q: slots are a and b", ErrUnknownSlot, slot)
}

// bootIndex is the default partition holding the slot pointer when GPT names
// are absent. It carries no journal, so an offline edit with debugfs is not
// reverted when the kernel next mounts it -- which is exactly what happens on
// ext4, silently.
const bootIndex = 0

// findPartition resolves a NOSaic partition by GPT name first (so disks that
// preserve vendor/ONIE partitions ahead of NOSaic, such as GRUB-BOOT and
// ONIE-BOOT on x86_64 ONIE switches, do not overwrite them), falling back to
// the conventional index on unnamed/DOS tables.
func findPartition(parts []partition, name string, fallback int) (partition, bool) {
	for _, p := range parts {
		if p.Name == name {
			return p, true
		}
	}
	if fallback >= 0 && fallback < len(parts) {
		return parts[fallback], true
	}
	return partition{}, false
}

// Install writes an image into a slot and marks it for trial.
//
// It refuses to write to the currently active slot. That is not a convenience
// check: overwriting the running image is precisely the failure A/B exists to
// prevent, and an installer that allows it has quietly removed the safety net.
func Install(d Disk, slot, image string) error {
	st, err := Status(d)
	if err != nil {
		return err
	}
	if slot == st.Active {
		return fmt.Errorf("slot %s is the active slot; installing into it would overwrite "+
			"the running image and leave nothing to roll back to: %w", slot, ErrActiveSlot)
	}
	idx, err := slotIndex(slot)
	if err != nil {
		return err
	}

	// The image, before the disk.
	//
	// This used to be checked only on the file-backed path, inside
	// writeSlotFile, which is the wrong way round: a slot FILE that is not a
	// squashfs fails later at the loop mount with the old image still
	// bootable, while a slot PARTITION that is not a squashfs has already
	// overwritten the slot by the time anyone finds out. The cheapest check
	// belongs ahead of the destructive step, on both paths.
	if f, err := os.Open(image); err != nil {
		return err
	} else {
		err = checkSquashfs(f)
		f.Close()
		if err != nil {
			return err
		}
	}

	// Slots as files, for a board whose bootloader owns the whole disk.
	if d.fileBacked() {
		if err := d.writeSlotFile(slot, image); err != nil {
			return err
		}
		if err := d.clearSlotOverlay(slot); err != nil {
			return err
		}
		return d.writeState(map[string]string{"trial": slot, "tries": "0"})
	}

	parts, err := d.partitions()
	if err != nil {
		return err
	}
	target, ok := findPartition(parts, "nosaic-slot-"+slot, idx)
	if !ok {
		return fmt.Errorf("this disk has no slot %s", slot)
	}

	src, err := os.Open(image)
	if err != nil {
		return err
	}
	defer src.Close()
	fi, err := src.Stat()
	if err != nil {
		return err
	}
	// Never the partition the running system is mounted from.
	//
	// slot != active is a check against the boot pointer, which is a file
	// somebody can edit and the installer can have got wrong. This is a check
	// against the kernel: whatever "/" is actually on must not be what we are
	// about to write. Where the two disagree, believing the pointer overwrites
	// the running switch and the first symptom is at the next reboot.
	if start, ok := rootPartitionStart(); ok && start == target.Start {
		return fmt.Errorf("slot %s is at sector %d, which is the partition this "+
			"system is running from; the boot pointer and the kernel disagree "+
			"about which slot is active, so nothing was written: %w", slot, start, ErrActiveSlot)
	}
	// Nor any partition that is mounted. On a DOS table the slot is found by
	// its index, not a name, and an index that has drifted from the layout
	// lands on something real -- the data partition is the one mounted.
	if target.DevPath != "" && isMounted(mountsPath, target.DevPath) {
		return fmt.Errorf("slot %s would be written to %s, which is mounted; nothing was written",
			slot, target.DevPath)
	}
	// Nor any partition that is mounted. On a DOS table the slot is found by
	// its index, not a name, and an index that has drifted from the layout
	// lands on something real -- the data partition is the one mounted.
	if target.DevPath != "" && isMounted(mountsPath, target.DevPath) {
		return fmt.Errorf("slot %s would be written to %s, which is mounted; nothing was written",
			slot, target.DevPath)
	}
	limit := target.Size * 512
	if fi.Size() > limit {
		return fmt.Errorf("the image is %.1f MiB and slot %s is %.1f MiB: %w",
			float64(fi.Size())/(1<<20), slot, float64(limit)/(1<<20), ErrImageTooLarge)
	}

	var dst *os.File
	if target.DevPath != "" {
		if _, statErr := os.Stat(target.DevPath); statErr == nil {
			dst, err = os.OpenFile(target.DevPath, os.O_WRONLY, 0o644)
			if err != nil {
				return err
			}
			d.logf("writing slot %s to %s (%.1f MiB)\n", slot, target.DevPath, float64(fi.Size())/(1<<20))
		}
	}
	if dst == nil {
		dst, err = os.OpenFile(d.Path, os.O_WRONLY, 0o644)
		if err != nil {
			return err
		}
		if _, err := dst.Seek(target.Start*512, io.SeekStart); err != nil {
			dst.Close()
			return err
		}
		d.logf("writing slot %s to %s (%.1f MiB)\n", slot, d.Path, float64(fi.Size())/(1<<20))
	}
	defer dst.Close()
	if _, err := io.Copy(dst, src); err != nil {
		return err
	}
	if err := dst.Sync(); err != nil {
		return err
	}

	if err := d.clearSlotOverlay(slot); err != nil {
		return err
	}

	// A slot file left on the data filesystem by an earlier install would
	// shadow the partition just written: the initramfs looks for that file
	// before it guesses at partition numbers, so the next boot would run the
	// old image and every signal would say the upgrade worked.
	if d.Data != "" {
		stale := filepath.Join(d.Data, slotFileName(slot))
		if _, err := os.Stat(stale); err == nil {
			if err := os.Remove(stale); err != nil {
				return fmt.Errorf("slot %s is written, but %s would shadow it at boot: %w", slot, stale, err)
			}
			d.logf("removed %s, which would have shadowed slot %s\n", stale, slot)
		}
	}

	// Marked as a trial, never as active. Nothing becomes the committed choice
	// until it has booted and said it is healthy.
	if err := d.writeState(map[string]string{"trial": slot, "tries": "0"}); err != nil {
		return err
	}
	return nil
}

// Commit makes the slot on trial the committed one.
//
// A trial that is never committed rolls back, which is the safe default and
// the whole point. But the only thing that committed one was the boot
// self-test, and that runs solely when nosaic.selftest is on the kernel
// command line -- a QEMU harness flag that no real switch sets. So on hardware
// a good upgrade rolled back exactly like a bad one, three boots later, with
// nothing saying why.
//
// This is the explicit form, for an operator or a fleet tool that has decided
// the new image is good. The self-test remains the automatic form.
func Commit(d Disk) (string, error) {
	st, err := Status(d)
	if err != nil {
		return "", err
	}
	if st.Trial == "" {
		return "", fmt.Errorf("%w: slot %s is already the committed one", ErrNoTrial, st.Active)
	}
	slot := st.Trial
	// active first, then clear the trial. In the other order a power cut
	// between the two writes leaves neither a trial nor the new active slot,
	// and the switch quietly boots the old one.
	if err := d.writeState(map[string]string{"active": slot}); err != nil {
		return "", err
	}
	if err := d.writeState(map[string]string{"trial": "", "tries": ""}); err != nil {
		return "", err
	}
	return slot, nil
}

// Status reads the boot pointer.
func Status(d Disk) (State, error) {
	st := State{Active: "a"}
	files, err := d.readState()
	if err != nil {
		return st, err
	}
	if v := strings.TrimSpace(files["active"]); v != "" {
		st.Active = v
	}
	st.Trial = strings.TrimSpace(files["trial"])
	if n, err := strconv.Atoi(strings.TrimSpace(files["tries"])); err == nil {
		st.Tries = n
	}
	return st, nil
}

// withData gives fn a path to the data filesystem.
//
// debugfs is used rather than mounting, because mounting needs privileges an
// unprivileged build has no business requiring, and because the same code then
// works offline on an image file and online on a block device.
//
// debugfs cannot address a filesystem at an offset inside a larger file, so
// when the target is a whole disk the partition is extracted, operated on, and
// written back. When the target is already a filesystem — a partition device
// on a running switch — it is used directly and nothing is copied.
func (d Disk) withData(write bool, fn func(path string) error) error {
	parts, err := d.partitions()
	if err != nil {
		// No partition table: this is the filesystem itself.
		return fn(d.Path)
	}
	bootPart, ok := findPartition(parts, "nosaic-boot", bootIndex)
	if !ok {
		return fn(d.Path)
	}
	start := bootPart.Start * 512
	size := bootPart.Size * 512

	tmp, err := os.CreateTemp("", "nosaic-data-*.ext4")
	if err != nil {
		return err
	}
	path := tmp.Name()
	defer os.Remove(path)

	disk, err := os.Open(d.Path)
	if err != nil {
		tmp.Close()
		return err
	}
	if _, err := io.Copy(tmp, io.NewSectionReader(disk, start, size)); err != nil {
		disk.Close()
		tmp.Close()
		return err
	}
	disk.Close()
	if err := tmp.Close(); err != nil {
		return err
	}

	if err := fn(path); err != nil {
		return err
	}
	if !write {
		return nil
	}

	src, err := os.Open(path)
	if err != nil {
		return err
	}
	defer src.Close()
	dst, err := os.OpenFile(d.Path, os.O_WRONLY, 0o644)
	if err != nil {
		return err
	}
	defer dst.Close()
	if _, err := dst.Seek(start, io.SeekStart); err != nil {
		return err
	}
	if _, err := io.CopyN(dst, src, size); err != nil && err != io.EOF {
		return err
	}
	return dst.Sync()
}

func debugfsRun(fsPath string, write bool, request string) (string, error) {
	args := []string{}
	if write {
		args = append(args, "-w")
	}
	args = append(args, "-R", request, fsPath)
	out, err := exec.Command("debugfs", args...).CombinedOutput()
	if err != nil {
		return string(out), fmt.Errorf("debugfs %q: %w\n%s", request, err, out)
	}
	// debugfs reports several failures on stdout with a zero exit status, so
	// the output has to be inspected rather than trusted.
	if strings.Contains(string(out), "File not found") {
		return string(out), os.ErrNotExist
	}
	return string(out), nil
}

func (d Disk) mountedStateDir() string {
	if d.fileBacked() {
		return filepath.Join(d.dataDir(), "boot")
	}
	if d.Data != "" {
		p := filepath.Join(d.Data, "boot")
		if fi, err := os.Stat(p); err == nil && fi.IsDir() {
			return p
		}
	}
	return ""
}

func (d Disk) readState() (map[string]string, error) {
	if dir := d.mountedStateDir(); dir != "" {
		return readStateDir(dir)
	}
	out := map[string]string{}
	err := d.withData(false, func(fs string) error {
		for _, name := range []string{"active", "trial", "tries"} {
			tmp, err := os.CreateTemp("", "nosaic-state-")
			if err != nil {
				return err
			}
			path := tmp.Name()
			tmp.Close()
			os.Remove(path)

			// Absent is a legitimate state, not an error: a disk that has
			// never been upgraded has no trial recorded.
			if _, err := debugfsRun(fs, false, fmt.Sprintf("dump /boot/%s %s", name, path)); err != nil {
				continue
			}
			if b, err := os.ReadFile(path); err == nil {
				out[name] = string(b)
			}
			os.Remove(path)
		}
		return nil
	})
	return out, err
}

func (d Disk) writeState(files map[string]string) error {
	if dir := d.mountedStateDir(); dir != "" {
		return writeStateDir(dir, files)
	}
	return d.withData(true, func(fs string) error {
		for name, content := range files {
			tmp, err := os.CreateTemp("", "nosaic-state-")
			if err != nil {
				return err
			}
			if _, err := tmp.WriteString(content + "\n"); err != nil {
				tmp.Close()
				return err
			}
			tmp.Close()
			defer os.Remove(tmp.Name())

			// Removing first: debugfs's write does not replace an existing
			// file, it fails, and a state file that silently keeps its old
			// value is how a committed upgrade appears not to have happened.
			_, _ = debugfsRun(fs, true, fmt.Sprintf("rm /boot/%s", name))
			if content == "" {
				// An empty value means "clear this", not "write nothing".
				// Leaving a zero-length trial behind is a trial that never
				// expires, which is the opposite of committing it.
				continue
			}
			if _, err := debugfsRun(fs, true, fmt.Sprintf("write %s boot/%s", tmp.Name(), name)); err != nil {
				return err
			}
		}
		return nil
	})
}

// Inactive is the slot that is not running, which is the only one an upgrade
// may be installed into.
//
// Exists so that neither CLI has to work it out, and so they cannot work it
// out differently. Choosing the target rather than making an operator name it
// is most of the safety here: the mistake worth designing out is naming the
// slot you are booted from.
func Inactive(d Disk) (string, error) {
	st, err := Status(d)
	if err != nil {
		return "", err
	}
	if st.Active == "b" {
		return "a", nil
	}
	return "b", nil
}

// rootPartitionStart is the first sector of the partition mounted at "/", read
// from the kernel rather than from any table we keep.
//
// Returns false when "/" is not on a partitioned block device at all -- an
// overlay on a loop mount, a container, a test -- which is not an error and
// not a reason to refuse anything.
func rootPartitionStart() (int64, bool) {
	fi, err := os.Stat("/")
	if err != nil {
		return 0, false
	}
	st, ok := fi.Sys().(*syscall.Stat_t)
	if !ok {
		return 0, false
	}
	maj, min := unix_major(uint64(st.Dev)), unix_minor(uint64(st.Dev))
	b, err := os.ReadFile(fmt.Sprintf("/sys/dev/block/%d:%d/start", maj, min))
	if err != nil {
		return 0, false
	}
	n, err := strconv.ParseInt(strings.TrimSpace(string(b)), 10, 64)
	if err != nil {
		return 0, false
	}
	return n, true
}

// The encoding of a device number, which is not the same as its layout in
// memory and is not exported by syscall.
func unix_major(dev uint64) uint64 { return (dev >> 8) & 0xfff }
func unix_minor(dev uint64) uint64 { return dev & 0xff }
