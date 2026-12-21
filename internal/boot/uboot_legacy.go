package boot

import (
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
)

// wrapLegacy builds for a U-Boot too old for FIT: a legacy uImage holding the
// kernel with its device tree appended, and the initramfs beside it as a plain
// file loaded to a fixed address.
//
// The board this exists for is the EX2200-C: Juniper's U-Boot 1.1.6 has no
// FIT support, no fdt command, and passes the kernel no command line -- not
// even through ATAG_CMDLINE with CONFIG_ARM_ATAG_DTB_COMPAT. So nothing can be
// handed to the kernel at boot time; everything it needs has to be in the
// image already:
//
//   - the device tree is appended to the zImage (CONFIG_ARM_APPENDED_DTB);
//   - the command line is the tree's /chosen/bootargs;
//   - the initramfs is found through /chosen/linux,initrd-start and -end,
//     which name the address the boot commands load it to and its size.
//
// The tree is edited here, at wrap time, because only here is the initramfs's
// size known. The two files are therefore a pair: an initramfs from another
// build has another size, and the kernel would unpack a truncated archive or
// one with trailing garbage. Both carry the version in their names.
func (u uboot) wrapLegacy(img Image, outDir string, log io.Writer) (string, error) {
	if img.DTB == "" {
		return "", fmt.Errorf("a legacy uImage carries the device tree appended to the kernel, " +
			"so the board needs device_tree")
	}
	if img.RamdiskAddr == "" {
		return "", fmt.Errorf("a legacy uImage loads the initramfs separately, so the board needs " +
			"u_boot_ramdisk_addr: the address the boot commands load it to, which the device tree names")
	}
	for _, tool := range []string{"mkimage", "fdtput"} {
		if _, err := exec.LookPath(tool); err != nil {
			return "", fmt.Errorf("uboot needs %s: install u-boot-tools and "+
				"device-tree-compiler (both are in builder/Dockerfile.build)", tool)
		}
	}
	load, err := parseAddr(img.UBootLoad)
	if err != nil {
		return "", fmt.Errorf("u_boot_load: %w", err)
	}
	rd, err := parseAddr(img.RamdiskAddr)
	if err != nil {
		return "", fmt.Errorf("u_boot_ramdisk_addr: %w", err)
	}
	stageStr := img.UBootStage
	if stageStr == "" {
		stageStr = "0x02000000"
	}
	stage, err := parseAddr(stageStr)
	if err != nil {
		return "", fmt.Errorf("u_boot_stage: %w", err)
	}

	fmt.Fprintf(log, "==> building the legacy uImage\n")
	work, err := os.MkdirTemp("", "nosaic-uimage-")
	if err != nil {
		return "", err
	}
	defer os.RemoveAll(work)

	// A kernel that is already a uImage is unwrapped: its header would sit
	// in front of the appended tree's zImage and the decompressor would never
	// find the tree. Only an uncompressed payload can take an appended tree.
	kernel, kcomp, err := unwrapUImage(img.Kernel, work)
	if err != nil {
		return "", err
	}
	if kcomp != "none" {
		return "", fmt.Errorf("%s is a %s-compressed kernel; a legacy uImage with an appended "+
			"device tree needs the self-decompressing zImage", img.Kernel, kcomp)
	}
	zimage, err := os.ReadFile(kernel)
	if err != nil {
		return "", err
	}
	initrd, err := os.Stat(img.Initramfs)
	if err != nil {
		return "", err
	}

	dtb := filepath.Join(work, "board.dtb")
	if err := copyFile(img.DTB, dtb); err != nil {
		return "", fmt.Errorf("device tree %s: %w", img.DTB, err)
	}
	bootargs := strings.TrimSpace("console=" + img.Console + " " + img.KernelParams)
	end := rd + uint64(initrd.Size())
	for _, args := range [][]string{
		{"-p", "-t", "s", dtb, "/chosen", "bootargs", bootargs},
		{"-p", "-t", "x", dtb, "/chosen", "linux,initrd-start", fmt.Sprintf("%x", rd)},
		{"-p", "-t", "x", dtb, "/chosen", "linux,initrd-end", fmt.Sprintf("%x", end)},
	} {
		if b, err := exec.Command("fdtput", args...).CombinedOutput(); err != nil {
			return "", fmt.Errorf("fdtput %s: %v\n%s", strings.Join(args[4:6], " "), err, b)
		}
	}
	tree, err := os.ReadFile(dtb)
	if err != nil {
		return "", err
	}
	payload := filepath.Join(work, "zImage-dtb")
	if err := os.WriteFile(payload, append(zimage, tree...), 0o644); err != nil {
		return "", err
	}

	base := ubootBase(img)
	out, err := filepath.Abs(filepath.Join(outDir, base+".uImage"))
	if err != nil {
		return "", err
	}
	rdOut := filepath.Join(outDir, base+".initramfs")
	cmd := exec.Command("mkimage", "-A", img.UBootArch, "-O", "linux", "-T", "kernel",
		"-C", "none", "-a", img.UBootLoad, "-e", img.UBootEntry,
		"-n", "NOSaic "+img.Version, "-d", payload, out)
	if b, err := cmd.CombinedOutput(); err != nil {
		return "", fmt.Errorf("mkimage: %v\n%s", err, b)
	}
	if err := copyFile(img.Initramfs, rdOut); err != nil {
		return "", err
	}
	uimg, err := os.Stat(out)
	if err != nil {
		return "", err
	}

	// Three things sit in RAM at once before bootm: the uImage where TFTP
	// put it, the kernel bootm copies down to the load address, and the
	// initramfs. Any two overlapping is a board that stops mid-boot with
	// nothing on the console, so it is refused here rather than found there.
	// (The zImage then decompresses itself to the bottom of RAM, below the
	// load address on every board this is used for.)
	type span struct {
		what     string
		from, to uint64
	}
	spans := []span{
		{"the staged uImage (u_boot_stage)", stage, stage + uint64(uimg.Size())},
		{"the kernel (u_boot_load)", load, load + uint64(len(zimage)+len(tree))},
		{"the initramfs (u_boot_ramdisk_addr)", rd, end},
	}
	// An installed switch reads the whole second half of partition 1 to the
	// ramdisk address, not just the initramfs, so all of that has to be clear.
	installing := !img.RAMBoot && img.Disk != "" && img.FITMiB > 0
	if installing && img.FITMiB > 0 {
		spans[2] = span{"the initramfs read window (u_boot_ramdisk_addr + fit_mib/2)",
			rd, rd + uint64(img.FITMiB)*1024*1024/2}
	}
	for i := range spans {
		for j := i + 1; j < len(spans); j++ {
			a, b := spans[i], spans[j]
			if a.from < b.to && b.from < a.to {
				return "", fmt.Errorf("%s (%#x-%#x) overlaps %s (%#x-%#x)",
					a.what, a.from, a.to, b.what, b.from, b.to)
			}
		}
	}

	notes := fmt.Sprintf(`# Booting NOSaic %s on %s with U-Boot (legacy uImage)
#
# Over the network, into RAM. Nothing is written to the board.
# Set the addresses in RAM only: a saveenv during bring-up is how a board ends
# up unable to boot anything at all.
setenv ipaddr <board-ip>; setenv netmask <mask>; setenv gatewayip <gateway>
setenv serverip <tftp-server>

# No bootargs: this firmware never passes them. The command line,
#   %s
# and where the initramfs is are in the device tree appended to the kernel.
# So the two files are a pair: load both from the same build.
tftpboot %s %s
tftpboot %s %s
bootm %s
`, img.Version, img.Board, bootargs,
		stageStr, filepath.Base(out), img.RamdiskAddr, filepath.Base(rdOut), stageStr)
	notesPath := filepath.Join(outDir, "uboot-commands.txt")
	if err := os.WriteFile(notesPath, []byte(notes), 0o644); err != nil {
		return "", err
	}
	fmt.Fprintf(log, "    %s\n    %s\n    %s\n", out, rdOut, notesPath)
	if installing {
		if err := u.installLegacy(img, out, rdOut, outDir, log); err != nil {
			return "", err
		}
	}
	return out, nil
}

