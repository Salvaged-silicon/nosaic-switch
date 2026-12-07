package virt

import (
	"errors"
	"testing"

	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

// New creates nothing -- no root or network namespace needed to check this.
// virt has no separate front-panel-vs-control-plane path, like the real
// tap-backed datapaths have, so it must refuse CPU-punt counters rather than
// report a number that was never measured.
func TestPortCPUCountersUnsupported(t *testing.T) {
	s := New(Config{Ports: 2})
	_, err := s.PortCPUCounters("swp1")
	if !errors.Is(err, switchapi.ErrUnsupported) {
		t.Fatalf("got %v, want ErrUnsupported", err)
	}
	if s.Capabilities().CPUCounters {
		t.Fatal("Capabilities().CPUCounters is true, but PortCPUCounters refuses")
	}
}
