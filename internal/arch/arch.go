// Package arch parses and validates CPU architecture definitions.
//
// One directory per architecture under arch/. The set of architectures is
// derived by scanning them, not listed anywhere central, so adding a CPU is a
// directory — the same rule board ports follow.
package arch

import (
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strings"

	"gopkg.in/yaml.v3"
)

// Status describes an architecture's role.
//
//	supported — a board targets it
//	canary    — cross-built in CI and never booted, purely so that the
//	            architecture seam fails loudly the moment something
//	            x86-specific is assumed
//	planned   — declared, not yet built
var validStatus = []string{"supported", "canary", "planned"}

var validEndian = []string{"little", "big"}

// The GOARM values the gc toolchain accepts. The optional ",softfloat" and
// ",hardfloat" suffixes are left out on purpose: 5 already means software
// floating point, and 6 and 7 mean VFP, which is the distinction that matters.
var validGoARM = []string{"5", "6", "7"}

// Arch is one CPU architecture.
type Arch struct {
	ID     string `yaml:"id"`
	Name   string `yaml:"name"`
	Triple string `yaml:"triple"`
	Endian string `yaml:"endian"`
	Bits   int    `yaml:"bits"`

	KernelArch string `yaml:"kernel_arch"`

	// GoArch is this architecture's GOARCH, for the Go tools that build
	// NOSaic's own binaries. Stated rather than derived from the id: they
	// agree for x86_64/amd64 by luck and not by rule, and a mapping that is
	// right by coincidence is one that breaks on the third architecture.
	GoArch string `yaml:"go_arch"`

	// GoARM is GOARM for a go_arch of arm, and is required there.
	//
	// ⚠ LEAVING IT UNSET DOES NOT MEAN "THE LOWEST". A cross-build with
	// GOARCH=arm and no GOARM gets GOARM=7: VFP floating point, and the
	// ARMv6K/v7 load-exclusive and barrier instructions in place of the
	// kernel's helper page. That is right for a Cortex-A9 and is an illegal
	// instruction on an ARMv5 with no FPU, where the binary builds, passes
	// under QEMU's permissive CPU, and dies on the switch. So each ARM
	// architecture says which it is.
	GoARM string `yaml:"go_arm"`

	// CtngSample is the upstream crosstool-NG sample the defconfig is seeded
	// from. Recorded so the config can be regenerated rather than being a
	// hand-tuned artifact nobody dares touch.
	CtngSample string `yaml:"ctng_sample"`

	// QEMU is the user-mode emulator for running this architecture's binaries
	// on the build host. Empty means native.
	QEMU string `yaml:"qemu"`

	// ForbiddenInsnRE matches instruction mnemonics this CPU cannot execute.
	// The toolchain test disassembles its output and fails on any match.
	//
	// Emulators are permissive: QEMU's generic PowerPC model happily runs
	// classic FPU instructions that a real e500v2 traps on. A hard-float build
	// therefore compiles, disassembles and passes an emulated run, and only
	// fails on hardware. Auditing the instruction stream is what catches it.
	ForbiddenInsnRE string `yaml:"forbidden_insn_re"`

	// InsnAuditAllowFns matches whole function names the audit excuses: code
	// shown to reach a forbidden instruction only behind a runtime check of
	// the CPU's capabilities. The arch file carries the evidence for each.
	InsnAuditAllowFns string `yaml:"insn_audit_allow_fns"`

	// MesonCPU is meson's cpu_family for this architecture, which uses its own
	// names: ppc rather than powerpc, and so on. Defaults to the arch id.
	MesonCPU string `yaml:"meson_cpu"`

	// KernelDefconfig is the in-tree defconfig this architecture starts from.
	// Each kernel architecture names its own: x86_64_defconfig, plain
	// defconfig on arm64, and a board-specific one on powerpc.
	KernelDefconfig string `yaml:"kernel_defconfig"`

	// QEMUSystem is the full-system emulator for booting this architecture,
	// with the console device and machine type it needs. Recorded here
	// because they are facts about the architecture, like every other axis
	// fact, rather than knowledge embedded in a script.
	QEMUSystem  string `yaml:"qemu_system"`
	QEMUConsole string `yaml:"qemu_console"`
	QEMUMachine string `yaml:"qemu_machine"`
	QEMUCPU     string `yaml:"qemu_cpu"`

	// KernelImage is the bootable image's path within a built kernel tree,
	// e.g. arch/x86/boot/bzImage. It differs per architecture, and getting it
	// wrong produces a package with no kernel in it.
	KernelImage string `yaml:"kernel_image"`

	// ELFMachine is the ELF header machine type built objects must carry,
	// e.g. EM_PPC. Checked after every package build: a cross-build that
	// silently used the host compiler produces a package containing objects
	// for the wrong CPU, and nothing notices until the switch does.
	ELFMachine string `yaml:"elf_machine"`

	// ABIKernelMax caps the glibc minimum-kernel version baked into binaries.
	// Exceeding it means they abort at startup on older kernels rather than
	// degrading -- which would exclude exactly the end-of-service-life boards
	// this project exists for.
	ABIKernelMax string `yaml:"abi_kernel_max"`

	Status string `yaml:"status"`
	Notes  string `yaml:"notes"`

	Path string `yaml:"-"`
}

