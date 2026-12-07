/* SPDX-License-Identifier: Apache-2.0 */

package controller

import (
	"bytes"
	"context"
	"io"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"
)

func TestUnixIPCApplyConfirmAndTimeoutRollback(t *testing.T) {
	dir := t.TempDir()
	confPath := filepath.Join(dir, "network.conf")
	frrPath := filepath.Join(dir, "frr.conf")
	sockPath := filepath.Join(dir, "nosaicd.sock")

	if err := os.WriteFile(confPath, []byte("vlan 100\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(frrPath, []byte("router bgp 65001\n bgp router-id 10.255.0.1\nexit\n"), 0o644); err != nil {
		t.Fatal(err)
	}

	sw := newMemSwitch()
	var frrMu sync.Mutex
	var frrApplied []string
	var frrSaved string

	var log bytes.Buffer
	ctrl := New(Options{
		ConfigPath:    confPath,
		FRRConfigPath: frrPath,
		DialSwitch:    func() (SwitchClient, io.Closer, error) { return sw, nil, nil },
		NetOps:        &fakeNetOps{},
		ProbeNosd:     func() int { return 42 },
		ApplyFRR: func(target string) ([]string, error) {
			frrMu.Lock()
			defer frrMu.Unlock()
			frrApplied = append(frrApplied, target)
			return []string{"applied"}, nil
		},
		SaveFRR: func(dst string) error {
			frrMu.Lock()
			defer frrMu.Unlock()
			frrSaved = dst
			return nil
		},
		Log: &log,
	})
	if err := ctrl.LoadFromDisk(); err != nil {
		t.Fatal(err)
	}
	if err := ctrl.ReconcileOnce(context.Background()); err != nil {
		t.Fatal(err)
	}

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	srvDone := make(chan error, 1)
	go func() { srvDone <- ctrl.ServeUnix(ctx, sockPath) }()

	// Wait for socket to appear.
	cli := Dial(sockPath)
	deadline := time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		if _, err := cli.Status(); err == nil {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}

	// 1. Dry-run apply must not mutate Running state or switch VLANs.
	dry, err := cli.Apply(ApplyRequest{
		NetworkConf: "vlan 100\nvlan 200\n",
		FRRConf:     "router bgp 65001\n bgp router-id 10.255.0.1\n neighbor 10.255.0.2 remote-as 65002\nexit\n",
		DryRun:      true,
	})
	if err != nil {
		t.Fatalf("dry-run apply failed: %v", err)
	}
	if len(dry.FRRPlan) == 0 {
		t.Fatalf("expected non-empty FRR plan on dry-run")
	}
	if vlans, _ := sw.VLANs(); len(vlans) != 1 {
		t.Fatalf("dry-run mutated switch VLANs: %+v", vlans)
	}

	// 2. Apply with 1-second commit-confirm and let it expire -> automatic rollback!
	res, err := cli.Apply(ApplyRequest{
		NetworkConf: "vlan 100\nvlan 200\n",
		ConfirmSecs: 1,
	})
	if err != nil || res.ConfirmUntil.IsZero() {
		t.Fatalf("commit-confirm apply failed: res=%+v err=%v", res, err)
	}
	if vlans, _ := sw.VLANs(); len(vlans) != 2 {
		t.Fatalf("expected 2 VLANs during pending commit-confirm, got %+v", vlans)
	}
	if st, _ := cli.Status(); !st.ConfirmPending {
		t.Fatalf("expected ConfirmPending=true, got %+v", st)
	}

	// Wait for automatic rollback after 1s timeout.
	deadline = time.Now().Add(3 * time.Second)
	for time.Now().Before(deadline) {
		if st, err := cli.Status(); err == nil && !st.ConfirmPending {
			break
		}
		time.Sleep(50 * time.Millisecond)
	}
	if vlans, _ := sw.VLANs(); len(vlans) != 1 || vlans[0].VID != 100 {
		t.Fatalf("expected automatic rollback to vlan 100 only, got %+v", vlans)
	}

	// 3. Apply with commit-confirm, confirm it, then save -> persists to disk!
	if _, err := cli.Apply(ApplyRequest{
		NetworkConf: "vlan 100\nvlan 300\n",
		FRRConf:     "router bgp 65001\n bgp router-id 10.255.0.1\n neighbor 10.255.0.2 remote-as 65002\nexit\n",
		ConfirmSecs: 10,
	}); err != nil {
		t.Fatalf("apply 2 failed: %v", err)
	}
	if err := cli.Confirm(); err != nil {
		t.Fatalf("confirm failed: %v", err)
	}
	if st, _ := cli.Status(); st.ConfirmPending {
		t.Fatalf("expected ConfirmPending=false after Confirm()")
	}
	if err := cli.Save(); err != nil {
		t.Fatalf("save failed: %v", err)
	}
	savedBytes, err := os.ReadFile(confPath)
	if err != nil || !strings.Contains(string(savedBytes), "vlan 300") {
		t.Fatalf("expected saved network.conf to contain vlan 300, got %q (err=%v)", string(savedBytes), err)
	}
	frrMu.Lock()
	gotFRRSaved := frrSaved
	frrMu.Unlock()
	if gotFRRSaved != frrPath {
		t.Fatalf("expected SaveFRR called with %q, got %q", frrPath, gotFRRSaved)
	}

	cancel()
	<-srvDone
}
