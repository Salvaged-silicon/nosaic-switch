// Package imgbuild composes packages into a bootable image.
//
// The output is an immutable squashfs plus the initramfs that mounts it under
// an overlay. Nothing is assembled by hand: the board names a profile, the
// profile names packages, and the closure of those packages is what the image
// contains. An image is therefore reproducible from data, and what is in one
// can be answered by reading a manifest rather than by inspecting a filesystem.
package imgbuild

import (
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strings"
	"syscall"
	"time"

	"github.com/salvaged-silicon/nosaic-switch/internal/arch"
	"github.com/salvaged-silicon/nosaic-switch/internal/board"
	"github.com/salvaged-silicon/nosaic-switch/internal/depsolve"
	"github.com/salvaged-silicon/nosaic-switch/internal/identity"
	"github.com/salvaged-silicon/nosaic-switch/internal/nospkg"
	"github.com/salvaged-silicon/nosaic-switch/internal/profile"
	"github.com/salvaged-silicon/nosaic-switch/internal/recipe"
	"github.com/salvaged-silicon/nosaic-switch/internal/svcgen"
)

// Options controls one image build.
type Options struct {
	Root    string
	Board   *board.Board
	Arch    *arch.Arch
	Profile *profile.Profile

	PackageDir string
	OutDir     string
	Version    string

	// Commit is the git SHA of the tree this image was built from. It is
	// stamped into the CLI alongside Version so a switch can say not just
	// which release it runs but which build of it.
	Commit string
	Log    io.Writer

	// RAMBoot carries the root filesystem inside the initramfs, so the image
	// boots with no storage of ours. It is how a board is tried the first
	// time: the bootloader fetches it over the network, the vendor's OS stays
	// intact on flash, and a power cycle undoes everything.
	RAMBoot bool

	// AllowStale composes the image from packages that are older than the
	// source they were built from, instead of refusing.
	//
	// The refusal is the default because of how this fails: an image carrying
	// a stale binary boots, runs, and disagrees with the source tree, so the
	// diagnosis lands on the hardware rather than on the build. But there are
	// legitimate reasons to build against a package you have not rebuilt --
	// bisecting a regression, or pairing today's image with yesterday's
	// datapath -- and those are deliberate acts that deserve a flag rather
	// than a rebuild.
	AllowStale bool
}

// Result is what was produced.
type Result struct {
	Squashfs  string
	Initramfs string
	Kernel    string
	Disk      string
	Packages  []string

	// FITOffset is where the first partition begins, in bytes.
	//
	// The installer needs it because it cannot trust /dev/sda1 straight after
	// writing a partition table: the kernel is still describing the layout
	// that was there before, so the node points at the previous owner's
	// offset. Writing at an absolute offset does not depend on the kernel
	// having noticed anything.
	FITOffset int64
}

// Build assembles the image.
func Build(o Options) (*Result, error) {
	if o.Log == nil {
		o.Log = io.Discard
	}
	id, err := identity.Load(o.Root)
	if err != nil {
		return nil, err
	}

	work := filepath.Join(o.Root, ".cache", "image", o.Board.ID)
	rootfs := filepath.Join(work, "rootfs")
	if err := os.RemoveAll(work); err != nil {
		return nil, err
	}
	if err := os.MkdirAll(rootfs, 0o755); err != nil {
		return nil, err
	}

	selected, err := selectPackages(o)
	if err != nil {
		return nil, err
	}
	if err := reportStale(o, selected); err != nil {
		return nil, err
	}

	var names []string
	var kernel string
	var users []nospkg.User
	var pkgServices []nospkg.Service
	var comps []component
	for _, p := range selected {
		file := filepath.Join(o.PackageDir, p.file)
		fmt.Fprintf(o.Log, "    + %s %s\n", p.Name, p.Version)
		m, err := nospkg.Extract(file, rootfs)
		if err != nil {
			return nil, fmt.Errorf("%s: %w", p.Name, err)
		}
		names = append(names, m.Name+"-"+m.Version)
		users = append(users, m.Users...)
		pkgServices = append(pkgServices, m.Services...)
		comps = append(comps, componentOf(m))
	}

	// The image's own NOTICE and SBOM, from the manifests of what went into
	// it. This is a licence obligation rather than bookkeeping -- see
	// writeAttribution.
	if _, err := writeAttribution(rootfs, o.Version, o.Board.ID, o.Arch.ID, comps, o.Log); err != nil {
		return nil, fmt.Errorf("writing the image attribution: %w", err)
	}

	// Merge /usr before anything reads paths out of the tree: the kernel
	// lookup, the init setup and the initramfs all address files by path, and
	// they must all see the same layout the running system will.
	if err := usrMerge(rootfs, o.Log); err != nil {
		return nil, err
	}

	// The kernel is booted rather than mounted, so it is lifted out of the
	// composed tree rather than shipped inside the read-only image.
	if k, err := findKernel(rootfs); err == nil {
		kernel = k
	} else {
		return nil, err
	}

	if err := stamp(o, rootfs, id, names, users, pkgServices); err != nil {
		return nil, err
	}

	if err := os.MkdirAll(o.OutDir, 0o755); err != nil {
		return nil, err
	}
	sqsh := filepath.Join(o.OutDir, "rootfs.sqsh")
	if err := checkOwnership(rootfs, users); err != nil {
		return nil, err
	}
	if err := mksquashfs(o, rootfs, sqsh); err != nil {
		return nil, err
	}

	// A board booted over the network from its bootloader has no partitions
	// of ours to mount, so the root filesystem travels inside the initramfs.
	embed := ""
	if o.RAMBoot {
		embed = sqsh
	}
	initramfs, err := buildInitramfs(o, work, rootfs, embed)
	if err != nil {
		return nil, err
	}

	// The kernel and the initramfs go to BuildDisk as well as to the output
	// directory. On a board whose firmware is the bootloader they are not
	// deployed beside the image -- they are files inside its first partition,
	// because that partition is what UEFI reads.
	disk, fitOff, err := BuildDisk(o, sqsh, kernel, initramfs)
	if err != nil {
		return nil, err
	}

	outKernel := filepath.Join(o.OutDir, "vmlinuz")
	if err := copyFile(kernel, outKernel); err != nil {
		return nil, err
	}

	return &Result{Squashfs: sqsh, Initramfs: initramfs, Kernel: outKernel, Disk: disk,
		FITOffset: fitOff, Packages: names}, nil
}

type pkgRef struct {
	depsolve.Pkg
	file string
}

// selectPackages resolves the profile's package list against what has been
// built, and fails if anything is missing rather than composing a partial
// image that would fail confusingly at boot.
func selectPackages(o Options) ([]pkgRef, error) {
	entries, err := os.ReadDir(o.PackageDir)
	if err != nil {
		return nil, fmt.Errorf("no packages built yet: %w", err)
	}
	var available []depsolve.Pkg
	byName := map[string]string{}
	for _, e := range entries {
		if !strings.HasSuffix(e.Name(), ".nos") {
			continue
		}
		m, err := nospkg.ReadManifestFile(filepath.Join(o.PackageDir, e.Name()))
		if err != nil {
			return nil, err
		}
		// A package for another CPU in the directory is not an error; it is
		// simply not a candidate for this image.
		if m.Arch != nospkg.ArchAny && m.Arch != o.Arch.ID {
			continue
		}
		available = append(available, depsolve.Pkg{
			Name: m.Name, Version: m.Version,
			Provides: m.Provides, Conflicts: m.Conflicts, Depends: m.Depends,
		})
		byName[m.Name] = e.Name()
	}

	// What the profile asks for, plus the board's datapath.
	//
	// A board with forwarding silicon needs a daemon that can drive it, and
	// which one falls out of the silicon rather than from a list somebody
	// maintains: the board says `asic: td2p` and that resolves to whichever
	// package provides `nosd` for it. Nothing central maps boards to daemons,
	// which is the point -- adding a switch with an already-supported ASIC
	// should not mean editing anything but the board directory.
	//
	// The virtual platform is not a special case: it declares `asic: virt` and
	// gets nosd-virt by the same route.
	wanted := append([]string(nil), o.Profile.Packages...)
	if datapath := o.Board.DatapathPackage(); datapath != "" {
		if _, ok := byName[datapath]; ok {
			wanted = append(wanted, datapath)
		} else {
			// Loud rather than fatal. A board whose datapath is not built yet
			// is a normal state during a port -- the virtual platform is in it
			// -- and refusing to build would stop the boot testing that gets a
			// board to the point of having one. But an image with no datapath
			// is a switch that cannot switch, and that must not be something
			// anyone discovers on the hardware.
			fmt.Fprintf(o.Log, "  WARNING: no datapath. Board %s has asic %q, "+
				"which wants %s, and no such package is built.\n"+
				"           This image will boot and will not forward anything.\n",
				o.Board.ID, o.Board.ASIC, datapath)
		}
	}

	// The on-box CLI, where Go cannot build one.
	//
	// Every board should run the Go CLI and most do. On an architecture the gc
	// toolchain has no target for -- 32-bit big-endian PowerPC, on this fleet
	// -- there is otherwise no `nosaic` at all, and an operator loses every
	// command rather than one driver. nosaic-cli is the same commands in C for
	// the part that has to run on a switch.
	//
	// Keyed off the architecture rather than the board, because the reason is
	// the toolchain and not the hardware.
	if o.Arch.GoArch == "" {
		if _, ok := byName["nosaic-cli"]; ok {
			wanted = append(wanted, "nosaic-cli")
		} else {
			fmt.Fprintf(o.Log, "  WARNING: %s has no Go target and nosaic-cli "+
				"is not built, so this image has no CLI at all.\n", o.Arch.ID)
		}
	}

	order, err := depsolve.Resolve(available, wanted)
	if err != nil {
		return nil, err
	}
	out := make([]pkgRef, len(order))
	for i, p := range order {
		out[i] = pkgRef{Pkg: p, file: byName[p.Name]}
	}
	return out, nil
}

