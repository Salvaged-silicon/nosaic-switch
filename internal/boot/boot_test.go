package boot

import (
	"bytes"
	"compress/gzip"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
)

// fixture builds a plausible set of image artifacts with recognisable content,
// so a test can tell whether the right bytes came back out.
func fixture(t *testing.T) (Image, string) {
	t.Helper()
	dir := t.TempDir()
	write := func(name, content string) string {
		p := filepath.Join(dir, name)
		if err := os.WriteFile(p, []byte(content), 0o644); err != nil {
			t.Fatal(err)
		}
		return p
	}
	return Image{
		Kernel:    write("vmlinuz", "KERNEL-CONTENT"),
		Initramfs: write("initramfs.cpio.gz", "INITRAMFS-CONTENT"),
		Squashfs:  write("rootfs.sqsh", "SQUASHFS-CONTENT"),
		Disk:      write("disk.img", "DISK-IMAGE-CONTENT"),
		Board:     "test-board",
		Arch:      "x86_64",
		Version:   "9.9.9",
	}, dir
}

func TestEveryBackendIsRegisteredAndDescribed(t *testing.T) {
	if len(All()) == 0 {
		t.Fatal("no bootloaders registered")
	}
	for _, id := range All() {
		b, err := For(id)
		if err != nil {
			t.Fatalf("For(%q): %v", id, err)
		}
		// Describe is what the generated per-switch pages print. An empty one
		// means a board's installation instructions would be blank.
		if b.Describe() == "" {
			t.Errorf("%s has no description", id)
		}
	}
}

func TestUnknownBootloaderIsAnError(t *testing.T) {
	if _, err := For("grub-legacy"); err == nil {
		t.Fatal("an unknown bootloader should be an error, not a silent default")
	}
}

// The ONIE installer is a shell script with a tar appended. This checks the
// mechanism actually works rather than that the file merely exists: the offset
// the script computes for itself must land exactly on the payload.
func TestONIEInstallerExtractsItsOwnPayload(t *testing.T) {
	img, dir := fixture(t)
	img.Arch = "powerpc"
	b, _ := For("onie-sfx")
	out, err := b.Wrap(img, dir, io.Discard)
	if err != nil {
		t.Fatalf("wrap: %v", err)
	}

	if !strings.HasSuffix(out, ".bin") {
		t.Errorf("ONIE installers are .bin files, got %s", out)
	}
	head, err := os.ReadFile(out)
	if err != nil {
		t.Fatal(err)
	}
	if !strings.HasPrefix(string(head), "#!/bin/sh") {
		t.Fatal("the installer must be executable as a script: ONIE runs it directly")
	}

	// Exactly what the installer does to itself, run here instead of on a
	// switch: find the marker, skip past it, and stream the disk image out
	// through gunzip. The decompression is part of what is being checked --
	// the image is carried compressed because ONIE stages the whole installer
	// in RAM, and a payload the switch cannot decompress is no better than one
	// that will not fit.
	script := `set -e
SKIP=$(awk '/^__NOSAIC_PAYLOAD__$/ { print NR + 1; exit 0; }' "$1")
tail -n +$SKIP "$1" | tar -xO disk.img.gz | gunzip -c`
	cmd := exec.Command("sh", "-c", script, "sh", out)
	got, err := cmd.Output()
	if err != nil {
		t.Fatalf("the installer could not extract its own payload: %v", err)
	}
	if string(got) != "DISK-IMAGE-CONTENT" {
		t.Fatalf("payload came back as %q, want the disk image", string(got))
	}
}

func TestONIEInstallerIsExecutable(t *testing.T) {
	img, dir := fixture(t)
	img.Arch = "powerpc"
	b, _ := For("onie-sfx")
	out, _ := b.Wrap(img, dir, io.Discard)
	fi, err := os.Stat(out)
	if err != nil {
		t.Fatal(err)
	}
	if fi.Mode().Perm()&0o111 == 0 {
		t.Error("ONIE executes the installer, so it has to be executable")
	}
}

func TestONIEInstallerX86_64(t *testing.T) {
	img, dir := fixture(t)
	img.Arch = "x86_64"
	img.KernelParams = "console=ttyS0,115200n8 memmap=64M$0xb0000000 iomem=relaxed"
	img.BootMiB = 64
	img.SlotMiB = 512

	b, _ := For("onie-sfx")
	out, err := b.Wrap(img, dir, io.Discard)
	if err != nil {
		t.Fatalf("wrap: %v", err)
	}

	raw, err := os.ReadFile(out)
	if err != nil {
		t.Fatal(err)
	}
	wantGRUBParams := `console=ttyS0,115200n8 memmap=64M\$0xb0000000 iomem=relaxed`
	if !strings.Contains(string(raw), wantGRUBParams) {
		t.Errorf("x86_64 installer missing GRUB-escaped kernel_params %q", wantGRUBParams)
	}

	for _, member := range []struct {
		name string
		want string
	}{
		{"vmlinuz", "KERNEL-CONTENT"},
		{"initramfs.cpio.gz", "INITRAMFS-CONTENT"},
		{"rootfs.sqsh", "SQUASHFS-CONTENT"},
	} {
		script := fmt.Sprintf(`set -e
SKIP=$(awk '/^__NOSAIC_PAYLOAD__$/ { print NR + 1; exit 0; }' "$1")
tail -n +$SKIP "$1" | tar -xO %s`, member.name)
		got, err := exec.Command("sh", "-c", script, "sh", out).Output()
		if err != nil {
			t.Fatalf("extract %s: %v", member.name, err)
		}
		if string(got) != member.want {
			t.Errorf("%s came back as %q, want %q", member.name, string(got), member.want)
		}
	}
}

