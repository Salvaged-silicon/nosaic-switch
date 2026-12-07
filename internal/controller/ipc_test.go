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

	// 2. Apply with 1-second commit-confirm adding VLAN 200 + LAG po2, verify
	// stacking a second commit-confirm and Save() are both refused while
	// pending, then let it expire -> automatic rollback prunes BOTH VLAN 200
	// and LAG po2!
	res, err := cli.Apply(ApplyRequest{
		NetworkConf: "vlan 100\nvlan 200\nlag po2 lacp swp1,swp2\n",
		ConfirmSecs: 1,
	})
	if err != nil || res.ConfirmUntil.IsZero() {
		t.Fatalf("commit-confirm apply failed: res=%+v err=%v", res, err)
	}
	if vlans, _ := sw.VLANs(); len(vlans) != 2 {
		t.Fatalf("expected 2 VLANs during pending commit-confirm, got %+v", vlans)
	}
	if lags, _ := sw.LAGs(); len(lags) != 1 || lags[0].Name != "po2" {
		t.Fatalf("expected LAG po2 during pending commit-confirm, got %+v", lags)
	}
	if st, _ := cli.Status(); !st.ConfirmPending {
		t.Fatalf("expected ConfirmPending=true, got %+v", st)
	}
	if _, err := cli.Apply(ApplyRequest{NetworkConf: "vlan 100\n", ConfirmSecs: 5}); err == nil {
		t.Fatal("expected error stacking a second commit-confirm while one is pending")
	}
	if err := cli.Save(); err == nil {
		t.Fatal("expected Save() to be refused while a commit-confirm is pending")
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
	if lags, _ := sw.LAGs(); len(lags) != 0 {
		t.Fatalf("expected automatic rollback to prune LAG po2, got %+v", lags)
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

func TestApplyPropagatesDialErrorAndEmptyFRRPlan(t *testing.T) {
	// 1. Failed DialSwitch must fail Apply() and mark Converged=false.
	ctrl := New(Options{
		DialSwitch: func() (SwitchClient, io.Closer, error) {
			return nil, nil, os.ErrNotExist
		},
		NetOps:    &fakeNetOps{},
		ProbeNosd: func() int { return 42 },
		Log:       io.Discard,
	})
	if _, err := ctrl.Apply(context.Background(), ApplyRequest{NetworkConf: "vlan 100\n"}); err == nil {
		t.Fatal("expected Apply() to fail when DialSwitch fails")
	}
	if st := ctrl.DB.Status(); st.Converged {
		t.Fatalf("expected Converged=false when DialSwitch fails, got %+v", st)
	}

	// 2. When live ApplyFRR returns empty plan, ApplyResult.FRRPlan must be empty
	// (never a stale pre-computed plan from StateDB's cached text).
	sw := newMemSwitch()
	ctrl2 := New(Options{
		DialSwitch: func() (SwitchClient, io.Closer, error) { return sw, nil, nil },
		NetOps:     &fakeNetOps{},
		ProbeNosd:  func() int { return 42 },
		ApplyFRR:   func(string) ([]string, error) { return nil, nil },
		Log:        io.Discard,
	})
	res, err := ctrl2.Apply(context.Background(), ApplyRequest{
		FRRConf: "router bgp 65001\n bgp router-id 10.255.0.1\nexit\n",
	})
	if err != nil {
		t.Fatal(err)
	}
	if len(res.FRRPlan) != 0 {
		t.Fatalf("expected empty FRRPlan when live ApplyFRR returned nil, got %v", res.FRRPlan)
	}
}