func findKernel(rootfs string) (string, error) {
	matches, _ := filepath.Glob(filepath.Join(rootfs, "boot", "vmlinuz-*"))
	if len(matches) == 0 {
		matches, _ = filepath.Glob(filepath.Join(rootfs, "boot", "vmlinux-*"))
	}
	if len(matches) == 0 {
		return "", fmt.Errorf("the composed image contains no kernel: is the linux package in the profile?")
	}
	sort.Strings(matches)
	return matches[len(matches)-1], nil
}

func mksquashfs(o Options, dir, out string) error {
	fmt.Fprintf(o.Log, "==> squashing the root filesystem\n")
	// A fixed mkfs time keeps the image reproducible against the wall clock.
	//
	// -all-root used to be here for the other half of that -- ownership from
	// the build host -- and it is gone, because it also flattened ownership a
	// recipe deliberately DECLARED. FRR ships frr.conf 0640 and runs its
	// daemons as frr; squashed to root:root, ospfd started, could not read its
	// own configuration, and reported "OSPF is not enabled" rather than a
	// permission error. (-all-root also silently overrides mksquashfs's own
	// -pf pseudo-file overrides, so that is not a way round it.)
	//
	// Reproducibility is now kept by checkOwnership below, which is a stronger
	// guarantee than -all-root gave: instead of overwriting whatever ownership
	// the tree had, it proves the tree only ever contains root and ids some
	// recipe asked for by name.
	cmd := exec.Command("mksquashfs", dir, out,
		"-noappend", "-comp", "xz", "-no-progress",
		"-mkfs-time", "0", "-all-time", "0")
	if b, err := cmd.CombinedOutput(); err != nil {
		return fmt.Errorf("mksquashfs: %v\n%s", err, b)
	}
	return nil
}

// checkOwnership fails the build if anything in the staged tree is owned by an
// id no recipe asked for.
//
// Every file must be root, or belong to an account some package declared in
// its users: stanza. Anything else can only have come from the build host --
// the uid of whoever ran the build leaking into the image -- and that is
// exactly the non-reproducibility -all-root used to hide. Hiding it also
// destroyed the ownership recipes legitimately declare, so it is checked
// rather than overwritten.
func checkOwnership(rootfs string, users []nospkg.User) error {
	// Root, the login account, and anything a recipe declared. The login
	// account owns its own home directory and is created by the image rather
	// than by a package, so it is not in users:.
	allowed := map[int]bool{0: true, loginUID: true}
	allowed[loginGID] = true
	for _, u := range users {
		allowed[u.UID] = true
		allowed[u.GID] = true
	}
	var bad []string
	err := filepath.Walk(rootfs, func(p string, fi os.FileInfo, err error) error {
		if err != nil {
			return err
		}
		st, ok := fi.Sys().(*syscall.Stat_t)
		if !ok {
			return nil
		}
		if !allowed[int(st.Uid)] || !allowed[int(st.Gid)] {
			if len(bad) < 10 {
				rel, _ := filepath.Rel(rootfs, p)
				bad = append(bad, fmt.Sprintf("/%s (%d:%d)", rel, st.Uid, st.Gid))
			}
		}
		return nil
	})
	if err != nil {
		return err
	}
	if len(bad) > 0 {
		return fmt.Errorf("image ownership: %s owned by an id no recipe declared; "+
			"the build host's uid has leaked into the image", strings.Join(bad, ", "))
	}
	return nil
}

func copyFile(src, dst string) error {
	b, err := os.ReadFile(src)
	if err != nil {
		return err
	}
	return os.WriteFile(dst, b, 0o644)
}

func writeFile(root, path, content string, mode os.FileMode) error {
	full := filepath.Join(root, path)
	if err := os.MkdirAll(filepath.Dir(full), 0o755); err != nil {
		return err
	}
	// Remove first, because packages install symlinks and os.WriteFile follows
	// them. busybox ships /sbin/init as a symlink to ../bin/busybox, so
	// writing an init script there wrote *through* the link and replaced the
	// busybox binary with a shell script -- a 2.4 MB executable became 1806
	// bytes, and the initramfs that depends on it would have failed to boot
	// with no hint as to why.
	if err := os.Remove(full); err != nil && !os.IsNotExist(err) {
		return err
	}
	return os.WriteFile(full, []byte(content), mode)
}