// Native reports whether binaries run on the build host without emulation.
func (a *Arch) Native() bool { return a.QEMU == "" }

// Load reads a single arch.yml.
func Load(path string) (*Arch, error) {
	b, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	var a Arch
	dec := yaml.NewDecoder(strings.NewReader(string(b)))
	dec.KnownFields(true)
	if err := dec.Decode(&a); err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	a.Path = path
	return &a, nil
}

// LoadAll scans arch/ for architecture definitions.
func LoadAll(root string) ([]*Arch, error) {
	dir := filepath.Join(root, "arch")
	entries, err := os.ReadDir(dir)
	if err != nil {
		if os.IsNotExist(err) {
			return nil, nil
		}
		return nil, err
	}
	var out []*Arch
	for _, e := range entries {
		if !e.IsDir() {
			continue
		}
		p := filepath.Join(dir, e.Name(), "arch.yml")
		if _, err := os.Stat(p); os.IsNotExist(err) {
			continue
		}
		a, err := Load(p)
		if err != nil {
			return nil, err
		}
		out = append(out, a)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].ID < out[j].ID })
	return out, nil
}

// Validate returns every problem with this architecture definition.
func (a *Arch) Validate() []string {
	var errs []string
	bad := func(f string, v ...any) { errs = append(errs, fmt.Sprintf(f, v...)) }

	if a.ID == "" {
		bad("id is required")
	} else if dir := filepath.Base(filepath.Dir(a.Path)); dir != a.ID {
		bad("id %q does not match its directory %q", a.ID, dir)
	}

	if a.Triple == "" {
		bad("triple is required")
	} else {
		// A NOSaic toolchain carries its own vendor field, so a binary built
		// by the host compiler is a visible triple mismatch rather than
		// something that works until it quietly doesn't.
		if !strings.Contains(a.Triple, "-nosaic-") {
			bad("triple %q should carry the nosaic vendor field (<cpu>-nosaic-linux-gnu)", a.Triple)
		}
		// The triple's CPU field and the arch id have to be the same
		// architecture, and the check is deliberately not an equality.
		//
		// An id may be a port name that adds a suffix to the CPU name --
		// armhf is arm plus an ABI, and armel would be the same arm with a
		// different one. The compiler has no idea what "armhf" is; the triple
		// is arm-nosaic-linux-gnueabihf and the float ABI lives in the
		// environment field where the toolchain expects it.
		//
		// So either direction of prefix is accepted, which still catches the
		// error this exists for -- an id and a triple naming different
		// architectures, which is a toolchain built for the wrong CPU and
		// then used with a straight face.
		if a.ID != "" {
			cpu, _, _ := strings.Cut(a.Triple, "-")
			if !strings.HasPrefix(a.Triple, a.ID+"-") && !strings.HasPrefix(a.ID, cpu) {
				bad("triple %q is not for the arch id %q: its cpu field is %q",
					a.Triple, a.ID, cpu)
			}
		}
	}

	if !oneOf(a.Endian, validEndian) {
		bad("endian %q must be one of %s", a.Endian, strings.Join(validEndian, ", "))
	}
	if a.Bits != 32 && a.Bits != 64 {
		bad("bits must be 32 or 64, got %d", a.Bits)
	}
	if a.KernelArch == "" {
		bad("kernel_arch is required")
	}
	if a.GoArch == "arm" && !oneOf(a.GoARM, validGoARM) {
		bad("go_arch is arm, so go_arm is required and must be one of %s "+
			"(unset, a cross-build defaults to 7, which an ARMv5 cannot run)",
			strings.Join(validGoARM, ", "))
	}
	if a.GoArch != "arm" && a.GoARM != "" {
		bad("go_arm is only meaningful when go_arch is arm, and go_arch is %q", a.GoArch)
	}
	if a.CtngSample == "" {
		bad("ctng_sample is required — defconfigs are seeded from an upstream sample, not hand-written")
	}
	if !oneOf(a.Status, validStatus) {
		bad("status %q must be one of %s", a.Status, strings.Join(validStatus, ", "))
	}

	if a.InsnAuditAllowFns != "" {
		if a.ForbiddenInsnRE == "" {
			bad("insn_audit_allow_fns excuses functions from an audit this arch does not run (no forbidden_insn_re)")
		}
		if _, err := regexp.Compile(a.InsnAuditAllowFns); err != nil {
			bad("insn_audit_allow_fns is not a valid regexp: %v", err)
		}
	}
	if a.ForbiddenInsnRE != "" {
		if _, err := regexp.Compile(a.ForbiddenInsnRE); err != nil {
			bad("forbidden_insn_re is not a valid regexp: %v", err)
		}
	}

	return errs
}

func oneOf(v string, valid []string) bool {
	for _, s := range valid {
		if v == s {
			return true
		}
	}
	return false
}