func parseAddr(s string) (uint64, error) {
	v, err := strconv.ParseUint(strings.TrimSpace(s), 0, 32)
	if err != nil {
		return 0, fmt.Errorf("%q is not a 32-bit address", s)
	}
	return v, nil
}

// ubootBase names a build's U-Boot artifacts. A RAM-boot build is marked:
// its initramfs carries a whole root filesystem where the installable one
// expects to find a slot on disk, and the two would otherwise differ only by
// the directory somebody copied from.
func ubootBase(img Image) string {
	base := fmt.Sprintf("NOSaic-%s-%s", img.Version, img.Board)
	if img.RAMBoot {
		base += "-ramboot"
	}
	return base
}

func (uboot) NetbootDescribe() string {
	return "serve this directory over TFTP, then type the commands in its uboot-commands.txt"
}

// Netboot is Wrap with the root filesystem in the initramfs. U-Boot loads
// whatever it boots into RAM, so there is no other format to make: what
// differs is only that this image does not look for a disk, and so writes
// nothing and needs nothing on the switch.
func (u uboot) Netboot(img Image, outDir string, log io.Writer) (string, error) {
	// The guard the other netbooting backends carry: an image booted from RAM
	// has no slot of ours to mount, and without its root in the initramfs it
	// stops in a rescue shell after a transfer that looked like it worked.
	if !img.RAMBoot {
		return "", fmt.Errorf("a netboot image for U-Boot must carry its root filesystem " +
			"in the initramfs, or it will boot to a rescue shell looking for a disk slot " +
			"that does not exist.\n       Rebuild with --ram-boot")
	}
	dir := filepath.Join(outDir, "netboot")
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return "", err
	}
	if _, err := u.Wrap(img, dir, log); err != nil {
		return "", err
	}
	return dir, nil
}