// stamp writes the identity of the image into it: what it is, what it
// contains, and who may log in.
func stamp(o Options, rootfs string, id *identity.Identity, packages []string, users []nospkg.User, pkgServices []nospkg.Service) error {
	osRelease := fmt.Sprintf(`NAME="NOSaic"
ID=nosaic
VERSION="%s"
VERSION_ID="%s"
PRETTY_NAME="NOSaic %s (%s)"
NOSAIC_BOARD=%s
NOSAIC_ARCH=%s
NOSAIC_PROFILE=%s
HOME_URL="https://github.com/salvaged-silicon/nosaic-switch"
`, o.Version, o.Version, o.Version, o.Board.ID, o.Board.ID, o.Arch.ID, o.Profile.Name)
	if err := writeFile(rootfs, "/etc/os-release", osRelease, 0o644); err != nil {
		return err
	}

	// A self-describing image: what it contains is recorded in it, so the
	// question can be answered on the box rather than by inspecting files.
	sort.Strings(packages)
	meta := map[string]any{
		"version": o.Version, "board": o.Board.ID, "arch": o.Arch.ID,
		"profile": o.Profile.Name, "init": o.Profile.Init, "packages": packages,
	}
	b, _ := json.MarshalIndent(meta, "", "  ")
	if err := writeFile(rootfs, "/etc/nosaic/image.json", string(b)+"\n", 0o644); err != nil {
		return err
	}

	// The board's own description travels with the image. Without it the CLI
	// would have to be told which board it is running on, on the one machine
	// that has no excuse not to know -- and the platform HAL would be
	// addressing registers from a board id typed at a prompt.
	// Board.Path is the board.yml file itself, not the directory holding it.
	if src := o.Board.Path; src != "" {
		yml, err := os.ReadFile(src)
		if err != nil {
			return fmt.Errorf("reading the board description to place in the image: %w", err)
		}
		if err := writeFile(rootfs, "/etc/nosaic/board.yml", string(yml), 0o644); err != nil {
			return err
		}
	}

	// The account exists with no password, per base/identity.yml. An empty
	// password field is not "any password will do": it means no password is
	// required, and with no network login enabled the console is the only way
	// in until one is set.
	passwd := fmt.Sprintf("root:x:0:0:root:/root:/bin/sh\n%s:x:1000:1000:NOSaic:/home/%s:/bin/sh\n",
		id.Account, id.Account)
	shadow := fmt.Sprintf("root:*:::::::\n%s::::::::\n", id.Account)
	group := fmt.Sprintf("root:x:0:\n%s:x:1000:\n", id.Account)

	// Accounts the installed packages asked for. They are locked: these exist
	// for a daemon to run as, and one that can also be logged into is a way in
	// that nobody chose to open.
	for _, u := range dedupeUsers(users, id.Account) {
		home, sh := u.Home, u.Shell
		if home == "" {
			home = "/"
		}
		if sh == "" {
			sh = "/sbin/nologin"
		}
		passwd += fmt.Sprintf("%s:x:%d:%d:%s:%s:%s\n", u.Name, u.UID, u.GID, u.Name, home, sh)
		shadow += fmt.Sprintf("%s:!:::::::\n", u.Name)
		group += fmt.Sprintf("%s:x:%d:\n", u.Name, u.GID)
	}

	if err := writeFile(rootfs, "/etc/passwd", passwd, 0o644); err != nil {
		return err
	}
	if err := writeFile(rootfs, "/etc/shadow", shadow, 0o600); err != nil {
		return err
	}
	if err := writeFile(rootfs, "/etc/group", group, 0o644); err != nil {
		return err
	}

	// The CLI, which the cooling loop and the operator both need.
	haveGoCLI, err := installCLI(o.Root, rootfs, o.Arch.GoArch, o.Arch.GoARM, o.Version, o.Commit, o.Log)
	if err != nil {
		return err
	}
	// The C CLI provides `platform status` and `platform thermal` and refuses
	// the rest by name, so it is a CLI for the cooling loop's purposes and not
	// for anything that needs the Go one.
	haveCLI := haveGoCLI || packageInstalled(packages, "nosaic-cli")

	// The board's own configuration files.
	//
	// A datapath daemon is useless without them: the port map, the SerDes
	// polarity and the SDK properties are what turn an initialised chip into
	// one that carries traffic, and they are per board. Anything in the
	// board's config/ directory is placed under /etc/nosaic, which is where
	// everything on the running system looks for it.
	//
	// Some of these are generated rather than shipped -- a port map read from
	// your own switch is not in this repository -- so a board directory that
	// has none is normal and not an error. What is not normal is discovering
	// on the hardware that the image had none, which is why the count is
	// reported.
	if o.Board.Path != "" {
		cfgDir := filepath.Join(filepath.Dir(o.Board.Path), "config")
		if err := installAuthorizedKeys(cfgDir, rootfs, "root", o.Log); err != nil {
			return err
		}
		n, err := copyBoardConfig(cfgDir, rootfs)
		if err != nil {
			return err
		}
		if n > 0 {
			fmt.Fprintf(o.Log, "    %d board configuration file(s) into /etc/nosaic\n", n)
		}
	}

	// How the account becomes root. The profile decides -- sudo where there is
	// room for it, doas on the tier built for boards where there is not -- and
	// this refuses to build an image where the declared answer is not actually
	// present and setuid.
	privilege := o.Profile.Privilege
	if privilege == "" {
		privilege = id.Privilege
	}
	if err := writePrivilege(rootfs, id.Account, privilege, o.Log); err != nil {
		return err
	}

	// A self-test that runs only when asked for on the kernel command line.
	//
	// Reaching a login prompt proves the boot path; it does not prove the
	// system is usable. This checks the things an image must actually have --
	// a writable overlay, its own identity, the login account -- and then
	// powers off, so an automated boot terminates on success rather than
	// sitting at a prompt until a timeout it cannot distinguish from a hang.
	selftest := fmt.Sprintf(`#!/bin/sh
grep -q nosaic.selftest /proc/cmdline || exit 0

# Run alongside getty rather than before it, so one boot proves both that the
# system self-tests and that a login prompt actually appears. Powering off
# first would make those two checks mutually exclusive.
sleep 3

fail=0
say() { echo "NOSAIC-SELFTEST $*"; }

. /etc/os-release 2>/dev/null
[ "$ID" = nosaic ] && say "identity $PRETTY_NAME" || { say "FAIL no os-release"; fail=1; }

[ -f /etc/nosaic/image.json ] && say "manifest present" || { say "FAIL no image manifest"; fail=1; }

# The image must know what hardware it is on without the source tree. The
# platform HAL addresses registers from this file, so a switch that cannot say
# what board it is cannot safely touch its own hardware.
[ -f /etc/nosaic/board.yml ] && say "board description present" || { say "FAIL no board description"; fail=1; }

# /tmp must be writable by an ordinary user. It was root-owned and 0755 on the
# first real board, which no test caught because everything in this script runs
# as root -- so it is checked as the login account, not as whoever runs this.
if su -s /bin/sh -c "touch /tmp/.nosaic-selftest" %[1]s 2>/dev/null; then
    say "/tmp writable by %[1]s"; rm -f /tmp/.nosaic-selftest
else say "FAIL /tmp is not writable by %[1]s"; fail=1; fi

# The persistent configuration directory must exist and be writable.
#
# It is where per-switch configuration lives -- a port map read from this
# board, the SerDes polarity table -- and it is carried across from the
# initramfs. A boot path that mounts it, uses it and then leaves it behind
# produces a running system with no /mnt/data at all, and the failure is
# silent: the directory is simply absent, which reads as "nothing has been
# configured yet" rather than as a bug. That is exactly what the RAM boot did.
if [ -d /mnt/data/config ] && touch /mnt/data/config/.selftest 2>/dev/null; then
    say "persistent config directory present"; rm -f /mnt/data/config/.selftest
else say "FAIL no writable /mnt/data/config"; fail=1; fi

# A path to root. Without one the switch cannot reach its own hardware -- the
# platform HAL opens PCI resources that are root-only -- and every minimal
# image shipped that way until the first real board hit it. Checked as a real
# elevation, not as "the binary exists": a helper that is not setuid exists
# perfectly well and does nothing.
priv=""
[ -u /usr/bin/doas ] && priv=/usr/bin/doas
[ -u /usr/bin/sudo ] && priv=/usr/bin/sudo
if [ -z "$priv" ]; then say "FAIL no setuid privilege helper"; fail=1
elif [ "$(su -s /bin/sh -c "$priv -n id -u" %[1]s 2>/dev/null)" = 0 ]; then
    say "privilege $priv elevates to root"
else say "FAIL $priv did not elevate"; fail=1; fi

# The overlay is what makes a read-only image usable. If it is not writable the
# system boots and then fails the first time anything tries to save state.
if touch /run/nosaic-selftest 2>/dev/null; then say "overlay writable"
else say "FAIL overlay is not writable"; fail=1; fi

# The image must be read-only underneath, or it is not immutable and an
# upgrade could not be atomic.
if touch /nosaic-should-fail 2>/dev/null; then
    say "note: the root is writable via the overlay, as intended"
    rm -f /nosaic-should-fail
fi

grep -q "^admin:" /etc/passwd && say "login account present" || { say "FAIL no admin account"; fail=1; }

# Persistence. A count that survives a reboot is the only honest way to show
# that the data partition is real rather than a tmpfs pretending to be one.
if mountpoint -q /mnt/data 2>/dev/null || [ -d /mnt/data/config ]; then
    n=0
    [ -f /mnt/data/boot-count ] && n=$(cat /mnt/data/boot-count 2>/dev/null || echo 0)
    n=$((n + 1))
    echo "$n" > /mnt/data/boot-count 2>/dev/null && say "boot count $n" || { say "FAIL data partition is not writable"; fail=1; }
    [ -d /mnt/data/config ]  && say "config directory present"  || { say "FAIL no config directory"; fail=1; }
    [ -d /mnt/data/secrets ] && say "secrets directory present" || { say "FAIL no secrets directory"; fail=1; }
elif [ -f /etc/nosaic/ramboot ]; then
    # A RAM boot has no persistent storage and is not supposed to. Asserting
    # otherwise fails an image that is behaving exactly as intended, which is
    # how the first network boot of a new switch would have reported itself
    # broken.
    say "no data partition, as expected for a RAM boot"
else
    say "FAIL no data partition mounted"; fail=1
fi
# Network. Reported here rather than trusted from the service's own exit code,
# because "the unit started" and "the address is on the interface" are
# different claims -- and on a switch reached through a serial cable in another
# building, the second one is the one that matters.
if [ -r /etc/nosaic/network.conf ]; then
    want=0; got=0; absent=0
    while read -r kind name rest; do
        [ "$kind" = "iface" ] || continue
        want=$((want + 1))
        addr=$(echo "$rest" | awk "{print \$1}")
        if ! ip link show "$name" >/dev/null 2>&1; then
            absent=$((absent + 1)); continue
        fi
        ip addr show dev "$name" 2>/dev/null | grep -q "${addr%%/*}" && got=$((got + 1))
    done < /etc/nosaic/network.conf
    say "network $got of $want addresses set, $absent interface(s) absent"
    # An interface that exists and did not take its address is a fault. One
    # that does not exist yet is the datapath not being up, which is expected
    # on a management-plane boot.
    [ $((got + absent)) -eq "$want" ] || { say "FAIL an interface is present but unconfigured"; fail=1; }
fi

grep -q "^admin::" /etc/shadow && say "no password set, as shipped" || { say "FAIL admin has a password"; fail=1; }

# Every declared service must have something to run.
#
# Checked statically rather than by asking whether each one is up, because
# "up" is timing dependent -- a datapath daemon legitimately takes minutes to
# initialise a chip, and a health check that races it is worse than none.
# Whether the binary exists is not timing dependent, and it is the failure that
# actually happened: the virtual platform declared an nosd service for a
# package that was never built, so it restarted a missing binary forever with
# the failure going to a log nobody reads, and the boot test passed every time.
svc_missing=0
svc_seen=0
for r in /etc/s6-rc/source/*/run /etc/systemd/system/*.service; do
    [ -f "$r" ] || continue
    svc_seen=$((svc_seen + 1))
    # The delimiter is not "|", which is also the alternation this pattern
    # needs. Getting that wrong produced a check that parsed nothing, found
    # nothing missing, and reported "all 0 declared services" -- passing
    # exactly as loudly as a real one.
    prog=$(sed -nE "s#^(exec|ExecStart=) ?(/[^ ]+).*#\2#p" "$r" | head -1)
    if [ -z "$prog" ]; then
        say "FAIL $r declares no program this check can read"; svc_missing=1; continue
    fi
    [ -x "$prog" ] || { say "FAIL $r runs $prog, which is not installed"; svc_missing=1; }
done
[ "$svc_seen" -gt 0 ] || { say "FAIL no service definitions found to check"; svc_missing=1; }
[ "$svc_missing" = 0 ] && say "all $svc_seen declared services have their binaries" || fail=1

# Commit or decline the trial. This is what "confirms itself healthy" means in
# practice: the system that just booted decides whether it is good enough to
# keep, and if it never does, the initramfs rolls back on a later boot.
#
# Deliberately gated on the health checks rather than on merely having reached
# userspace. An image that boots and does not work is exactly the case rollback
# exists for, and committing on "init ran" would defeat it.
#
# Where the pointer lives is not fixed. A board with a boot partition keeps it
# there; one whose bootloader owns the whole disk has no boot partition, and
# the initramfs puts the pointer on the data filesystem instead -- the same
# choice it makes, resolved the same way. This was hard-coded to /mnt/boot and
# would have committed nothing on such a board: the trial would simply roll
# back three boots later with nothing saying why.
B=""
[ -d /mnt/boot/boot ] && B=/mnt/boot/boot
[ -z "$B" ] && [ -d /mnt/data/boot ] && B=/mnt/data/boot
if [ -n "$B" ] && [ -f "$B/trial" ]; then
    if [ "$fail" = 0 ]; then
        mv "$B/trial" "$B/active"
        rm -f "$B/tries"
        sync
        say "COMMIT the trial slot is now active ($B)"
    else
        say "NOCOMMIT health checks failed; this trial will roll back"
    fi
fi

[ "$fail" = 0 ] && say "OK" || say "FAILED"
sync
poweroff -f
`, id.Account)
	// Confirming a trial detaches, and that is not a style choice.
	//
	// The service is an s6 oneshot, and "s6-rc -u change default" waits for
	// every oneshot with a 120-second budget. Confirmation legitimately takes
	// longer than that: it waits up to five minutes for a datapath, because a
	// daemon carrying a vendor SDK needs about eighty seconds to bring up a
	// Trident2+ and a check that races it would roll back a good image. Run
	// inline, a trial whose datapath never comes up would hold the bundle past
	// its deadline, and the init script reads that as the service database
	// failing to come up -- so a switch that was merely declining an upgrade
	// would drop to a rescue shell and look far worse than it is.
	//
	// So the boot does not wait for it. The answer is written to the console
	// when it arrives, and nothing downstream depends on it: the rollback is
	// driven by the initramfs counter, not by this process finishing.
	if err := writeFile(rootfs, "/etc/nosaic/trial-confirm.sh", confirmScript, 0o755); err != nil {
		return err
	}
	if err := writeFile(rootfs, "/etc/nosaic/selftest.sh", selftest, 0o755); err != nil {
		return err
	}

	// Mount points, before anything init-specific.
	//
	// These were created at the end of this function, after the branch that
	// returns early for an s6 profile -- so that profile got no /proc, /sys or
	// /dev, and its init reported three mounts failing with "No such file or
	// directory". Shared setup belongs before the branch, not after it.
	// Modes matter here and 0755 is not right for all of them. /tmp at 0755
	// and owned by root means no unprivileged process can write a temporary
	// file -- which on the first real board presented as "wget: can't open
	// /tmp/x: Permission denied" and looks nothing like a missing sticky bit.
	// /root at 0755 is world-readable, which it should not be.
	dirs := map[string]uint32{
		"/proc": 0o755, "/sys": 0o755, "/dev": 0o755, "/run": 0o755,
		"/tmp":                0o1777, // sticky and world-writable, as everywhere else
		"/root":               0o700,
		"/home/" + id.Account: 0o755,
		"/mnt":                0o755,
		"/etc/nosaic":         0o755,
	}
	for d, mode := range dirs {
		full := filepath.Join(rootfs, d)
		if err := os.MkdirAll(full, os.FileMode(mode&0o777)); err != nil {
			return err
		}
		// MkdirAll applies the process umask, and a parent that already
		// exists keeps whatever mode it had, so the mode is set explicitly --
		// with a raw chmod, because os.Chmod takes an os.FileMode and Go
		// spells sticky 1<<20 rather than 0o1000. Passing 0o1777 to os.Chmod
		// produces 0777: world-writable with no sticky bit, so any user can
		// delete another's files in /tmp. That is precisely the bug this map
		// was added to fix, made a second time in the fix itself, and it was
		// invisible because 0777 passes every "is /tmp writable" check.
		if err := chmodRaw(full, uint32(mode)); err != nil {
			return err
		}
	}

	// Services are declared once and rendered for whichever init this profile
	// runs. This is the whole reason recipes never write unit files: the same
	// declaration below produces an s6-rc service directory here and a systemd
	// unit elsewhere, and neither is hand-maintained.
	// The board's addresses, if it states any. Declared as a service like
	// everything else, so the same file works under systemd and under s6.
	hasNet, err := writeNetwork(o, rootfs)
	if err != nil {
		return err
	}
	if _, err := writeBoardFRR(o, rootfs); err != nil {
		return err
	}
	var services []svcgen.Service

	// Services the installed packages declared.
	//
	// The package already carries the rendered service files -- they are
	// generated when it is built, so that installing it onto a running switch
	// brings its unit with it. What the package cannot do is enrol itself in
	// whatever starts things at boot, because that is the image's business:
	// under s6-rc it is membership of the "default" bundle, under systemd a
	// link from multi-user.target.wants, and neither exists yet when the
	// package is built. Re-declaring them here does that. It also rewrites the
	// same files from the same generator, which is harmless.
	//
	// Left out, a package's service is present, correct, and never started --
	// s6-svstat reports it as "down (not started yet)", which reads like a
	// service that failed rather than one nothing ever asked for.
	for _, s := range pkgServices {
		services = append(services, svcgen.Service{
			Name: s.Name, Exec: s.Exec, After: s.After,
			Wants: s.Wants, Restart: s.Restart,
		})
	}

	/*
	 * ⚠ THE SERVICE IS NOT CONDITIONAL ON THE BOARD SHIPPING A CONFIG.
	 *
	 * It used to be gated on hasNet, so a board that shipped no
	 * config/network.conf got no network service at all -- and the runtime
	 * script's whole point is that it prefers /mnt/data/config/network.conf,
	 * which is where a switch's OWN addresses belong. Removing one lab
	 * switch's addresses from the image therefore removed addressing from
	 * every switch built from it, silently: the script that would have said
	 * so was never installed, so the boot log carried no NOSAIC-NET line at
	 * all and the box came up on the console with a random tg3 MAC.
	 *
	 * The script already handles having nothing to do -- it exits 0 when
	 * neither file is readable. Always installing it is what makes "the
	 * image is generic and the addresses are per switch" actually work.
	 */
	_ = hasNet
	{
		exec := "/etc/nosaic/apply-network.sh"
		if n := o.Board.NetWaitSecs; n > 0 {
			exec = fmt.Sprintf("/bin/sh -c \"NOSAIC_NET_WAIT=%d /etc/nosaic/apply-network.sh\"", n)
		}
		/*
		 * After the datapath, on a board that has one.
		 *
		 * Two things follow from the edge and neither is cosmetic. At boot
		 * it stops this running before the front-panel interfaces exist,
		 * which is what made it wait sixty seconds for swp49 and then give
		 * up. And because it is a oneshot, s6-rc treats it as done for
		 * good once it has succeeded -- so without the edge, stopping the
		 * datapath leaves it "up" while every interface it configured has
		 * been deleted, and bringing the datapath back does not re-run it.
		 *
		 * That is exactly the state this board kept ending up in: a
		 * restart of nosd alone, addresses gone, adjacencies gone, and the
		 * service that would restore them reporting success. With the edge
		 * s6-rc stops it with the datapath and re-runs it after, which is
		 * what makes `s6-rc -u change default` a working recovery.
		 */
		netAfter := []string{}
		if datapathInstalled(o, packages) {
			netAfter = append(netAfter, "nosd")
		}
		services = append(services, svcgen.Service{
			Name:    "network-config",
			Exec:    exec,
			After:   netAfter,
			Restart: "never",
		})

		/*
		 * And a reconciler, because the edge above is not enough.
		 *
		 * The `after nosd` edge works when s6-rc drives the transition --
		 * `s6-rc -u change default` stops network-config with the datapath
		 * and re-runs it after. It does nothing for the case that actually
		 * happens unattended: nosd is supervised with restart:always, so
		 * when it crashes the SUPERVISOR restarts it directly and s6-rc is
		 * never involved. The taps are destroyed and recreated bare, the
		 * loopback address goes with them, and the oneshot that would put
		 * them back is still marked done from boot.
		 *
		 * A switch in that state boots correctly, runs for days, and then
		 * silently stops routing at a moment nothing logged -- which is how
		 * it was found: twice, both times read as something else.
		 *
		 * So kernel state (apply_vrfs, apply_ifaces, apply_routes) is
		 * level-triggered on a timer -- asking what the state IS and putting
		 * back anything missing -- while datapath CLI state (apply_vlans,
		 * apply_ports) is re-applied (and retried until converged) when nosd
		 * restarts, so healthy live CLI edits are never overwritten every 30s.
		 *
		 * NOSAIC_NET_WAIT=0 because the waiting was the boot-time job and
		 * is already over; this converges in one pass and then reconciles.
		 * A pass with nothing to do prints nothing, so a healthy switch
		 * shows no periodic noise in its log.
		 */
		reconcileExec := "/bin/sh -c \"NOSAIC_NET_RECONCILE=30 NOSAIC_NET_WAIT=0 " +
			"/etc/nosaic/apply-network.sh\""
		if o.Arch.GoArch != "" {
			reconcileExec = "/usr/bin/nosaic serve"
		}
		services = append(services, svcgen.Service{
			Name:    "network-reconcile",
			Exec:    reconcileExec,
			After:   []string{"network-config"},
			Restart: "always",
		})
	}

	// Confirming a trial boot, which is what makes a bad upgrade roll back
	// without anyone watching.
	//
	// Runs on every boot and does nothing on almost all of them: with no trial
	// pending it reads the boot state and exits. When there is one, it waits
	// for the datapath and asks whether this image actually works, because an
	// image that reaches userspace and does not forward is the exact case
	// rollback exists for.
	//
	// Deliberately ordered after nothing at all.
	//
	// This service reports on a broken image, so it must not sit downstream of
	// anything that a broken image can stall. Both attempts to give it a
	// sensible dependency were wrong in the same way:
	//
	//   after nosd            s6 will not start a service whose dependency
	//                         never comes up, and a datapath that never comes
	//                         up is the exact failure being reported
	//   after network-config  apply-network.sh waits up to 600 s for the
	//                         front-panel ports to appear, and on a broken
	//                         image they never do
	//
	// Each made the most important case the silent one: the board rolled back
	// correctly and explained nothing. It needs neither. The boot state is
	// mounted before init runs, and it waits for the datapath itself.
	//
	// Restart never: declining is a normal outcome, and retrying would only
	// re-ask a question already answered.
	services = append(services, svcgen.Service{
		Name:    "trial-confirm",
		Exec:    "/etc/nosaic/trial-confirm.sh",
		Restart: "never",
	})

	// The console a login is offered on. Getting this wrong does not fail: the
	// getty starts, reconfigures the port, and every byte after it is noise at
	// the speed anyone is actually watching. On this fleet's Aristas that made
	// a working switch look hung, twice, and cost two power cycles.
	consoleDev, consoleBaud := o.Board.ConsolePort()

	// Cooling, before anything that makes the box work harder.
	//
	// Every switch has fans, and a switch running without a control loop is
	// running on whatever duty its firmware left behind. That is survivable
	// for a bring-up session with someone watching and is not a way to leave a
	// machine: this board's thermal failure mode is silent.
	//
	// Started for any board whose HAL can drive fans. A board that cannot says
	// so at runtime and the service exits saying it, which is louder than
	// never having existed.
	//
	// Restart "always" on purpose. The loop sets the fans to full on the way
	// out, so a crash leaves the box cool and noisy rather than cool and
	// unmanaged -- but noisy-forever is a bad resting state, and something has
	// to bring regulation back.
	// ⚠ AND ONLY ON A BOARD THAT HAS SOMETHING TO REGULATE.
	//
	// Declaring a platform HAL is not the same as having sensors. A board can
	// have an SCD -- and want it, for the SMBus and the resets -- while
	// declaring no `smbus:` sensor map and no `thermal:` curve because nobody
	// has measured them yet. Starting a cooling loop there gives a service
	// that exits "this board has no fan control" the moment it runs, and
	// `restart: always` then respawns it several times a second, for ever.
	//
	// That is not a tidiness problem. On the 7150S-52 it printed a line per
	// restart at 9600 baud and twice destroyed the output of the command
	// somebody was running on the console at the time -- the same console that
	// is the only way into a board whose datapath is not up yet. The bug is
	// starting a regulator for a board with nothing to regulate, so the fix is
	// not to start one.
	if haveCLI && o.Board.PlatformHAL.Driver != "" && wantsThermalService(o.Board) {
		// ⚠ NOT ON THE CONSOLE. This prints a line per sensor sweep, for ever,
		// on a board whose console is 9600 baud. It buries everything else,
		// it makes a serial session unusable at exactly the moment somebody
		// needs one -- a box that has lost its network is reached this way and
		// no other -- and on this fleet it has already turned a recoverable
		// boot into an hour of fighting a console that drops every other
		// character. The readings are worth keeping; the console is not the
		// place to keep them.
		services = append(services, svcgen.Service{
			Name:    "thermal",
			Exec:    "/usr/bin/nosaic platform thermal",
			After:   []string{"network"},
			Restart: "always",
			Verbose: true,
		})
	}

	// The board's i2c parts, declared because x86 has no device tree to
	// declare them. Before the datapath and before anything that reads a
	// sensor: a hwmon entry that appears late is indistinguishable from one
	// that never appears. See i2cDevicesScript.
	haveI2C := false
	if script := i2cDevicesScript(o.Board); script != "" {
		if err := writeFile(rootfs, "/etc/nosaic/i2c-devices.sh", script, 0o755); err != nil {
			return err
		}
		services = append(services, svcgen.Service{
			Name:    "i2c-devices",
			Exec:    "/etc/nosaic/i2c-devices.sh",
			Restart: "never",
		})
		haveI2C = true
	}

	// The switch chip, released from the board controller's reset.
	//
	// A separate oneshot rather than something the datapath does for itself,
	// because it is platform work and not datapath work: the chip is held in
	// reset by the board, and which board is a different question from which
	// silicon. A board whose chip needs no releasing simply has no HAL driver
	// and gets no service.
	// The Go CLI specifically: the C one refuses release-asic by name, and a
	// generated service that runs a refusal exits non-zero and takes the
	// service database down with it. Refusing is right when an operator types
	// it and wrong when a unit file does, so the unit is not written at all
	// where the command cannot work.
	if haveGoCLI && o.Board.PlatformHAL.Driver != "" && datapathInstalled(o, packages) {
		// Through a script, not an exec line: it has to report a failed
		// release without BEING a failure. See releaseASIC for why that is
		// right and why it does not weaken A/B rollback.
		if err := writeFile(rootfs, "/etc/nosaic/release-asic.sh", releaseASIC, 0o755); err != nil {
			return err
		}
		services = append(services, svcgen.Service{
			Name:    "asic-release",
			Exec:    "/etc/nosaic/release-asic.sh",
			Restart: "never",
			Verbose: true,
		})
	}

	// Interrupt delivery for the switch chip.
	//
	// The datapath drives the ASIC from userspace with no vendor kernel
	// module, and gets register access and DMA through sysfs and a reserved
	// memory window. Interrupts it cannot get that way, and without them the
	// SDK falls back to a polling thread that holds a core permanently and
	// still delivers only about twenty packets a second to the CPU.
	//
	// uio_pci_generic closes that: bound to the device, a read() on /dev/uioN
	// blocks until the chip raises INTx. It does not touch BAR mapping or DMA,
	// so nothing else about the BDE changes.
	//
	// A script rather than an inline command, because a service's exec line is
	// rendered into execline, where single quotes do NOT group -- see svcgen.
	//
	// After asic-release: the chip is not on the bus before that, so there is
	// nothing to bind to.
	if o.Board.PlatformHAL.ASICPCI != "" && datapathInstalled(o, packages) {
		script := strings.ReplaceAll(bindASICIRQ, "@ASIC_PCI@",
			o.Board.PlatformHAL.ASICPCI)
		if err := writeFile(rootfs, "/etc/nosaic/bind-asic-irq.sh", script, 0o755); err != nil {
			return err
		}
		after := []string{}
		// Matching the gate on the service itself: depending on a service
		// that was never written is a dangling edge, and s6-rc refuses the
		// whole database rather than one service.
		if haveGoCLI && o.Board.PlatformHAL.Driver != "" {
			after = append(after, "asic-release")
		}
		services = append(services, svcgen.Service{
			Name:    "asic-irq",
			Exec:    "/etc/nosaic/bind-asic-irq.sh",
			After:   after,
			Restart: "never",
		})
	}

	// The front-panel transmitters.
	//
	// The board gates each cage's laser and leaves them all off from power-on.
	// A switch that has booted should have its ports up, and a dark
	// transmitter produces the least visible fault there is: the link reads UP
	// from this end, because we lock onto the neighbour's light, while the
	// neighbour sees no carrier at all.
	//
	// Separate from asic-release because it is a different question -- one
	// concerns the switch chip, the other the optics in front of it -- and a
	// board might well want one without the other.
	//
	// ⚠ GATED ON THE CAGE TABLE, NOT JUST ON HAVING A DRIVER. A board that
	// declares a HAL but no cages has no transmitters to turn on and no
	// repeater in front of them, so `nosaic platform tx all on` answers
	// ErrUnsupported -- and an oneshot that exits non-zero here takes nosd
	// with it, exactly as the repeater comment below describes. Declaring a
	// HAL driver must not cost a board its datapath.
	if haveGoCLI && o.Board.PlatformHAL.Driver != "" && o.Board.PlatformHAL.Cages != nil {
		// The signal repeater in front of some cages, before the cages.
		//
		// A board with none says so and this is a no-op; a board with one and
		// no generated tuning says that too, once, rather than silently
		// leaving those ports conditioning nothing. Either way it must not
		// stop the boot -- the ports it serves are a subset, and the rest of
		// the switch works without them.
		// ⚠ ITS FAILURE MUST NOT BLOCK THE DATAPATH, AND SAYING SO IN A
		// COMMENT IS NOT ENOUGH -- s6-rc will not start a service whose
		// dependency failed, so an oneshot that exits non-zero here takes nosd
		// with it and the switch comes up with no forwarding at all. That
		// happened: a board with no generated tuning lost its entire datapath
		// over a repeater serving two of its fifty-two ports.
		//
		// The ordering is still wanted, so the service stays and always
		// succeeds; what went wrong is a line in its log.
		// ⚠ A SCRIPT, NOT `sh -c`. An Exec is split into words for execline,
		// so `/bin/sh -c "..."` does not arrive as one argument: sh is left
		// INTERACTIVE on the console. It then never exits, so this oneshot
		// never completes and every service ordered after it -- including the
		// network -- never starts; and it reads the console, so it takes every
		// other character from anyone trying to log in and fix it. A switch
		// with no network and an unusable console, from a quoting mistake.
		if err := writeFile(rootfs, "/etc/nosaic/retimer-init.sh",
			"#!/bin/sh\n"+
				"# Generated by nosaic. Program the signal repeater, and never\n"+
				"# fail: the ports it serves are a subset of the front panel,\n"+
				"# and the rest of the switch must come up without them.\n"+
				"mkdir -p /var/log\n"+
				"exec >>/var/log/retimer.log 2>&1\n"+
				"/usr/bin/nosaic platform retimer --program || true\n", 0o755); err != nil {
			return err
		}
		services = append(services, svcgen.Service{
			Name:    "retimer",
			Exec:    "/etc/nosaic/retimer-init.sh",
			Restart: "never",
		})
		if err := writeFile(rootfs, "/etc/nosaic/transceivers-init.sh",
			"#!/bin/sh\n"+
				"# Generated by nosaic. Enable all front-panel transmitters, and never\n"+
				"# fail: a cage that will not change is a single port problem, not a\n"+
				"# reason to abort the boot and leave the whole switch unreachable.\n"+
				"/usr/bin/nosaic platform tx all on || echo 'transceivers: partial failure (see above), continuing'\n", 0o755); err != nil {
			return err
		}
		services = append(services, svcgen.Service{
			Name:    "transceivers",
			Exec:    "/etc/nosaic/transceivers-init.sh",
			Restart: "never",
		})
	}

	// The same job on a board that has no platform HAL yet.
	//
	// Identical in purpose to `transceivers` above and different in mechanism:
	// a script the board ships, rather than a driver the HAL drives. A board
	// being brought up has silicon before it has a HAL, and without this its
	// ports stay dark for as long as the HAL takes -- which is exactly the
	// period when being able to test the datapath matters most.
	//
	// Both are never emitted: a board with a HAL driver uses it.
	if !(haveGoCLI && o.Board.PlatformHAL.Driver != "") && o.Board.FrontPanelInit != "" {
		src := filepath.Join(filepath.Dir(o.Board.Path), o.Board.FrontPanelInit)
		b, err := os.ReadFile(src)
		if err != nil {
			return fmt.Errorf("front_panel_init: %w", err)
		}
		if err := writeFile(rootfs, "/etc/nosaic/front-panel-init.sh", string(b), 0o755); err != nil {
			return err
		}
		services = append(services, svcgen.Service{
			Name:    "transceivers",
			Exec:    "/etc/nosaic/front-panel-init.sh",
			Restart: "never",
		})
		fmt.Fprintf(o.Log, "    front-panel init from %s\n", o.Board.FrontPanelInit)
	}

	// Re-arm the firmware's boot request, for boards whose firmware clears it
	// when it acts on it. Independent of the datapath: it only pokes CMOS.
	if o.Board.BootRearm != "" {
		src := filepath.Join(filepath.Dir(o.Board.Path), o.Board.BootRearm)
		b, err := os.ReadFile(src)
		if err != nil {
			return fmt.Errorf("boot_rearm: %w", err)
		}
		if err := writeFile(rootfs, "/etc/nosaic/boot-rearm.sh", string(b), 0o755); err != nil {
			return err
		}
		services = append(services, svcgen.Service{
			Name:    "boot-rearm",
			Exec:    "/etc/nosaic/boot-rearm.sh",
			Restart: "never",
		})
		fmt.Fprintf(o.Log, "    boot re-arm from %s\n", o.Board.BootRearm)
	}

	// The datapath.
	//
	// Named `nosd` rather than nosd-td2p: the unit, the CLI and the docs only
	// ever say `nosd`, and which chip is behind it is the image builder's
	// business. That is what makes a board with different silicon the same
	// system from here up.
	//
	// After asic-release, because the chip is not on the PCI bus until then
	// and the daemon would find nothing to open.
	if datapathInstalled(o, packages) {
		if err := writeFile(rootfs, "/etc/nosaic/switch-mac.sh", switchMAC, 0o755); err != nil {
			return err
		}
		macAfter := []string{"network"}
		// The identity PROM is an i2c device, instantiated by i2c-devices.
		if haveI2C {
			macAfter = append(macAfter, "i2c-devices")
		}
		services = append(services, svcgen.Service{
			Name:    "switch-mac",
			Exec:    "/etc/nosaic/switch-mac.sh",
			After:   macAfter,
			Restart: "never",
		})
		after := []string{"network", "switch-mac"}
		// Matching the gate on the service itself: depending on a service
		// that was never written is a dangling edge, and s6-rc refuses the
		// whole database rather than one service.
		if haveGoCLI && o.Board.PlatformHAL.Driver != "" {
			after = append(after, "asic-release")
		}
		if o.Board.PlatformHAL.ASICPCI != "" {
			after = append(after, "asic-irq")
		}
		// The board's sensors before the datapath, so a fan controller that
		// exists is driving fans by the time the chip starts making heat.
		if haveI2C {
			after = append(after, "i2c-devices")
		}
		// The optics before the datapath: nosd reads link state as it brings
		// ports up, and every port reads down until the transmitters are on.
		//
		// The repeater before both, and this ordering is not cosmetic: the
		// SerDes trains when the datapath brings a port up, and a repeater
		// programmed afterwards conditions a link that has already given up.
		if haveGoCLI && o.Board.PlatformHAL.Driver != "" && o.Board.PlatformHAL.Cages != nil {
			after = append(after, "retimer", "transceivers")
		} else if o.Board.FrontPanelInit != "" {
			after = append(after, "transceivers")
		}
		nosdExec := "/usr/sbin/nosd"
		if o.Board.DatapathNoBoot {
			nosdExec += " --no-boot"
		}
		services = append(services, svcgen.Service{
			Name:    "nosd",
			Exec:    nosdExec,
			After:   after,
			Restart: "always",
			// The SDK writes tens of thousands of lines bringing the chip up.
			// On a console at 9600 baud that is ten minutes of unusable
			// console for a few seconds of work.
			Verbose: true,
		})

		// gNMI streaming export, started for any board with the Go CLI: the
		// AS5610's C CLI has no gRPC stack to build one with, and never will
		// on 32-bit big-endian PowerPC. Idle, not absent, until an operator
		// sets a listen address -- Supervise's own reconcile loop notices a
		// configured gnmi_listen within one interval and starts the
		// listener, the same way the datapath notices a network.conf change.
		if haveGoCLI {
			services = append(services, svcgen.Service{
				Name:    "gnmi",
				Exec:    "/usr/bin/nosaic gnmi run",
				After:   []string{"nosd"},
				Restart: "always",
			})
			// Connect-RPC management API, same Go-only / idle-until-configured
			// model as gNMI: Supervise watches api_listen in internal/config
			// and refuses to open a listener until TLS + auth (or explicit lab
			// insecure mode) are configured.
			services = append(services, svcgen.Service{
				Name:    "api",
				Exec:    "/usr/bin/nosaic api run",
				After:   []string{"nosd"},
				Restart: "always",
			})
		}
	}

	// SIGHUP, not SIGTERM: a logged-in console is an interactive shell, which
	// ignores SIGTERM and held every reboot for s6-rc's whole stop timeout.
	// See svcgen.Service.DownSignal.
	consoleGetty := svcgen.Service{
		Name:       "getty-console",
		Exec:       fmt.Sprintf("/sbin/getty -L %s %d vt100", consoleDev, consoleBaud),
		After:      []string{"network"},
		DownSignal: "SIGHUP",
	}
	services = append(services, consoleGetty)

	if err := writeFile(rootfs, "/etc/profile", loginProfile, 0o644); err != nil {
		return err
	}

	switch o.Profile.Init {
	case "s6":
		if err := writeS6(o, rootfs, services...); err != nil {
			return err
		}
		return writeFile(rootfs, "/etc/hostname", "nosaic\n", 0o644)
	case "systemd":
		return writeSystemd(o, rootfs, services...)
	}

	inittab := `# Generated by nosaic. The minimal profile's init.
::sysinit:/bin/mount -t proc proc /proc
::sysinit:/bin/mount -t sysfs sys /sys
::sysinit:/bin/mount -t devtmpfs dev /dev
::sysinit:/bin/mkdir -p /dev/pts /run /tmp
::sysinit:/bin/mount -t devpts devpts /dev/pts
::sysinit:/bin/mount -t tmpfs tmpfs /run
::sysinit:/bin/mkdir -p /mnt/data /mnt/boot
::sysinit:/bin/hostname nosaic
::sysinit:/bin/echo "NOSAIC-BOOT userspace reached"
::once:/etc/nosaic/selftest.sh
` + fmt.Sprintf("::respawn:/sbin/getty -L %s %d vt100\n", consoleDev, consoleBaud) +
		`::ctrlaltdel:/sbin/reboot
::shutdown:/bin/umount -a -r
`
	if err := writeFile(rootfs, "/etc/inittab", inittab, 0o644); err != nil {
		return err
	}

	return writeFile(rootfs, "/etc/hostname", "nosaic\n", 0o644)
}

