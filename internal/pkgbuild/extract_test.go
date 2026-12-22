package pkgbuild

import (
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strings"
	"testing"

	"github.com/salvaged-silicon/nosaic-switch/internal/recipe"
)

// source.extract unpacks only the named directories under the archive's top
// directory: not a same-named directory deeper down, not a file that shares
// the prefix.
func TestExtractOnlyNamedDirectories(t *testing.T) {
	d := t.TempDir()
	for f, body := range map[string]string{
		"top/keep/sub/f": "1", "top/drop/g": "2", "top/x/keep/h": "3", "top/keep.txt": "4",
	} {
		p := filepath.Join(d, "in", f)
		if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(p, []byte(body), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	tgz := filepath.Join(d, "a.tar.gz")
	if out, err := exec.Command("tar", "-czf", tgz, "-C", filepath.Join(d, "in"), "top").CombinedOutput(); err != nil {
		t.Fatalf("tar: %v %s", err, out)
	}
	o := Options{Log: io.Discard, Recipe: &recipe.Recipe{Source: &recipe.Source{Extract: []string{"keep/"}}}}
	src, err := extract(o, tgz, filepath.Join(d, "work"))
	if err != nil {
		t.Fatal(err)
	}
	var got []string
	filepath.Walk(src, func(p string, fi os.FileInfo, err error) error {
		if err == nil && !fi.IsDir() {
			r, _ := filepath.Rel(src, p)
			got = append(got, r)
		}
		return nil
	})
	sort.Strings(got)
	if strings.Join(got, ",") != "keep/sub/f" {
		t.Fatalf("extracted %v, want only keep/sub/f", got)
	}
}
