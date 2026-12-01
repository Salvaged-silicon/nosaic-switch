package board

import (
	"path/filepath"
	"testing"
)

// Every board in the tree validates. The 7150S-52's first sb800 fan entry
// failed the SMBus address check at boot -- the transceivers service exited,
// the service set never came up and the switch sat in the rescue shell --
// while every unit test passed, because none of them loaded the real file.
func TestEveryBoardInTheTreeValidates(t *testing.T) {
	root := filepath.Join("..", "..")
	boards, err := LoadAll(root)
	if err != nil {
		t.Fatal(err)
	}
	if len(boards) == 0 {
		t.Fatal("no boards found under platform/")
	}
	for _, b := range boards {
		for _, p := range b.Validate(root) {
			t.Errorf("%s: %s", b.Path, p)
		}
	}
}