// The login account's numeric ids, as written into /etc/passwd above.
const (
	loginUID = 1000
	loginGID = 1000
)

// installAuthorizedKeys puts a board's config/authorized_keys where the SSH
// server will look for it.
//
// Site identity rather than board data, which is why it is gitignored and why
// it is the one file in config/ that does not land in /etc/nosaic. A board
// without one still builds, and the serial console is then the only way in --
// which is the state every board was in before dropbear was packaged.
//
// The keys go to ROOT rather than to the login account, and the reason is
// dropbear rather than preference: it refuses any account whose password field
// is blank, before it looks at a key, so the login account cannot be reached
// by key while the console can reach it without a password. Root's password is
// already locked (`*`), which is not blank, so key authentication is the only
// way in as root and password authentication can never succeed.
//
// The alternative was locking the login account too and giving the console an
// automatic login. That works, and it removes the login prompt -- which the
// image boot test waits for, and which is the one thing a person expects to
// see on a console. Not worth it for a cosmetic preference about which account
// SSH lands on.
func installAuthorizedKeys(dir, rootfs, account string, log io.Writer) error {
	b, err := os.ReadFile(filepath.Join(dir, "authorized_keys"))
	if err != nil {
		if os.IsNotExist(err) {
			return nil
		}
		return err
	}
	home := "/home/" + account
	uid, gid := loginUID, loginGID
	if account == "root" {
		home, uid, gid = "/root", 0, 0
	}

	// Ownership, and it is the whole of this function that can go wrong.
	//
	// Created root-owned and 0700, the account cannot traverse into its own
	// home: login fails with "can't change directory to /home/admin" and every
	// key is refused. 0755 on the home so it can be entered, 0700 on .ssh and
	// 0600 on the file because dropbear refuses a key others can write -- and
	// refuses it in a way that reads exactly like a key that does not work.
	if err := os.MkdirAll(filepath.Join(rootfs, home, ".ssh"), 0o700); err != nil {
		return err
	}
	if err := writeFile(rootfs, home+"/.ssh/authorized_keys", string(b), 0o600); err != nil {
		return err
	}
	for path, mode := range map[string]os.FileMode{
		home:                           0o755,
		home + "/.ssh":                 0o700,
		home + "/.ssh/authorized_keys": 0o600,
	} {
		full := filepath.Join(rootfs, path)
		if err := os.Chmod(full, mode); err != nil {
			return err
		}
		if err := os.Lchown(full, uid, gid); err != nil {
			return fmt.Errorf("chown %s to %d:%d: %w", path, uid, gid, err)
		}
	}
	n := 0
	for _, l := range strings.Split(string(b), "\n") {
		if l = strings.TrimSpace(l); l != "" && !strings.HasPrefix(l, "#") {
			n++
		}
	}
	fmt.Fprintf(log, "    %d authorized key(s) for %s\n", n, account)
	return nil
}

