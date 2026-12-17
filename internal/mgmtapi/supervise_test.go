/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"net"
	"net/http"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"
)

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

func testBuilder(s Settings, tokens *TokenStore) http.Handler {
	srv := NewServer(AuthConfig{
		Tokens:    tokens,
		AllowMTLS: s.ClientCAPath != "",
		Insecure:  s.Insecure,
	})
	return srv.Handler()
}

func TestSettingsValidateFailClosed(t *testing.T) {
	if err := (Settings{Listen: "127.0.0.1:8443"}).Validate(1); err == nil {
		t.Fatal("expected error without TLS cert/key")
	}
	if err := (Settings{Listen: "127.0.0.1:8443", CertPath: "a", KeyPath: "b"}).Validate(0); err == nil {
		t.Fatal("expected error with TLS but no tokens and no client CA")
	}
	if err := (Settings{Listen: "127.0.0.1:8443", CertPath: "a", KeyPath: "b"}).Validate(1); err != nil {
		t.Fatalf("TLS + 1 token should validate: %v", err)
	}
	if err := (Settings{Listen: "127.0.0.1:8443", CertPath: "a", KeyPath: "b", ClientCAPath: "ca"}).Validate(0); err != nil {
		t.Fatalf("TLS + client CA should validate without tokens: %v", err)
	}
	if err := (Settings{Listen: "127.0.0.1:8443", Insecure: true}).Validate(0); err != nil {
		t.Fatalf("insecure lab mode should validate: %v", err)
	}
}

func TestSuperviseIdleWhenUnconfigured(t *testing.T) {
	log := &syncBuf{}
	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	go func() {
		done <- supervise(ctx, testBuilder, 10*time.Millisecond, log,
			func() (Settings, error) { return Settings{}, nil }, Listen)
	}()
	time.Sleep(45 * time.Millisecond)
	cancel()
	if err := <-done; err != nil {
		t.Fatal(err)
	}
	if log.String() != "" {
		t.Fatalf("idle supervisor logged unexpectedly:\n%s", log.String())
	}
}

func TestSuperviseSkipsUnchangedConfig(t *testing.T) {
	log := &syncBuf{}
	same := Settings{Listen: "127.0.0.1:0", Insecure: true, TokensPath: filepath.Join(t.TempDir(), "tokens")}
	calls := 0
	load := func() (Settings, error) {
		calls++
		return same, nil
	}

	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	go func() { done <- supervise(ctx, testBuilder, 10*time.Millisecond, log, load, Listen) }()

	time.Sleep(70 * time.Millisecond)
	cancel()
	if err := <-done; err != nil {
		t.Fatal(err)
	}
	if calls < 2 {
		t.Fatalf("load called %d times, want >= 2", calls)
	}
	if n := strings.Count(log.String(), "listening on"); n != 1 {
		t.Fatalf("listener started %d times for unchanged config, want 1\nlog:\n%s", n, log.String())
	}
}

func TestSuperviseRestartsOnChangeAndStopsWhenUnset(t *testing.T) {
	log := &syncBuf{}
	tokPath := filepath.Join(t.TempDir(), "tokens")

	var mu sync.Mutex
	cur := Settings{Listen: "127.0.0.1:0", Insecure: true, TokensPath: tokPath}
	var vrfs []string
	fakeListen := func(ctx context.Context, addr, vrf string) (net.Listener, error) {
		mu.Lock()
		vrfs = append(vrfs, vrf)
		mu.Unlock()
		return Listen(ctx, addr, "")
	}

	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	go func() {
		done <- supervise(ctx, testBuilder, 10*time.Millisecond, log, func() (Settings, error) {
			mu.Lock()
			defer mu.Unlock()
			return cur, nil
		}, fakeListen)
	}()

	time.Sleep(35 * time.Millisecond)
	mu.Lock()
	cur.VRF = "mgmt"
	mu.Unlock()
	time.Sleep(35 * time.Millisecond)
	mu.Lock()
	cur = Settings{}
	mu.Unlock()
	time.Sleep(35 * time.Millisecond)
	cancel()
	if err := <-done; err != nil {
		t.Fatal(err)
	}

	if n := strings.Count(log.String(), "listening on"); n != 2 {
		t.Fatalf("expected 2 listener starts across 1 change, got %d\nlog:\n%s", n, log.String())
	}
	if !strings.Contains(log.String(), "in vrf mgmt") {
		t.Fatalf("expected VRF name in log:\n%s", log.String())
	}
	if !strings.Contains(log.String(), "api_listen unset; stopping the listener") {
		t.Fatalf("expected stop log:\n%s", log.String())
	}
	mu.Lock()
	defer mu.Unlock()
	if len(vrfs) != 2 || vrfs[0] != "" || vrfs[1] != "mgmt" {
		t.Fatalf("observed listen VRFs = %v, want [\"\" \"mgmt\"]", vrfs)
	}
}

