package main

import (
	"bytes"
	"strings"
	"testing"
	"text/tabwriter"

	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

func TestWriteFDBSortsAndLabels(t *testing.T) {
	var b bytes.Buffer
	w := tabwriter.NewWriter(&b, 0, 4, 2, ' ', 0)
	writeFDB(w, []switchapi.FDBEntry{
		{MAC: "02:dd:dd:dd:00:14", VLAN: 100, Port: "et2"},
		{MAC: "02:aa:00:00:00:01", VLAN: 200, Port: "et3", Static: true},
		{MAC: "02:bb:bb:bb:00:11", VLAN: 100, Port: "et2"},
	})
	w.Flush()
	out := b.String()
	i1 := strings.Index(out, "02:bb:bb:bb:00:11")
	i2 := strings.Index(out, "02:dd:dd:dd:00:14")
	i3 := strings.Index(out, "02:aa:00:00:00:01")
	if i1 < 0 || i2 < 0 || i3 < 0 || !(i1 < i2 && i2 < i3) {
		t.Fatalf("not sorted by VLAN then MAC:\n%s", out)
	}
	if !strings.Contains(out, "static") || !strings.Contains(out, "learned") || !strings.Contains(out, "3 addresses") {
		t.Fatalf("labels or count missing:\n%s", out)
	}
}