// copyBoardConfig places a board's config/ directory under /etc/nosaic.
func copyBoardConfig(dir, rootfs string) (int, error) {
	entries, err := os.ReadDir(dir)
	if err != nil {
		if os.IsNotExist(err) {
			return 0, nil
		}
		return 0, err
	}
	n := 0
	for _, e := range entries {
		if e.IsDir() {
			continue
		}
		// Handled separately: it is not SDK configuration and /etc/nosaic is
		// not where an SSH server looks for it.
		if e.Name() == "authorized_keys" {
			continue
		}
		b, err := os.ReadFile(filepath.Join(dir, e.Name()))
		if err != nil {
			return n, err
		}
		if err := writeFile(rootfs, "/etc/nosaic/"+e.Name(), string(b), 0o644); err != nil {
			return n, err
		}
		n++
	}
	return n, nil
}

// datapathInstalled reports whether the board's datapath package is actually
// in this image.
//
// Not the same question as whether the board wants one. A board whose datapath
// is not built yet is a normal state during a port, and the build says so and
// carries on -- but it must then not also declare a service for it. Declaring
// one produces an image that warns "this will not forward anything" and then
// spends the rest of its life restarting a binary that was never installed,
// with the failure going to a log nobody reads. The virtual platform shipped
// exactly that, and its boot test passed every time.
// packageInstalled reports whether a named package made it into the image.
//
// Matched by the "name-version" prefix the package list uses, the same way
// datapathInstalled does, so a package that failed to build is absent here
// rather than assumed present.
func packageInstalled(packages []string, want string) bool {
	for _, p := range packages {
		if strings.HasPrefix(p, want+"-") {
			return true
		}
	}
	return false
}