func TestSuperviseRetriesAfterTokenAdded(t *testing.T) {
	pki := newTestPKI(t)
	tokPath := filepath.Join(t.TempDir(), "tokens")
	store := NewTokenStore(tokPath)
	log := &syncBuf{}

	want := Settings{
		Listen:     "127.0.0.1:0",
		CertPath:   pki.certPath,
		KeyPath:    pki.keyPath,
		TokensPath: tokPath,
	}

	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	go func() {
		done <- supervise(ctx, testBuilder, 10*time.Millisecond, log,
			func() (Settings, error) { return want, nil }, Listen)
	}()

	// First ticks fail closed because no token or client-ca exists yet.
	time.Sleep(30 * time.Millisecond)
	if strings.Contains(log.String(), "listening on") {
		t.Fatalf("listener started without any auth configured:\n%s", log.String())
	}
	if !strings.Contains(log.String(), "no authentication configured") {
		t.Fatalf("expected fail-closed auth message in log:\n%s", log.String())
	}

	// Adding a token allows the next tick to start the TLS listener.
	if _, _, err := store.Add("bootstrap", RoleAdmin); err != nil {
		t.Fatal(err)
	}
	time.Sleep(45 * time.Millisecond)
	cancel()
	if err := <-done; err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(log.String(), "listening on") {
		t.Fatalf("listener did not start after token was added:\n%s", log.String())
	}
}

func TestListenRejectsUnknownVRF(t *testing.T) {
	l, err := Listen(context.Background(), "127.0.0.1:0", "nosaic-nonexistent-vrf0")
	if err == nil {
		l.Close()
		t.Fatal("expected error binding to non-existent VRF")
	}
	if !strings.Contains(err.Error(), "SO_BINDTODEVICE") {
		t.Fatalf("expected SO_BINDTODEVICE context in error, got: %v", err)
	}
}

// A bad configuration change (e.g. typo'd VRF or missing TLS cert) must leave
// the previously-working listener up rather than tearing it down first.
func TestSuperviseKeepsOldListenerOnInvalidChange(t *testing.T) {
	tokPath := filepath.Join(t.TempDir(), "tokens")
	log := &syncBuf{}

	var mu sync.Mutex
	var boundAddr string
	cur := Settings{Listen: "127.0.0.1:0", Insecure: true, TokensPath: tokPath}

	listenCapture := func(ctx context.Context, addr, vrf string) (net.Listener, error) {
		l, err := Listen(ctx, addr, vrf)
		if err == nil {
			mu.Lock()
			boundAddr = l.Addr().String()
			mu.Unlock()
		}
		return l, err
	}

	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	go func() {
		done <- supervise(ctx, testBuilder, 10*time.Millisecond, log, func() (Settings, error) {
			mu.Lock()
			defer mu.Unlock()
			return cur, nil
		}, listenCapture)
	}()

	// Wait for initial listener.
	deadline := time.Now().Add(time.Second)
	for {
		mu.Lock()
		addr := boundAddr
		mu.Unlock()
		if addr != "" {
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("initial listener never started")
		}
		time.Sleep(5 * time.Millisecond)
	}

	// Switch to an invalid VRF name -- listen() will fail, old listener must stay up.
	mu.Lock()
	cur.VRF = "nosaic-nonexistent-vrf0"
	addr := boundAddr
	mu.Unlock()
	time.Sleep(40 * time.Millisecond)

	resp, err := http.Get("http://" + addr + "/healthz")
	if err != nil || resp.StatusCode != http.StatusOK {
		t.Fatalf("old listener died after invalid VRF change: resp=%v err=%v\nlog:\n%s", resp, err, log.String())
	}
	resp.Body.Close()

	// Switch to TLS with missing cert files -- Validate/tlsConfig fails, old listener must stay up.
	mu.Lock()
	cur = Settings{
		Listen:     addr,
		CertPath:   "/nonexistent/server.crt",
		KeyPath:    "/nonexistent/server.key",
		TokensPath: tokPath,
	}
	mu.Unlock()
	time.Sleep(40 * time.Millisecond)

	resp, err = http.Get("http://" + addr + "/healthz")
	if err != nil || resp.StatusCode != http.StatusOK {
		t.Fatalf("old listener died after invalid TLS change: resp=%v err=%v\nlog:\n%s", resp, err, log.String())
	}
	resp.Body.Close()

	cancel()
	if err := <-done; err != nil {
		t.Fatal(err)
	}
}
