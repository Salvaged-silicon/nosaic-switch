package main

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"strings"
	"testing"
	"time"
)

// A check that fails at first, as one does just after boot, passes on a
// retry, and only the passing run's output reaches the console.
func TestAwaitHealthyRetries(t *testing.T) {
	n := 0
	var out bytes.Buffer
	err := awaitHealthy(func(w io.Writer) error {
		n++
		fmt.Fprintf(w, "run %d\n", n)
		if n < 3 {
			return errors.New("controller has not converged yet")
		}
		return nil
	}, time.Second, time.Millisecond, &out)
	if err != nil || n != 3 {
		t.Fatalf("err %v after %d runs", err, n)
	}
	if out.String() != "run 3\n" {
		t.Fatalf("console got %q", out.String())
	}
}

// One that never passes gives up with its last reason.
func TestAwaitHealthyGivesUp(t *testing.T) {
	err := awaitHealthy(func(io.Writer) error { return errors.New("no port up") },
		20*time.Millisecond, time.Millisecond, io.Discard)
	if err == nil || !strings.Contains(err.Error(), "no port up") {
		t.Fatalf("err %v", err)
	}
}