func datapathInstalled(o Options, packages []string) bool {
	want := o.Board.DatapathPackage()
	if want == "" {
		return false
	}
	for _, p := range packages {
		if strings.HasPrefix(p, want+"-") {
			return true
		}
	}
	return false
}

// dedupeUsers returns the accounts to add, in a stable order, having removed
// duplicates and anything that would shadow an account the image already has.
//
// Two packages asking for the same account is normal -- a suite split across
// several packages shares one -- and the same name twice in /etc/passwd is not
// an error anybody notices, it just means the second entry is never reached.
// A package colliding with root or the login account is a different matter and
// is refused rather than silently applied, because that one locks the operator
// out of their own switch.
func dedupeUsers(users []nospkg.User, account string) []nospkg.User {
	seen := map[string]bool{"root": true, account: true}
	var out []nospkg.User
	for _, u := range users {
		if u.Name == "" || seen[u.Name] {
			continue
		}
		seen[u.Name] = true
		out = append(out, u)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Name < out[j].Name })
	return out
}

// confirmScript detaches the trial confirmation from the boot. See the comment
// at its use for why that is required rather than merely tidy.
const confirmScript = `#!/bin/sh
# Generated by nosaic. Detach the trial confirmation from the boot.
setsid /usr/bin/nosaic upgrade confirm </dev/null >/dev/console 2>&1 &
exit 0
`

