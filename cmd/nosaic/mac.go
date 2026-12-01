package main

import (
	"errors"
	"fmt"
	"sort"
	"strconv"
	"text/tabwriter"

	nosdclient "github.com/salvaged-silicon/nosaic-switch/internal/nosd/client"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

// macCmd sets the MAC aging time, the way the configuration line does:
//
//	nosaic mac aging <seconds>
//
// 0 is never; 10 to 1000000 otherwise; 300, 802.1D's default, until set.
func macCmd(c *nosdclient.Client, args []string) error {
	if len(args) != 2 || args[0] != "aging" {
		return fmt.Errorf("usage: nosaic mac aging <seconds>")
	}
	n, err := strconv.Atoi(args[1])
	if err != nil {
		return fmt.Errorf("mac aging %q is not a number", args[1])
	}
	return c.SetMACAging(n)
}

func showMAC(c *nosdclient.Client, w *tabwriter.Writer) error {
	s, err := c.MACAging()
	if err != nil {
		return err
	}
	if s == 0 {
		fmt.Fprintln(w, "aging\tnever")
	} else {
		fmt.Fprintf(w, "aging\t%d s\n", s)
	}
	// The table, where the datapath serves it (Capabilities.L2Learning).
	if !c.Capabilities().L2Learning {
		return nil
	}
	f, err := c.FDB()
	if err != nil {
		if errors.Is(err, switchapi.ErrUnsupported) {
			return nil
		}
		return err
	}
	writeFDB(w, f)
	return nil
}

// writeFDB lists the MAC table by VLAN, then address.
func writeFDB(w *tabwriter.Writer, f []switchapi.FDBEntry) {
	sort.Slice(f, func(i, j int) bool {
		if f[i].VLAN != f[j].VLAN {
			return f[i].VLAN < f[j].VLAN
		}
		return f[i].MAC < f[j].MAC
	})
	fmt.Fprintf(w, "\nVLAN\tMAC\tPORT\tTYPE\n")
	for _, e := range f {
		t := "learned"
		if e.Static {
			t = "static"
		}
		fmt.Fprintf(w, "%d\t%s\t%s\t%s\n", e.VLAN, e.MAC, e.Port, t)
	}
	fmt.Fprintf(w, "%d addresses\n", len(f))
}