// The SWI shape was read off a real switch: a zip, stored rather than
// deflated, containing a boot0 that Aboot runs.
func TestAbootSWIShape(t *testing.T) {
	img, dir := fixture(t)
	b, _ := For("aboot")
	out, err := b.Wrap(img, dir, io.Discard)
	if err != nil {
		t.Fatalf("wrap: %v", err)
	}
	if !strings.HasSuffix(out, ".swi") {
		t.Errorf("Aboot boots .swi files, got %s", out)
	}

	listing, err := exec.Command("unzip", "-l", out).Output()
	if err != nil {
		t.Fatalf("the SWI is not a readable zip: %v", err)
	}
	for _, want := range []string{"boot0", "version", "nosaic-kernel", "nosaic-initrd"} {
		if !strings.Contains(string(listing), want) {
			t.Errorf("the SWI has no %s:\n%s", want, listing)
		}
	}

	// Stored, not deflated. The vendor's own SWI is stored, and Aboot has to
	// read boot0 out of this before anything of ours runs.
	verbose, err := exec.Command("unzip", "-v", out).Output()
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(string(verbose), "Stored") {
		t.Errorf("SWI members should be stored, not compressed:\n%s", verbose)
	}

	// The kernel must come back byte-for-byte: a SWI whose kernel is subtly
	// altered would fail at kexec, on hardware, with nothing useful on the
	// console.
	kernel, err := exec.Command("unzip", "-p", out, "nosaic-kernel").Output()
	if err != nil {
		t.Fatal(err)
	}
	if string(kernel) != "KERNEL-CONTENT" {
		t.Errorf("kernel came back as %q", string(kernel))
	}
}

// boot-config is what actually points Aboot at the image, and it lives in
// flash rather than in the SWI. Producing the SWI without it would give
// somebody an image and no way to boot it.
func TestAbootWritesBootConfig(t *testing.T) {
	img, dir := fixture(t)
	b, _ := For("aboot")
	out, err := b.Wrap(img, dir, io.Discard)
	if err != nil {
		t.Fatal(err)
	}
	bc, err := os.ReadFile(filepath.Join(dir, "boot-config"))
	if err != nil {
		t.Fatalf("no boot-config written: %v", err)
	}
	want := "SWI=flash:/" + filepath.Base(out)
	if strings.TrimSpace(string(bc)) != want {
		t.Errorf("boot-config is %q, want %q", strings.TrimSpace(string(bc)), want)
	}
}

func TestBackendsRefuseIncompleteImages(t *testing.T) {
	dir := t.TempDir()
	for _, id := range []string{"onie-sfx", "aboot", "virt", "uboot", "uefi"} {
		b, _ := For(id)
		if _, err := b.Wrap(Image{Board: "b", Version: "1"}, dir, io.Discard); err == nil {
			t.Errorf("%s accepted an image with no artifacts", id)
		}
	}
}

// mkimageOrSkip keeps the U-Boot tests honest on a machine without u-boot-tools
// rather than failing for a reason that has nothing to do with the code.
func mkimageOrSkip(t *testing.T) {
	t.Helper()
	// Skip only when u-boot-tools is absent entirely. A machine that has
	// mkimage but not dtc is a broken build environment, and skipping there
	// would hide exactly the gap that made CI red.
	if _, err := exec.LookPath("mkimage"); err != nil {
		t.Skip("mkimage not installed; it is in builder/Dockerfile.build")
	}
}

func TestUBootRefusesWithoutBoardAddresses(t *testing.T) {
	mkimageOrSkip(t)
	img, dir := fixture(t)
	b, _ := For("uboot")

	// Guessing a load address is how a board ends up hanging with nothing on
	// the console, so refusing is the whole point of this test.
	for _, missing := range []struct {
		what string
		img  Image
	}{
		{"arch", Image{Kernel: img.Kernel, Initramfs: img.Initramfs,
			UBootLoad: "0x1000000", UBootEntry: "0x1000000"}},
		{"load address", Image{Kernel: img.Kernel, Initramfs: img.Initramfs,
			UBootArch: "ppc", UBootEntry: "0x1000000"}},
		{"entry address", Image{Kernel: img.Kernel, Initramfs: img.Initramfs,
			UBootArch: "ppc", UBootLoad: "0x1000000"}},
	} {
		if _, err := b.Wrap(missing.img, dir, io.Discard); err == nil {
			t.Errorf("uboot built an image with no %s", missing.what)
		}
	}
}

func TestUBootFITIsReadableByMkimage(t *testing.T) {
	mkimageOrSkip(t)
	img, dir := fixture(t)
	img.UBootArch, img.UBootLoad, img.UBootEntry = "ppc", "0x01000000", "0x01000000"

	b, _ := For("uboot")
	out, err := b.Wrap(img, dir, io.Discard)
	if err != nil {
		t.Fatal(err)
	}

	// Asking mkimage to read the FIT back proves it is a FIT rather than
	// merely a file that got written -- and that the kernel and the initramfs
	// both landed in it, which a length check would not show.
	listed, err := exec.Command("mkimage", "-l", out).CombinedOutput()
	if err != nil {
		t.Fatalf("mkimage could not read back its own output: %v\n%s", err, listed)
	}
	for _, want := range []string{"kernel", "ramdisk", "01000000"} {
		if !strings.Contains(string(listed), want) {
			t.Errorf("FIT has no %q:\n%s", want, listed)
		}
	}
}