// staleFinding is one selected package that is older than the source it was
// built from.
type staleFinding struct {
	pkg    string // the package file about to be composed into the image
	recipe string // the recipe that builds it
	source string // the source file that changed after it was built
	by     time.Duration

	// recipeChanged is a finding by content: the recipe directory no longer
	// hashes to what the package recorded. It has no "by", since a digest
	// does not say when.
	recipeChanged bool

	// predatesDigest is a finding by file time against the recipe directory,
	// for a package too old to have recorded a digest. It warns rather than
	// refuses: a fresh clone or a new worktree gives every recipe file a new
	// mtime without changing a byte, so refusing here would stop builds that
	// are perfectly current. Rebuilding the package records a digest and moves
	// it onto the check above, which compares content and cannot false-alarm.
	predatesDigest bool
}

// stalePackages reports selected packages that are older than the source they
// were built from.
//
// `make image` composes whatever is already in out/packages, which is right --
// building an image should not rebuild the world. But three of the recipes
// build from directories inside this repository, and for those "already built"
// and "current" are different things. Editing cli/ or datapath/ and composing
// an image ships the previous binary, and the image looks correct in every way
// except behaviour.
//
// It has cost real time: a CLI shipped without the commands just added to it,
// and a datapath shipped without the contract ops the CLI had started calling,
// each diagnosed on hardware as a missing feature rather than a stale build.
//
// Every recipe is checked, not only those three. A package records the digest
// of the recipe directory it was built from (recipe.Digest), and one whose
// recipe no longer matches is stale however it fetches its source: an FRR
// package built before its recipe gained isisd went into an image unremarked
// while only local sources were checked. Packages built before the digest was
// recorded fall back to file times, and only for local sources, as before.
//
// The second return is a checking failure rather than a finding. The two are
// kept apart because they mean opposite things: a finding stops the build, and
// a check that could not run must not, or a bug in here becomes a bug that
// stops images being built.
func stalePackages(o Options, refs []pkgRef) (found []staleFinding, checkErr error) {
	defer func() {
		if p := recover(); p != nil {
			found, checkErr = nil, fmt.Errorf("%v", p)
		}
	}()

	others, err := siblingSubdirs(o.Root)
	if err != nil {
		return nil, err
	}

	for _, r := range refs {
		// A package can be present without a recipe of that name -- a virtual
		// provide resolves to a differently-named recipe -- so a miss here is
		// ordinary and not worth reporting.
		recPath := filepath.Join(o.Root, "recipes", r.Name, "recipe.yml")
		rec, err := recipe.Load(recPath)
		if err != nil || rec == nil {
			continue
		}
		pkgPath := filepath.Join(o.PackageDir, r.file)
		pkg, err := os.Stat(pkgPath)
		if err != nil {
			continue
		}

		// The recipe is source too: it carries the compiler flags, the build
		// targets, the dependencies and what gets staged, and its patches
		// change the upstream code, so changing it changes the package
		// without touching a line of C. Compared by content where the package
		// recorded it.
		recorded := ""
		if m, err := nospkg.ReadManifestFile(pkgPath); err == nil {
			recorded = m.Build.Recipe
		}
		if recorded != "" {
			now, err := recipe.Digest(filepath.Dir(recPath))
			if err != nil {
				return nil, err
			}
			if now != recorded {
				found = append(found, staleFinding{
					pkg:           r.file,
					recipe:        r.Name,
					source:        rel(o.Root, filepath.Dir(recPath)),
					recipeChanged: true,
				})
				continue
			}
		}
		// A package that predates the digest is checked by file time instead.
		//
		// ⚠ THE WHOLE RECIPE DIRECTORY, NOT JUST recipe.yml. A kernel's config
		// fragments and a recipe's patches sit beside it and change what the
		// package contains without recipe.yml being touched -- and the kernel
		// is exactly where that bites, because a fragment is how a board asks
		// for a driver.
		//
		// This is not hypothetical. The Nexus 3172TQ's first flash install
		// shipped a linux package built six days before the fragment that
		// added CONFIG_SENSORS_ADT7462=m. The image had the modules.dep of a
		// kernel it did not contain: no adt7462, no pca953x, no pmbus. So
		// i2c-devices exited 1, the s6 database never came up, nosd never
		// started, no interface was ever created and the switch booted to a
		// login prompt with no management address. Nothing in the build said
		// a word, because the package recorded no digest and its source is a
		// url -- which used to mean no check ran at all.
		hasLocal := rec.Source != nil && rec.Source.Local != ""

		newest, name := time.Time{}, ""
		fromRecipeDir := false
		if recorded == "" {
			if hasLocal {
				// Unchanged: recipe.yml's own time, as it always was.
				if fi, err := os.Stat(recPath); err == nil {
					newest, name = fi.ModTime(), recPath
				}
			} else {
				// New. A url recipe has no tree of ours, which used to mean no
				// check at all -- the hole the kernel fell through. The whole
				// recipe directory counts, because a kernel's config fragments
				// decide what the package contains and never touch recipe.yml.
				newest, name = newestSource(filepath.Dir(recPath), nil)
				fromRecipeDir = !newest.IsZero()
			}
		}

		// A url source has no tree of ours to walk. That is a reason to skip
		// the source comparison below, and not a reason to skip the recipe
		// comparison above -- which is what returning here unconditionally
		// used to do.
		if hasLocal {
			// Only the part of the tree this recipe actually compiles.
			// nosd-td2p and nosd-tdp both declare `local: datapath` and differ
			// by subdir: td2p builds td2p/ and common/, and never tdp/.
			// Walking the whole tree marks this board's package stale when the
			// other board's daemon is edited -- a warning that fires for
			// something that cannot affect the binary is how a check gets
			// ignored.
			skip := others[rec.Source.Local][subdirOf(rec)]
			if t, n := newestSource(filepath.Join(o.Root, rec.Source.Local), skip); t.After(newest) {
				newest, name, fromRecipeDir = t, n, false
			}
		}

		if newest.IsZero() || !newest.After(pkg.ModTime()) {
			continue
		}
		found = append(found, staleFinding{
			pkg:            r.file,
			recipe:         r.Name,
			source:         rel(o.Root, name),
			by:             newest.Sub(pkg.ModTime()).Round(time.Second),
			predatesDigest: fromRecipeDir,
		})
	}
	return found, nil
}

