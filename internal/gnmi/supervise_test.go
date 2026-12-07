package gnmi

import (
	"context"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/salvaged-silicon/nosaic-switch/internal/nosd/mem"
)

// syncBuf is a mutex-guarded buffer: the server goroutine that logs "server
// stopped" and the test's own tick-driven goroutine both write to the log.
type syncBuf struct {
	mu  sync.Mutex
	buf strings.Builder
}

func (b *syncBuf) Write(p []byte) (int, error) {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.buf.Write(p)
}

func (b *syncBuf) String() string {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.buf.String()
}

// A listener must not be torn down and rebuilt on a tick where nothing
// changed -- that would drop every open Subscribe stream on an interval that
// is supposed to be invisible to a client who never touched the config.
func TestSuperviseSkipsUnchangedConfig(t *testing.T) {
	sw := newTestSwitch(t, mem.DefaultCaps())
	log := &syncBuf{}

	calls := 0
	same := settings{listen: "127.0.0.1:0", insecure: true}
	load := func() (settings, error) {
		calls++
		return same, nil
	}

	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	go func() { done <- supervise(ctx, sw, 10*time.Millisecond, log, load) }()

	time.Sleep(80 * time.Millisecond) // several ticks on an unchanged config
	cancel()
	if err := <-done; err != nil {
		t.Fatal(err)
	}

	if calls < 2 {
		t.Fatalf("load was called %d times; the loop did not tick", calls)
	}
	n := strings.Count(log.String(), "listening on")
	if n != 1 {
		t.Fatalf("listener (re)started %d times for an unchanged config; want exactly 1\nlog:\n%s", n, log.String())
	}
}

// A real change -- toggling insecure, say -- must restart the listener so
// the new setting actually takes effect.
func TestSuperviseRestartsOnChange(t *testing.T) {
	sw := newTestSwitch(t, mem.DefaultCaps())
	log := &syncBuf{}

	var mu sync.Mutex
	cur := settings{listen: "127.0.0.1:0", insecure: true}
	load := func() (settings, error) {
		mu.Lock()
		defer mu.Unlock()
		return cur, nil
	}

	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	go func() { done <- supervise(ctx, sw, 10*time.Millisecond, log, load) }()

	time.Sleep(30 * time.Millisecond)
	mu.Lock()
	cur = settings{listen: "127.0.0.1:0", insecure: true, certPath: "changed"}
	mu.Unlock()
	time.Sleep(30 * time.Millisecond)
	cancel()
	if err := <-done; err != nil {
		t.Fatal(err)
	}

	if n := strings.Count(log.String(), "listening on"); n != 2 {
		t.Fatalf("listener started %d times across one config change; want 2\nlog:\n%s", n, log.String())
	}
	if !strings.Contains(log.String(), "restarting the listener") {
		t.Fatalf("no restart logged\nlog:\n%s", log.String())
	}
}

// Unsetting gnmi_listen stops a running listener rather than leaving it up
// with stale configuration.
func TestSuperviseStopsWhenUnconfigured(t *testing.T) {
	sw := newTestSwitch(t, mem.DefaultCaps())
	log := &syncBuf{}

	var mu sync.Mutex
	cur := settings{listen: "127.0.0.1:0", insecure: true}
	load := func() (settings, error) {
		mu.Lock()
		defer mu.Unlock()
		return cur, nil
	}

	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	go func() { done <- supervise(ctx, sw, 10*time.Millisecond, log, load) }()

	time.Sleep(30 * time.Millisecond)
	mu.Lock()
	cur = settings{}
	mu.Unlock()
	time.Sleep(30 * time.Millisecond)
	cancel()
	if err := <-done; err != nil {
		t.Fatal(err)
	}

	if !strings.Contains(log.String(), "gnmi_listen unset; stopping the listener") {
		t.Fatalf("no stop logged\nlog:\n%s", log.String())
	}
}

func TestCredentialsRequiresTLSOrInsecure(t *testing.T) {
	s := settings{listen: "127.0.0.1:0"}
	if _, err := s.credentials(); err == nil {
		t.Fatal("expected an error with neither TLS nor insecure configured")
	}
	s.insecure = true
	if _, err := s.credentials(); err != nil {
		t.Fatalf("insecure should need no certificate: %v", err)
	}
}