func TestUBootCommandsMatchTheImage(t *testing.T) {
	mkimageOrSkip(t)
	img, dir := fixture(t)
	img.UBootArch, img.UBootLoad, img.UBootEntry = "arm", "0x02000000", "0x02000000"

	b, _ := For("uboot")
	out, err := b.Wrap(img, dir, io.Discard)
	if err != nil {
		t.Fatal(err)
	}

	// The commands are typed at a console by a person, so a filename or an
	// address that disagrees with the image is a bricked bring-up session.
	notes, err := os.ReadFile(filepath.Join(dir, "uboot-commands.txt"))
	if err != nil {
		t.Fatal(err)
	}
	for _, want := range []string{filepath.Base(out), img.UBootLoad} {
		if !strings.Contains(string(notes), want) {
			t.Errorf("uboot-commands.txt does not mention %q:\n%s", want, notes)
		}
	}
}

// Aboot refuses a SWI with no signature unless the version member says
// BLESSED=1. NOSaic does not sign, so without this the image is rejected by
// the bootloader before any of our code runs -- and the only symptom is a
// switch that stays on EOS.
//
// The field set here was read off two EOS SWIs pulled from a switch's flash.
func TestAbootSWIIsBlessedAndOrderedLikeTheVendors(t *testing.T) {
	img, dir := fixture(t)
	b, _ := For("aboot")
	out, err := b.Wrap(img, dir, io.Discard)
	if err != nil {
		t.Fatal(err)
	}

	version, err := exec.Command("unzip", "-p", out, "version").Output()
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(string(version), "BLESSED=1") {
		t.Errorf("version has no BLESSED=1, so Aboot will refuse it:\n%s", version)
	}
	if !strings.Contains(string(version), "SWI_MAX_HWEPOCH=") {
		t.Errorf("version has no SWI_MAX_HWEPOCH:\n%s", version)
	}
	// EOS omits SWI_ARCH, which is what proves Aboot does not need it. Adding
	// one we invented would be guessing at a field the bootloader parses.
	if strings.Contains(string(version), "SWI_ARCH") {
		t.Errorf("SWI_ARCH is set, but neither vendor SWI sets it:\n%s", version)
	}

	listing, err := exec.Command("unzip", "-l", out).Output()
	if err != nil {
		t.Fatal(err)
	}
	iv := strings.Index(string(listing), "version")
	ib := strings.Index(string(listing), "boot0")
	if iv < 0 || ib < 0 || iv > ib {
		t.Errorf("version should be the first member, as in the vendor's SWIs:\n%s", listing)
	}
}

// The board's epoch is board data, and an image claiming an epoch lower than
// the switch is refused by Aboot.
func TestAbootHWEpochComesFromTheBoard(t *testing.T) {
	img, dir := fixture(t)
	img.AbootMaxHWEpoch = "3"
	b, _ := For("aboot")
	out, err := b.Wrap(img, dir, io.Discard)
	if err != nil {
		t.Fatal(err)
	}
	version, _ := exec.Command("unzip", "-p", out, "version").Output()
	if !strings.Contains(string(version), "SWI_MAX_HWEPOCH=3") {
		t.Errorf("board epoch not carried into the SWI:\n%s", version)
	}
}