// reportStale composes the staleness check into the build: it refuses unless
// the caller asked for stale packages, and says exactly how to fix it.
//
// A check that could not run is reported and allowed through. It is a
// diagnostic, and a broken diagnostic must not be the thing that stops an
// image being built -- but it must not be silent either, or the check quietly
// stops checking and the staleness it exists to catch comes back unannounced.
func reportStale(o Options, refs []pkgRef) error {
	all, err := stalePackages(o, refs)
	if err != nil {
		fmt.Fprintf(o.Log, "    (could not check packages against their source: %v)\n", err)
		return nil
	}

	// A package too old to have recorded a digest is compared by file time
	// against its recipe directory, and file times do not survive a clone: a
	// new worktree makes every recipe newer than every package without one
	// byte having changed. So this says so and lets the build run, where a
	// content mismatch stops it. Rebuilding the package records a digest and
	// moves it onto the check that cannot false-alarm.
	var found []staleFinding
	var predating []staleFinding
	for _, f := range all {
		if f.predatesDigest {
			predating = append(predating, f)
			continue
		}
		found = append(found, f)
	}
	if len(predating) > 0 {
		fmt.Fprintf(o.Log, "    %d package(s) predate recipe digests and may be stale "+
			"-- file times only, so a fresh worktree looks like this:\n", len(predating))
		for _, f := range predating {
			fmt.Fprintf(o.Log, "      %s: %s is %s newer (make pkg PKG=%s ARCH=%s to know)\n",
				f.pkg, f.source, f.by, f.recipe, o.Arch.ID)
		}
	}
	if len(found) == 0 {
		return nil
	}

	var b strings.Builder
	verb := "refusing to build"
	if o.AllowStale {
		verb = "building anyway (--allow-stale)"
	}
	fmt.Fprintf(&b, "%d package(s) older than their source -- %s:\n", len(found), verb)
	for _, f := range found {
		if f.recipeChanged {
			fmt.Fprintf(&b, "    %s: %s has changed since the package was built\n", f.pkg, f.source)
			continue
		}
		fmt.Fprintf(&b, "    %s: %s changed %s after the package was built\n",
			f.pkg, f.source, f.by)
	}
	b.WriteString("\nThis image would ship the previous binary. Rebuild:\n")
	for _, f := range found {
		fmt.Fprintf(&b, "    make pkg PKG=%s ARCH=%s\n", f.recipe, o.Arch.ID)
	}

	if o.AllowStale {
		fmt.Fprint(o.Log, "    "+b.String())
		return nil
	}
	return errors.New(b.String() + "\nOr pass --allow-stale if that is what you meant.")
}

// siblingSubdirs maps a local source root to, for each recipe's subdir, the set
// of sibling subdirs that belong to other recipes and so are not its source.
func siblingSubdirs(root string) (map[string]map[string]map[string]bool, error) {
	paths, err := filepath.Glob(filepath.Join(root, "recipes", "*", "recipe.yml"))
	if err != nil {
		return nil, err
	}
	// local root -> the subdirs any recipe builds in.
	subdirs := map[string]map[string]bool{}
	for _, p := range paths {
		rec, err := recipe.Load(p)
		if err != nil || rec == nil || rec.Source == nil || rec.Source.Local == "" || subdirOf(rec) == "" {
			continue
		}
		if subdirs[rec.Source.Local] == nil {
			subdirs[rec.Source.Local] = map[string]bool{}
		}
		subdirs[rec.Source.Local][subdirOf(rec)] = true
	}
	out := map[string]map[string]map[string]bool{}
	for local, all := range subdirs {
		out[local] = map[string]map[string]bool{}
		for mine := range all {
			skip := map[string]bool{}
			for other := range all {
				if other != mine {
					skip[other] = true
				}
			}
			out[local][mine] = skip
		}
	}
	return out, nil
}

// subdirOf is where a recipe's build runs, or "" for one that builds at its
// source root. A recipe need not have a build block at all, so this is not
// reachable as a field.
func subdirOf(rec *recipe.Recipe) string {
	if rec == nil || rec.Build == nil {
		return ""
	}
	return rec.Build.Subdir
}

// rel is path relative to root, for messages. It falls back to the absolute
// path rather than failing: this is a diagnostic, and a long path beats none.
func rel(root, path string) string {
	if r, err := filepath.Rel(root, path); err == nil {
		return r
	}
	return path
}

// newestSource is the most recently modified source file under dir, and its
// path. Top-level directories named in skip are not this recipe's source.
func newestSource(dir string, skip map[string]bool) (time.Time, string) {
	var newest time.Time
	var which string

	_ = filepath.Walk(dir, func(p string, fi os.FileInfo, err error) error {
		if err != nil {
			return nil
		}
		if fi.IsDir() {
			if skip[rel(dir, p)] {
				return filepath.SkipDir
			}
			return nil
		}
		if isBuildOutput(p, fi) {
			return nil
		}
		if fi.ModTime().After(newest) {
			newest, which = fi.ModTime(), p
		}
		return nil
	})
	return newest, which
}

// isBuildOutput is whether a file under a source directory was produced by
// building it. Object files and libraries are named by extension; linked
// binaries are not, so they are recognised the way they differ from source --
// executable, and with no extension. Building in the tree is how these recipes
// work, and counting a build's own output as a source change would make every
// package look stale the moment it was built.
// wantsThermalService reports whether this board should run a cooling loop.
//
// It needs something to measure AND something to regulate with. Sensors alone
// are not enough, and the 7150S-52 is the board that shows why: its temperature
// sensor was found and declared before its fan controller was, and a cooling
// loop with readings but no fans exits "no fan control" on its first pass --
// the same restart storm described at the call site, reached from the other
// side. A board with sensors and no fans still reports temperature through
// `nosaic platform status`; what it does not get is a regulator, because there
// is nothing for one to drive.
//
// An I2C board states no fan controller in its map -- its cooling comes from a
// driver the kernel binds -- so the fan requirement applies only to the SMBus
// shape, and an I2C board with sensors keeps the behaviour it had.
func wantsThermalService(b *board.Board) bool {
	smb, i2c := b.PlatformHAL.SMBus, b.PlatformHAL.I2C
	hasSensors := (smb != nil && len(smb.Sensors) > 0) ||
		(i2c != nil && len(i2c.Sensors) > 0)
	hasFans := smb == nil || smb.Fans != nil
	return hasSensors && hasFans
}

func isBuildOutput(p string, fi os.FileInfo) bool {
	switch filepath.Ext(p) {
	case ".o", ".a", ".d", ".so", ".lo", ".gch":
		return true
	}
	base := filepath.Base(p)
	return !strings.Contains(base, ".") && fi.Mode().Perm()&0o111 != 0
}

// loginProfile is every login shell's /etc/profile. It sets PATH because the
// login doesn't give a non-root user /sbin: BusyBox login and dropbear both
// leave it at /bin:/usr/bin, and doas looks a command up in the caller's
// PATH, so `doas reboot` couldn't find /sbin/reboot.
const loginProfile = `# Generated by nosaic.
export PATH=/usr/sbin:/sbin:/usr/bin:/bin
export PS1='\u@\h:\w \$ '
`
