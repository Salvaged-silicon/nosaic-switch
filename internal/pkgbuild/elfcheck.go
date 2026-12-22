package pkgbuild

import (
	"debug/elf"
	"fmt"
	"regexp"
	"runtime"

	"github.com/salvaged-silicon/nosaic-switch/internal/arch"
	"github.com/salvaged-silicon/nosaic-switch/internal/nospkg"
)

// verifyELF checks that every ELF object in a package was built for the target.
//
// A cross-build that silently picks up the host compiler produces a package
// that builds cleanly, installs cleanly, and contains x86 objects for a
// PowerPC switch. Nothing notices until the switch does. Since the header
// carries machine, word size and endianness, checking is nearly free — and it
// is the difference between "we set CC correctly" and "we verified the output".
//
// hostTools, when non-nil, matches the paths in a package that are programs
// for the build machine rather than the target. Those must be for the build
// machine instead: they are checked, not skipped.
func verifyELF(a *arch.Arch, entries []nospkg.Entry, hostTools *regexp.Regexp) error {
	if a.ELFMachine == "" {
		return nil
	}
	want, ok := elfMachines[a.ELFMachine]
	if !ok {
		return fmt.Errorf("arch/%s: unknown elf_machine %q", a.ID, a.ELFMachine)
	}
	wantClass := elf.ELFCLASS64
	if a.Bits == 32 {
		wantClass = elf.ELFCLASS32
	}
	wantData := elf.ELFDATA2LSB
	if a.Endian == "big" {
		wantData = elf.ELFDATA2MSB
	}

	checked := 0
	for _, e := range entries {
		if e.Src == "" || e.Dir || e.Link != "" {
			continue
		}
		f, err := elf.Open(e.Src)
		if err != nil {
			continue // not an ELF: a header, a man page, a pkg-config file
		}
		machine, class, data, typ := f.Machine, f.Class, f.Data, f.Type
		f.Close()
		checked++

		if hostTools != nil && hostTools.MatchString(e.Dst) {
			host, ok := hostMachines[runtime.GOARCH]
			if !ok {
				return fmt.Errorf("%s is a build-machine program, and this build machine (%s) is not one the check knows", e.Dst, runtime.GOARCH)
			}
			// The tree also carries objects compiled for the target on
			// purpose: modpost reads scripts/mod/empty.o to learn the
			// target's ELF layout. An object is not run, so either is
			// right; a program must be for the machine that runs it.
			if typ == elf.ET_REL && (machine == host || machine == want) {
				continue
			}
			if machine != host {
				return fmt.Errorf("%s is a build-machine program, but it is for %v and this machine is %v", e.Dst, machine, host)
			}
			continue
		}

		if machine != want {
			return fmt.Errorf("%s is for %v, but this package targets %v — "+
				"the build used the wrong compiler", e.Dst, machine, want)
		}
		if class != wantClass {
			return fmt.Errorf("%s is %v, expected %v", e.Dst, class, wantClass)
		}
		if data != wantData {
			return fmt.Errorf("%s is %v, expected %v — wrong endianness", e.Dst, data, wantData)
		}
	}
	return nil
}

// hostToolPaths is where a package of this build system carries programs
// that run on the build machine.
//
// The kernel build tree is the case. Its scripts/ (modpost, fixdep, the asn1
// and genksyms compilers) and tools/objtool are compiled for the machine
// building the kernel, because that is where an out-of-tree module is built
// against them. linux-headers is staged at build time only and is in no
// profile, so none of them reaches a switch. A cross kernel tree whose
// scripts/ were for the target would fail every module build.
func hostToolPaths(system string) *regexp.Regexp {
	if system == "kernel-headers" {
		return regexp.MustCompile(`^/?usr/lib/modules/[^/]+/build/(scripts|tools)/`)
	}
	return nil
}

// hostMachines maps a Go GOARCH to the ELF machine of programs built for it.
var hostMachines = map[string]elf.Machine{
	"amd64": elf.EM_X86_64,
	"arm64": elf.EM_AARCH64,
}

// elfMachines maps the name in arch.yml to the ELF header value. Named rather
// than numeric so an arch definition reads as documentation.
var elfMachines = map[string]elf.Machine{
	"EM_X86_64":  elf.EM_X86_64,
	"EM_386":     elf.EM_386,
	"EM_AARCH64": elf.EM_AARCH64,
	"EM_ARM":     elf.EM_ARM,
	"EM_PPC":     elf.EM_PPC,
	"EM_PPC64":   elf.EM_PPC64,
	"EM_MIPS":    elf.EM_MIPS,
}