// Aboot EXPORTS swipath; it does not pass it as an argument. This ran as
// `boot0 <path>` originally, which finds nothing on a real switch -- and the
// failure is a kexec of a file that is not there, on hardware, with a console
// message that does not say why.
func TestAbootBoot0ReadsSwipathFromTheEnvironment(t *testing.T) {
	img, dir := fixture(t)
	b, _ := For("aboot")
	if _, err := b.Wrap(img, dir, io.Discard); err != nil {
		t.Fatal(err)
	}

	// Unpacked-directory form, so boot0 takes the cp branch and needs no unzip.
	swidir := t.TempDir()
	for name, content := range map[string]string{
		"nosaic-kernel": "KERNEL-CONTENT",
		"nosaic-initrd": "INITRAMFS-CONTENT",
	} {
		if err := os.WriteFile(filepath.Join(swidir, name), []byte(content), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	boot0, err := exec.Command("unzip", "-p",
		filepath.Join(dir, "NOSaic-"+img.Version+"-"+img.Board+".swi"), "boot0").Output()
	if err != nil {
		t.Fatal(err)
	}
	b0 := filepath.Join(swidir, "boot0")
	if err := os.WriteFile(b0, boot0, 0o755); err != nil {
		t.Fatal(err)
	}

	// Stub kexec so nothing is actually loaded, and record how it was called.
	binDir := t.TempDir()
	record := filepath.Join(binDir, "kexec.log")
	stub := "#!/bin/sh\necho \"$@\" >> " + record + "\n"
	if err := os.WriteFile(filepath.Join(binDir, "kexec"), []byte(stub), 0o755); err != nil {
		t.Fatal(err)
	}

	cmd := exec.Command("sh", b0)
	cmd.Env = append(os.Environ(),
		"swipath="+swidir,
		"PATH="+binDir+":"+os.Getenv("PATH"))
	if outp, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("boot0 failed with swipath in the environment: %v\n%s", err, outp)
	}

	got, err := os.ReadFile(record)
	if err != nil {
		t.Fatalf("boot0 never reached kexec: %v", err)
	}
	if !strings.Contains(string(got), "/tmp/nosaic-kernel") {
		t.Errorf("kexec was not given our kernel, got: %s", got)
	}
}

// Aboot's dry run only works if the SWI cooperates: it exports testonly and
// expects boot0 to stage the kernel and then stop. A boot0 that ignores it
// boots for real when somebody asked for a rehearsal.
func TestAbootBoot0HonoursTestonly(t *testing.T) {
	img, dir := fixture(t)
	b, _ := For("aboot")
	out, err := b.Wrap(img, dir, io.Discard)
	if err != nil {
		t.Fatal(err)
	}
	boot0, err := exec.Command("unzip", "-p", out, "boot0").Output()
	if err != nil {
		t.Fatal(err)
	}
	script := string(boot0)

	if !strings.Contains(script, "${testonly}") {
		t.Error("boot0 never looks at testonly, so a dry run would boot the switch")
	}
	// It has to come after staging and before the jump, or it proves nothing
	// and stops nothing respectively.
	load := strings.Index(script, "kexec --load")
	check := strings.Index(script, "${testonly}")
	exec := strings.LastIndex(script, "kexec --exec")
	if load < 0 || check < 0 || exec < 0 || !(load < check && check < exec) {
		t.Errorf("the testonly check must sit between kexec --load and kexec --exec (load=%d check=%d exec=%d)",
			load, check, exec)
	}
}

// Aboot parses SWI_VERSION as EOS's series.major.minor and refuses anything
// below 4.14.7 before running any of the image. A NOSaic version in that field
// reads as 0.0.0 and the switch rejects the SWI outright, which is how the
// first real boot attempt on the 7050SX2 ended.
func TestAbootSWIVersionSatisfiesTheBootloaderFloor(t *testing.T) {
	img, dir := fixture(t)
	b, _ := For("aboot")
	out, err := b.Wrap(img, dir, io.Discard)
	if err != nil {
		t.Fatal(err)
	}
	version, err := exec.Command("unzip", "-p", out, "version").Output()
	if err != nil {
		t.Fatal(err)
	}

	var swi string
	for _, line := range strings.Split(string(version), "\n") {
		if strings.HasPrefix(line, "SWI_VERSION=") {
			swi = strings.TrimPrefix(line, "SWI_VERSION=")
		}
	}
	if swi == "" {
		t.Fatal("no SWI_VERSION")
	}
	parts := strings.Split(swi, ".")
	if len(parts) < 3 {
		t.Fatalf("SWI_VERSION %q is not series.major.minor, which is how Aboot reads it", swi)
	}
	series, err := strconv.Atoi(parts[0])
	if err != nil || series < 4 {
		t.Errorf("SWI_VERSION %q: Aboot refuses a series below 4", swi)
	}

	// And ours must still be recoverable, or the image cannot say what it is.
	if !strings.Contains(string(version), "NOSAIC_VERSION="+img.Version) {
		t.Errorf("the image does not carry its own version:\n%s", version)
	}
}

// The board's kernel arguments have to reach the kernel. boot0 extracts them
// from the SWI, because they live inside it -- testing for the file beside the
// archive is always false, and the first dry run on hardware booted with the
// console setting alone and no memmap reservation.
func TestAbootBoot0ExtractsAndUsesKernelParams(t *testing.T) {
	img, dir := fixture(t)
	img.KernelParams = "memmap=64M$0xd0000000 iomem=relaxed"
	b, _ := For("aboot")
	out, err := b.Wrap(img, dir, io.Discard)
	if err != nil {
		t.Fatal(err)
	}

	if listing, err := exec.Command("unzip", "-l", out).Output(); err != nil {
		t.Fatal(err)
	} else if !strings.Contains(string(listing), "kernel-params") {
		t.Fatalf("the SWI does not carry kernel-params:\n%s", listing)
	}

	boot0, err := exec.Command("unzip", "-p", out, "boot0").Output()
	if err != nil {
		t.Fatal(err)
	}
	script := string(boot0)
	if !strings.Contains(script, "unzip -oq \"$swipath\" kernel-params") {
		t.Error("boot0 never extracts kernel-params from the SWI")
	}
	// The command line must be built from the extracted copy. Reading it
	// through $swipath is the original bug: after extraction $swipath is
	// still the archive, so the test is false and the parameters vanish.
	// (Inside the unpacked-directory branch, $swipath/kernel-params is
	// legitimate -- there it really is a directory.)
	if strings.Contains(script, `CMDLINE="$CMDLINE $(cat "$swipath/kernel-params")"`) {
		t.Error("boot0 builds the command line from $swipath, which is the archive")
	}
	if !strings.Contains(script, "cat /tmp/kernel-params") {
		t.Error("boot0 does not read the extracted kernel-params")
	}
}

// The vendor's boot0 cycles the management interface around the kexec, for two
// documented reasons: bringing it up copies the MAC from the SCD mailbox into
// the NIC register, where the next kernel's tg3 looks for it, and bringing it
// down stops the NIC DMA-ing into memory the next kernel has not initialised.
//
// Our first boot on the 7050SX2 did neither: tg3 aborted with "Could not
// obtain valid ethernet address", and the kernel hung shortly after handover.
func TestAbootBoot0CyclesTheManagementInterface(t *testing.T) {
	img, dir := fixture(t)
	b, _ := For("aboot")
	out, err := b.Wrap(img, dir, io.Discard)
	if err != nil {
		t.Fatal(err)
	}
	boot0, err := exec.Command("unzip", "-p", out, "boot0").Output()
	if err != nil {
		t.Fatal(err)
	}
	script := string(boot0)

	up := strings.Index(script, `ip link set "$NETDEV" up`)
	down := strings.Index(script, `ip link set "$NETDEV" down`)
	testonly := strings.Index(script, "testonly")
	exec_ := strings.Index(script, "kexec --exec")
	if up < 0 || down < 0 {
		t.Fatal("boot0 does not cycle the management interface; tg3 will find no MAC")
	}
	// The interface must go up, then down, and both before the JUMP -- not
	// before "kexec --load", which only stages. This used to be asserted
	// against --load, which allowed the cycle to sit before the testonly exit
	// and made a dry run leave the interface down. See below.
	if !(up < down && down < exec_) {
		t.Errorf("the interface must go up, then down, then jump (up=%d down=%d exec=%d)",
			up, down, exec_)
	}
	// ⚠ AND IT MUST HAPPEN AFTER THE testonly EXIT.
	//
	// A dry run has to leave the board exactly as it found it. When this
	// cycle ran first, "boot --testonly http://..." succeeded and left ma1
	// DOWN, so the real "boot http://..." in the same Aboot session failed
	// with "Network is unreachable" -- observed on the 7150S-52, with nothing
	// in the output to suggest the dry run was the cause.
	if testonly < 0 {
		t.Fatal("boot0 does not honour testonly")
	}
	if up < testonly {
		t.Errorf("the interface cycle must come after the testonly exit, or a dry "+
			"run leaves the board changed (testonly=%d up=%d)", testonly, up)
	}
}

// A PowerPC `make uImage` is a legacy U-Boot header wrapped around a gzipped
// self-extracting zImage. Nested inside a FIT as type="kernel", bootm executes
// the header bytes; what belongs there is the payload, and the compression the
// kernel build chose is recorded in the header rather than guessed at.
func TestUImageIsUnwrappedForTheFIT(t *testing.T) {
	dir := t.TempDir()
	payload := []byte("this stands in for a gzipped zImage")

	hdr := make([]byte, 64)
	binary.BigEndian.PutUint32(hdr[0:4], 0x27051956)
	hdr[31] = 1 // gzip
	uimage := filepath.Join(dir, "uImage")
	if err := os.WriteFile(uimage, append(hdr, payload...), 0o644); err != nil {
		t.Fatal(err)
	}

	got, comp, err := unwrapUImage(uimage, dir)
	if err != nil {
		t.Fatal(err)
	}
	if comp != "gzip" {
		t.Errorf("compression: got %q, want gzip (byte 31 of the header)", comp)
	}
	if b, err := os.ReadFile(got); err != nil {
		t.Fatal(err)
	} else if string(b) != string(payload) {
		t.Errorf("payload: got %q, want %q", b, payload)
	}

	// A raw kernel is not a uImage and must pass through untouched, or an
	// arch that stages a bare binary loses its first 64 bytes.
	raw := filepath.Join(dir, "vmlinux.bin")
	if err := os.WriteFile(raw, payload, 0o644); err != nil {
		t.Fatal(err)
	}
	got, comp, err = unwrapUImage(raw, dir)
	if err != nil {
		t.Fatal(err)
	}
	if got != raw || comp != "none" {
		t.Errorf("a raw kernel was rewritten: path %q, compression %q", got, comp)
	}
}

// Empty means no load property at all, which lets U-Boot place the blob. A
// board that has found out its U-Boot wants telling says so in board.yml.
func TestLoadAddressIsOptional(t *testing.T) {
	if got := loadLine(""); got != "" {
		t.Errorf("no address should emit no property, got %q", got)
	}
	if got := loadLine("0x03000000"); !strings.Contains(got, "load = <0x03000000>;") {
		t.Errorf("got %q", got)
	}
}

// The uefi installer is shell living inside a Go string, so the Go compiler
// cannot see a syntax error in it. Unlike the ONIE one it runs on a switch
// whose vendor OS has already been overwritten by the time anybody notices --
// there is no installer environment to fall back into on this class of
// hardware, so a broken installer is a console session with a TFTP server.
func TestUEFIInstallerIsValidPOSIXShell(t *testing.T) {
	sh, err := exec.LookPath("dash")
	if err != nil {
		if sh, err = exec.LookPath("sh"); err != nil {
			t.Skip("no POSIX shell available to check with")
		}
	}
	// Rendered rather than checked as a template: the format verbs land inside
	// shell syntax, and a misplaced one is exactly the kind of error this
	// catches.
	script := fmt.Sprintf(installerUEFI, "1.0", "board", "x86_64", int64(1048576))
	cmd := exec.Command(sh, "-n")
	cmd.Stdin = strings.NewReader(script)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("the uefi installer is not valid shell: %v\n%s", err, out)
	}
}

