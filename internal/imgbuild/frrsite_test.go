package imgbuild

import (
	"io"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/salvaged-silicon/nosaic-switch/internal/board"
)

// The identity check tells people to keep a board's real routing in
// frr.site.conf. The build has to honour that, as it does network.site.conf:
// otherwise following the advice produces an image whose FRR has no
// configuration at all, and a switch that comes up with no adjacency.
func TestBoardFRRReadsTheSiteFile(t *testing.T) {
	root := t.TempDir()
	cfg := filepath.Join(root, "platform", "b", "config")
	if err := os.MkdirAll(cfg, 0o755); err != nil {
		t.Fatal(err)
	}
	const want = "router ospf\n ospf router-id <site>\n"
	if err := os.WriteFile(filepath.Join(cfg, "frr.site.conf"), []byte(want), 0o644); err != nil {
		t.Fatal(err)
	}
	rootfs := t.TempDir()
	ok, err := writeBoardFRR(Options{Root: root, Board: &board.Board{ID: "b"}, Log: io.Discard}, rootfs)
	// Handing the file to the frr account needs root; short of that, the
	// file having been written is what is being checked.
	if err != nil && !strings.Contains(err.Error(), "ownership") {
		t.Fatal(err)
	}
	if err == nil && !ok {
		t.Fatal("frr.site.conf was present and nothing was installed")
	}
	got, rerr := os.ReadFile(filepath.Join(rootfs, "etc/frr/frr.conf"))
	if rerr != nil || string(got) != want {
		t.Fatalf("the image's frr.conf is %q (%v), want the site file", got, rerr)
	}
}
