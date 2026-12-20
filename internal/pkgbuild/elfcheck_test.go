package pkgbuild

import (
	"encoding/binary"
	"os"
	"path/filepath"
	"runtime"
	"testing"

	"github.com/salvaged-silicon/nosaic-switch/internal/arch"
	"github.com/salvaged-silicon/nosaic-switch/internal/nospkg"
)

// elf32 writes the smallest ELF32 little-endian header debug/elf will open.
func elf32(t *testing.T, dir, name string, machine uint16) string {
	return elf32typ(t, dir, name, machine, 2)
}

func elf32typ(t *testing.T, dir, name string, machine, typ uint16) string {
	t.Helper()
	h := make([]byte, 52)
	copy(h, "\x7fELF")
	h[4], h[5], h[6] = 1, 1, 1 // ELFCLASS32, little-endian, version 1
	binary.LittleEndian.PutUint16(h[16:], typ)
	binary.LittleEndian.PutUint16(h[18:], machine)
	binary.LittleEndian.PutUint32(h[20:], 1)
	binary.LittleEndian.PutUint16(h[40:], 52)
	p := filepath.Join(dir, name)
	if err := os.WriteFile(p, h, 0o755); err != nil {
		t.Fatal(err)
	}
	return p
}

// The kernel build tree carries modpost and friends compiled for the build
// machine. They must be accepted there, and only there, and must really be
// for the build machine.
func TestKernelHeadersHostToolsAreCheckedForTheHost(t *testing.T) {
	if runtime.GOARCH != "amd64" {
		t.Skip("the host fixture is this test binary, assumed x86-64")
	}
	self, err := os.Executable()
	if err != nil {
		t.Fatal(err)
	}
	armel := &arch.Arch{ID: "armel", Bits: 32, Endian: "little", ELFMachine: "EM_ARM"}
	target := elf32(t, t.TempDir(), "target", 40)           // EM_ARM
	targetObj := elf32typ(t, t.TempDir(), "empty.o", 40, 1) // ET_REL, EM_ARM
	tools := hostToolPaths("kernel-headers")
	build := "/usr/lib/modules/6.12.105/build/"

	for _, c := range []struct {
		what  string
		dst   string
		src   string
		tools bool
		ok    bool
	}{
		{"host modpost in scripts/", build + "scripts/mod/modpost", self, true, true},
		{"host objtool in tools/", build + "tools/objtool/objtool", self, true, true},
		{"host binary outside scripts/", build + "arch/arm/include/x", self, true, false},
		{"target binary in scripts/", build + "scripts/mod/modpost", target, true, false},
		{"target object in scripts/ (empty.o)", build + "scripts/mod/empty.o", targetObj, true, true},
		{"host binary in another package", build + "scripts/mod/modpost", self, false, false},
		{"target binary in another package", "/usr/bin/x", target, false, true},
	} {
		re := tools
		if !c.tools {
			re = hostToolPaths("make")
		}
		err := verifyELF(armel, []nospkg.Entry{{Dst: c.dst, Src: c.src}}, re)
		if (err == nil) != c.ok {
			t.Errorf("%s: err = %v, want ok=%v", c.what, err, c.ok)
		}
	}
}