// ⚠ THE INSTALLER MUST REFUSE A PARTITION.
//
// /dev/sda3 is a plausible typo for /dev/sda, and on the first board using
// this backend it is the vendor's bootflash -- the filesystem holding the only
// image anybody would recover with. dd writes a partition table into it
// without comment.
//
// Checked as text because the guard cannot be exercised here: running it needs
// a block device and the power to destroy it.
func TestUEFIInstallerRefusesAPartitionAndAsksBeforeErasing(t *testing.T) {
	script := fmt.Sprintf(installerUEFI, "1.0", "board", "x86_64", int64(1048576))

	for _, want := range []string{
		// Refuses a device name ending in a digit.
		`*[0-9]) echo "error: $DISK looks like a partition`,
		// Will not erase a disk without being told to, and the confirmation is
		// a word rather than a keypress: a stray newline must not install.
		`Type ERASE to continue`,
		`[ "$answer" = "ERASE" ]`,
		// Verifies the write rather than trusting dd's exit status.
		`ESP_OFFSET=`,
		// Does not reboot. The firmware has no boot entry for our partition
		// yet, so a reboot here lands at the vendor loader with nothing to
		// boot -- and says so instead.
		`THE FIRMWARE DOES NOT KNOW ABOUT IT YET`,
	} {
		if !strings.Contains(script, want) {
			t.Errorf("the uefi installer is missing %q", want)
		}
	}

	// A non-interactive escape hatch, because a scripted install that blocks
	// on a read is an install that hangs with no output.
	if !strings.Contains(script, `"${NOSAIC_YES:-}" != "1"`) {
		t.Error("the uefi installer has no non-interactive path")
	}
}

// ⚠ A RAM-BOOT IMAGE MUST NOT BE INSTALLABLE, AND THE REASON IS THAT IT WORKS.
//
// Written to a disk it boots, answers ssh and looks entirely correct. Its root
// filesystem is in the initramfs and it has no persistent data partition, so
// the password, port map and routes set on it are gone at the next reboot with
// nothing reporting it. That is discovered weeks later, by somebody else.
func TestUEFIRefusesToInstallARAMBootImage(t *testing.T) {
	b, err := For("uefi")
	if err != nil {
		t.Fatal(err)
	}
	img := Image{Board: "b", Version: "1", Arch: "x86_64", Disk: "/dev/null", RAMBoot: true}
	_, err = b.Wrap(img, t.TempDir(), io.Discard)
	if err == nil {
		t.Fatal("a RAM-boot image must not be wrapped into an installer")
	}
	if !strings.Contains(err.Error(), "survive a reboot") {
		t.Errorf("the refusal should say what goes wrong, got: %v", err)
	}
}

// And the mirror of it: a netboot bundle without an embedded root filesystem
// boots to a rescue shell hunting for an A/B slot on a disk it was never given.
// On a switch in a rack, after a transfer that appeared to succeed.
func TestUEFINetbootRequiresAnEmbeddedRootFilesystem(t *testing.T) {
	nb, ok := backends["uefi"].(Netbooter)
	if !ok {
		t.Fatal("the uefi backend should be able to netboot; that is the point of it")
	}
	dir := t.TempDir()
	kernel := filepath.Join(dir, "vmlinuz")
	initramfs := filepath.Join(dir, "initrd")
	for _, f := range []string{kernel, initramfs} {
		if err := os.WriteFile(f, []byte("x"), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	img := Image{Board: "b", Version: "1", Kernel: kernel, Initramfs: initramfs}

	if _, err := nb.Netboot(img, dir, io.Discard); err == nil {
		t.Fatal("a netboot bundle without --ram-boot must be refused")
	}

	img.RAMBoot = true
	img.Console = "ttyS0,9600"
	img.KernelParams = "ignore_loglevel"
	out, err := nb.Netboot(img, dir, io.Discard)
	if err != nil {
		t.Fatalf("Netboot: %v", err)
	}

	for _, f := range []string{"vmlinuz", "initrd.img", "nosaic.ipxe", "README"} {
		if _, err := os.Stat(filepath.Join(out, f)); err != nil {
			t.Errorf("the bundle has no %s: %v", f, err)
		}
	}

	script, err := os.ReadFile(filepath.Join(out, "nosaic.ipxe"))
	if err != nil {
		t.Fatal(err)
	}
	s := string(script)
	for _, want := range []string{
		"#!ipxe",
		// The console the board actually runs, rebuilt with the 8N1 suffix.
		// A wrong baud here is a boot nobody can read.
		"console=ttyS0,9600n8",
		"ignore_loglevel",
		// initrd= on the kernel line as well as the initrd command.
		"kernel vmlinuz initrd=initrd.img",
		"initrd initrd.img",
		"boot",
	} {
		if !strings.Contains(s, want) {
			t.Errorf("nosaic.ipxe does not carry %q:\n%s", want, s)
		}
	}

	// ⚠ RELATIVE PATHS, NOT A SERVER OR DIRECTORY BAKED IN AT BUILD TIME.
	//
	// iPXE resolves a relative URI against the script's own URI, so the bundle
	// works from wherever it is dropped. An absolute path from the build host
	// is a bundle that only boots on one server, and the failure is a file-not-
	// found at the switch rather than at the build.
	if strings.Contains(s, "kernel tftp://") || strings.Contains(s, "kernel /") {
		t.Errorf("nosaic.ipxe hardcodes a location; the paths must stay relative:\n%s", s)
	}
}

// legacyFixture is fixture plus what a legacy uImage needs: a compiled device
// tree and the board's addresses.
func legacyFixture(t *testing.T) (Image, string) {
	t.Helper()
	img, dir := fixture(t)
	if _, err := exec.LookPath("dtc"); err != nil {
		t.Skip("no dtc")
	}
	if _, err := exec.LookPath("fdtget"); err != nil {
		t.Skip("no fdtget")
	}
	dts := filepath.Join(dir, "t.dts")
	if err := os.WriteFile(dts, []byte("/dts-v1/;\n/ { model = \"t\"; chosen { }; };\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	img.DTB = filepath.Join(dir, "t.dtb")
	if b, err := exec.Command("dtc", "-I", "dts", "-O", "dtb", "-o", img.DTB, dts).CombinedOutput(); err != nil {
		t.Fatalf("dtc: %v\n%s", err, b)
	}
	img.Arch, img.UBootArch, img.UBootImage = "armel", "arm", "legacy"
	img.UBootLoad, img.UBootEntry = "0x00008000", "0x00008000"
	img.UBootStage, img.RamdiskAddr = "0x02000000", "0x04000000"
	img.Console, img.KernelParams = "ttyS0,9600", "quiet"
	return img, dir
}

func TestUBootLegacyImageCarriesItsTree(t *testing.T) {
	mkimageOrSkip(t)
	img, dir := legacyFixture(t)
	out := t.TempDir()
	b, _ := For("uboot")
	uimg, err := b.Wrap(img, out, io.Discard)
	if err != nil {
		t.Fatal(err)
	}

	listed, err := exec.Command("mkimage", "-l", uimg).CombinedOutput()
	if err != nil {
		t.Fatalf("mkimage could not read the uImage: %v\n%s", err, listed)
	}
	for _, want := range []string{"ARM Linux Kernel Image (uncompressed)", "00008000"} {
		if !strings.Contains(string(listed), want) {
			t.Errorf("uImage header has no %q:\n%s", want, listed)
		}
	}

	// The payload is the zImage with the tree after it; pull the tree back
	// out and read /chosen, which is all the kernel will have.
	raw, err := os.ReadFile(uimg)
	if err != nil {
		t.Fatal(err)
	}
	payload := raw[64:]
	if !strings.HasPrefix(string(payload), "KERNEL-CONTENT") {
		t.Fatalf("payload does not start with the kernel")
	}
	tree := filepath.Join(dir, "back.dtb")
	if err := os.WriteFile(tree, payload[len("KERNEL-CONTENT"):], 0o644); err != nil {
		t.Fatal(err)
	}
	get := func(typ, prop string) string {
		b, err := exec.Command("fdtget", "-t", typ, tree, "/chosen", prop).CombinedOutput()
		if err != nil {
			t.Fatalf("fdtget %s: %v\n%s", prop, err, b)
		}
		return strings.TrimSpace(string(b))
	}
	if got := get("s", "bootargs"); got != "console=ttyS0,9600 quiet" {
		t.Errorf("bootargs = %q", got)
	}
	if got := get("x", "linux,initrd-start"); got != "4000000" {
		t.Errorf("initrd-start = %s", got)
	}
	end := fmt.Sprintf("%x", 0x04000000+len("INITRAMFS-CONTENT"))
	if got := get("x", "linux,initrd-end"); got != end {
		t.Errorf("initrd-end = %s, want %s: the kernel would unpack the wrong length", got, end)
	}

	// The initramfs goes out beside it, named for the same build, and the
	// commands load both to the addresses the tree assumes.
	rd := filepath.Join(out, "NOSaic-9.9.9-test-board.initramfs")
	if b, err := os.ReadFile(rd); err != nil || string(b) != "INITRAMFS-CONTENT" {
		t.Errorf("initramfs beside the uImage: %q, %v", b, err)
	}
	notes, err := os.ReadFile(filepath.Join(out, "uboot-commands.txt"))
	if err != nil {
		t.Fatal(err)
	}
	for _, want := range []string{"tftpboot 0x02000000 " + filepath.Base(uimg),
		"tftpboot 0x04000000 " + filepath.Base(rd), "bootm 0x02000000"} {
		if !strings.Contains(string(notes), want) {
			t.Errorf("uboot-commands.txt has no %q:\n%s", want, notes)
		}
	}
}

func TestUBootLegacyRefusesWhatCannotBoot(t *testing.T) {
	mkimageOrSkip(t)
	b, _ := For("uboot")
	for _, c := range []struct {
		what string
		mod  func(*Image)
	}{
		{"no device tree", func(i *Image) { i.DTB = "" }},
		{"no initramfs address", func(i *Image) { i.RamdiskAddr = "" }},
		{"initramfs on the staged image", func(i *Image) { i.RamdiskAddr = "0x02000010" }},
		{"kernel unpacked onto the staged image", func(i *Image) { i.UBootLoad = "0x02000000" }},
		{"an address that is not one", func(i *Image) { i.RamdiskAddr = "high" }},
	} {
		img, _ := legacyFixture(t)
		c.mod(&img)
		if _, err := b.Wrap(img, t.TempDir(), io.Discard); err == nil {
			t.Errorf("legacy uImage built with %s", c.what)
		}
	}
}

func TestUBootNetbootIsMarkedAndNeedsItsRoot(t *testing.T) {
	mkimageOrSkip(t)
	img, _ := legacyFixture(t)
	b, _ := For("uboot")
	nb, ok := b.(Netbooter)
	if !ok {
		t.Fatal("uboot is not a Netbooter: a --ram-boot build for a U-Boot board would produce nothing")
	}
	if _, err := nb.Netboot(img, t.TempDir(), io.Discard); err == nil {
		t.Error("netboot image built without its root filesystem in the initramfs")
	}
	img.RAMBoot = true
	out := t.TempDir()
	dir, err := nb.Netboot(img, out, io.Discard)
	if err != nil {
		t.Fatal(err)
	}
	for _, f := range []string{"NOSaic-9.9.9-test-board-ramboot.uImage",
		"NOSaic-9.9.9-test-board-ramboot.initramfs", "uboot-commands.txt"} {
		if _, err := os.Stat(filepath.Join(dir, f)); err != nil {
			t.Errorf("netboot bundle has no %s: %v", f, err)
		}
	}
}

// An installable legacy build puts the kernel and the initramfs into the raw
// first partition of the disk image, and the boot command it prints reads
// them back from exactly there. The two have to agree to the block: the
// firmware cannot read a file, so a command one block out loads garbage.
func TestUBootLegacyInstallPlacesTheBootFiles(t *testing.T) {
	mkimageOrSkip(t)
	img, _ := legacyFixture(t)
	disk := make([]byte, 4<<20)
	if err := os.WriteFile(img.Disk, disk, 0o644); err != nil {
		t.Fatal(err)
	}
	img.FITOffset, img.FITMiB, img.NOSBootVar = 1<<20, 2, "bootcmd.prior"
	out := t.TempDir()
	b, _ := For("uboot")
	uimg, err := b.Wrap(img, out, io.Discard)
	if err != nil {
		t.Fatal(err)
	}

	got, err := os.ReadFile(img.Disk)
	if err != nil {
		t.Fatal(err)
	}
	want, _ := os.ReadFile(uimg)
	if !bytes.Equal(got[1<<20:(1<<20)+len(want)], want) {
		t.Error("the kernel uImage is not at the start of partition 1")
	}
	// Half of a 2 MiB partition: the initramfs starts 1 MiB in.
	if rd := got[2<<20 : (2<<20)+len("INITRAMFS-CONTENT")]; string(rd) != "INITRAMFS-CONTENT" {
		t.Errorf("the initramfs is not at the second half of partition 1: %q", rd)
	}

	cmds, err := os.ReadFile(filepath.Join(out, "install", "uboot-install.txt"))
	if err != nil {
		t.Fatal(err)
	}
	for _, w := range []string{
		// block 0x800 is byte 1 MiB, where partition 1 starts; 0x800 more is
		// its second half. Both in hex, which is what usb read parses.
		"usb read 0x04000000 0x1000 0x800",
		"usbboot 0x02000000 ${nos_dev}:1",
		"setenv bootcmd.prior 'run nos_boot'",
		"saveenv",
	} {
		if !strings.Contains(string(cmds), w) {
			t.Errorf("uboot-install.txt has no %q:\n%s", w, cmds)
		}
	}

	// The installer checks the disk against the raw image, so that sum has
	// to be of what is in the compressed file.
	gzPath := filepath.Join(out, "install", "NOSaic-9.9.9-test-board-disk.img.gz")
	f, err := os.Open(gzPath)
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	zr, err := gzip.NewReader(f)
	if err != nil {
		t.Fatal(err)
	}
	raw, err := io.ReadAll(zr)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(raw, got) {
		t.Error("the compressed disk image is not the disk image")
	}
	sum := sha256.Sum256(raw)
	script, err := os.ReadFile(filepath.Join(out, "install", "install.sh"))
	if err != nil {
		t.Fatal(err)
	}
	for _, w := range []string{"RAW_SHA256=" + hex.EncodeToString(sum[:]),
		fmt.Sprintf("RAW_BYTES=%d", len(raw)), "IMAGE=NOSaic-9.9.9-test-board-disk.img.gz"} {
		if !strings.Contains(string(script), w) {
			t.Errorf("install.sh has no %s", w)
		}
	}
	if strings.Contains(string(script), "%!") {
		t.Errorf("install.sh has a formatting error:\n%s", script)
	}
}

func TestUBootLegacyInstallRefusesAKernelTooBigForItsHalf(t *testing.T) {
	mkimageOrSkip(t)
	img, dir := legacyFixture(t)
	big := filepath.Join(dir, "big")
	if err := os.WriteFile(big, make([]byte, 3<<20), 0o644); err != nil {
		t.Fatal(err)
	}
	img.Kernel = big
	if err := os.WriteFile(img.Disk, make([]byte, 8<<20), 0o644); err != nil {
		t.Fatal(err)
	}
	img.FITOffset, img.FITMiB = 1<<20, 4
	b, _ := For("uboot")
	if _, err := b.Wrap(img, t.TempDir(), io.Discard); err == nil || !strings.Contains(err.Error(), "raise fit_mib") {
		t.Errorf("a 3 MiB kernel in a 2 MiB half: err = %v", err)
	}
}
