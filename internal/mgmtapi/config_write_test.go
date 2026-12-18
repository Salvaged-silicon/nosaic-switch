/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"io"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"connectrpc.com/connect"

	"github.com/salvaged-silicon/nosaic-switch/internal/config"
	"github.com/salvaged-silicon/nosaic-switch/internal/controller"
	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1"
	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1/mgmtv1connect"
	"github.com/salvaged-silicon/nosaic-switch/internal/nosd/mem"
)

type noopNetOps struct{}

func (noopNetOps) EnsureLoopbackUp() error                     { return nil }
func (noopNetOps) EnsureVRF(string, int) error                 { return nil }
func (noopNetOps) EnsureBridge(string, string) error           { return nil }
func (noopNetOps) EnsureDummy(string, string) error            { return nil }
func (noopNetOps) EnslaveAndUp(string, string) error           { return nil }
func (noopNetOps) ConfigureIface(controller.IfaceConfig) error { return nil }
func (noopNetOps) EnsureRoute(controller.RouteConfig) error    { return nil }

func startTestController(t *testing.T, netPath, frrPath string) (*controller.Controller, *controller.Client) {
	t.Helper()
	sock := filepath.Join(t.TempDir(), "nosaicd.sock")
	sw := mem.New(mem.Config{Ports: 4, Caps: mem.DefaultCaps()})

	var liveFRR string
	if raw, err := os.ReadFile(frrPath); err == nil {
		liveFRR = string(raw)
	}

	ctrl := controller.New(controller.Options{
		ConfigPath:    netPath,
		FRRConfigPath: frrPath,
		ControlSocket: sock,
		DialSwitch: func() (controller.SwitchClient, io.Closer, error) {
			return sw, nil, nil
		},
		NetOps:    noopNetOps{},
		ProbeNosd: func() int { return 100 },
		ReadFRR: func() (string, error) {
			return liveFRR, nil
		},
		ApplyFRR: func(target string) ([]string, error) {
			liveFRR = target
			return []string{"router bgp 65002"}, nil
		},
		SaveFRR: func(dst string) error {
			return os.WriteFile(dst, []byte(liveFRR), 0o644)
		},
		SetSetting: func(string, *string) error { return nil },
		Log:        io.Discard,
	})
	if err := ctrl.LoadFromDisk(); err != nil {
		t.Fatalf("LoadFromDisk: %v", err)
	}

	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	go func() { done <- ctrl.ServeUnix(ctx, sock) }()
	t.Cleanup(func() {
		cancel()
		<-done
	})

	cli := controller.Dial(sock)
	deadline := time.Now().Add(3 * time.Second)
	for {
		if _, err := cli.Status(); err == nil {
			return ctrl, cli
		}
		if time.Now().After(deadline) {
			t.Fatal("controller unix socket did not start")
		}
		time.Sleep(10 * time.Millisecond)
	}
}

func withBearer[T any](msg *T, token string) *connect.Request[T] {
	req := connect.NewRequest(msg)
	req.Header().Set("Authorization", "Bearer "+token)
	return req
}

func TestConfigServiceTransactionalWritesAndRoles(t *testing.T) {
	dir := t.TempDir()
	imgDir := filepath.Join(dir, "etc")
	siteDir := filepath.Join(dir, "site")
	secretsDir := filepath.Join(dir, "secrets")
	if err := os.MkdirAll(imgDir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(siteDir, 0o755); err != nil {
		t.Fatal(err)
	}
	imgConf := filepath.Join(imgDir, "defaults.conf")
	if err := os.WriteFile(imgConf, []byte("foo=image-default\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	netPath := filepath.Join(siteDir, "network.conf")
	frrPath := filepath.Join(siteDir, "frr.conf")
	if err := os.WriteFile(netPath, []byte("vlan 10\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(frrPath, []byte("router bgp 65001\n"), 0o644); err != nil {
		t.Fatal(err)
	}

	_, ctl := startTestController(t, netPath, frrPath)

	tokStore := NewTokenStore(filepath.Join(secretsDir, "tokens"))
	adminTok, _, err := tokStore.Add("ops", RoleAdmin)
	if err != nil {
		t.Fatal(err)
	}
	viewerTok, _, err := tokStore.Add("mon", RoleViewer)
	if err != nil {
		t.Fatal(err)
	}

	srv := NewServer(AuthConfig{Tokens: tokStore})
	RegisterPhase1(srv, Phase1Deps{
		System: SystemDeps{Switch: mem.New(mem.Config{Ports: 2, Caps: mem.DefaultCaps()})},
		Config: ConfigDeps{
			LoadConfig: func() (*config.Config, error) { return config.LoadFrom(imgDir, siteDir) },
			SetSetting: func(name string, value *string) error { return config.SetIn(siteDir, name, value) },
			Controller: ctl,
			Log:        io.Discard,
		},
	})
	ts := httptest.NewServer(srv.Handler())
	defer ts.Close()

	client := mgmtv1connect.NewConfigServiceClient(ts.Client(), ts.URL)
	ctx := context.Background()

	// 1. Viewer role is rejected on all 6 write RPCs.
	if _, err := client.SetSetting(ctx, withBearer(&mgmtv1.SetSettingRequest{Name: "foo", Value: "bar"}, viewerTok)); connect.CodeOf(err) != connect.CodePermissionDenied {
		t.Fatalf("viewer SetSetting code = %v, want PermissionDenied", connect.CodeOf(err))
	}
	if _, err := client.UnsetSetting(ctx, withBearer(&mgmtv1.UnsetSettingRequest{Name: "foo"}, viewerTok)); connect.CodeOf(err) != connect.CodePermissionDenied {
		t.Fatalf("viewer UnsetSetting code = %v, want PermissionDenied", connect.CodeOf(err))
	}
	if _, err := client.ApplyConfig(ctx, withBearer(&mgmtv1.ApplyConfigRequest{NetworkConf: "vlan 20\n"}, viewerTok)); connect.CodeOf(err) != connect.CodePermissionDenied {
		t.Fatalf("viewer ApplyConfig code = %v, want PermissionDenied", connect.CodeOf(err))
	}
	if _, err := client.ConfirmConfig(ctx, withBearer(&mgmtv1.ConfirmConfigRequest{}, viewerTok)); connect.CodeOf(err) != connect.CodePermissionDenied {
		t.Fatalf("viewer ConfirmConfig code = %v, want PermissionDenied", connect.CodeOf(err))
	}
	if _, err := client.RollbackConfig(ctx, withBearer(&mgmtv1.RollbackConfigRequest{}, viewerTok)); connect.CodeOf(err) != connect.CodePermissionDenied {
		t.Fatalf("viewer RollbackConfig code = %v, want PermissionDenied", connect.CodeOf(err))
	}
	if _, err := client.SaveConfig(ctx, withBearer(&mgmtv1.SaveConfigRequest{}, viewerTok)); connect.CodeOf(err) != connect.CodePermissionDenied {
		t.Fatalf("viewer SaveConfig code = %v, want PermissionDenied", connect.CodeOf(err))
	}

	// 2. Dry-run apply computes warnings/FRR plan without mutating Running,
	// and rejects non-zero confirm_secs.
	if _, err := client.ApplyConfig(ctx, withBearer(&mgmtv1.ApplyConfigRequest{
		NetworkConf: "vlan 10\nvlan 20\n",
		DryRun:      true,
		ConfirmSecs: 30,
	}, adminTok)); connect.CodeOf(err) != connect.CodeInvalidArgument {
		t.Fatalf("dry_run with confirm_secs code = %v, want InvalidArgument", connect.CodeOf(err))
	}
	dry, err := client.ApplyConfig(ctx, withBearer(&mgmtv1.ApplyConfigRequest{
		NetworkConf: "vlan 10\nvlan 20\n",
		FrrConf:     "router bgp 65002\n",
		DryRun:      true,
	}, adminTok))
	if err != nil {
		t.Fatalf("ApplyConfig dry_run: %v", err)
	}
	if len(dry.Msg.GetFrrPlan()) == 0 {
		t.Fatalf("expected non-empty frr_plan on dry_run")
	}
	runResp, err := client.GetRunningConfig(ctx, withBearer(&mgmtv1.GetRunningConfigRequest{}, viewerTok))
	if err != nil || runResp.Msg.GetNetworkConf() != "vlan 10\n" {
		t.Fatalf("dry_run mutated Running: %+v err=%v", runResp.Msg, err)
	}

	// 3. Apply with short confirm_secs auto-rolls back when unconfirmed.
	app1, err := client.ApplyConfig(ctx, withBearer(&mgmtv1.ApplyConfigRequest{
		NetworkConf: "vlan 10\nvlan 99\n",
		ConfirmSecs: 1,
	}, adminTok))
	if err != nil {
		t.Fatalf("ApplyConfig confirm_secs=1: %v", err)
	}
	if app1.Msg.GetConfirmUntil() == nil {
		t.Fatal("expected confirm_until timestamp when confirm_secs > 0")
	}
	// Saving while commit-confirm is pending must fail with FailedPrecondition.
	if _, err := client.SaveConfig(ctx, withBearer(&mgmtv1.SaveConfigRequest{}, adminTok)); connect.CodeOf(err) != connect.CodeFailedPrecondition {
		t.Fatalf("SaveConfig while confirm pending: code = %v, want FailedPrecondition", connect.CodeOf(err))
	}
	// Wait for auto-rollback timer to fire.
	deadline := time.Now().Add(3 * time.Second)
	for {
		r, err := client.GetRunningConfig(ctx, withBearer(&mgmtv1.GetRunningConfigRequest{}, viewerTok))
		if err == nil && r.Msg.GetNetworkConf() == "vlan 10\n" {
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("auto-rollback did not restore Running config; got %q", r.Msg.GetNetworkConf())
		}
		time.Sleep(50 * time.Millisecond)
	}

	// 4. ConfirmConfig when none is pending returns FailedPrecondition.
	if _, err := client.ConfirmConfig(ctx, withBearer(&mgmtv1.ConfirmConfigRequest{}, adminTok)); connect.CodeOf(err) != connect.CodeFailedPrecondition {
		t.Fatalf("ConfirmConfig with none pending: code = %v, want FailedPrecondition", connect.CodeOf(err))
	}

	// 5. Explicit RollbackConfig reverts an uncommitted apply.
	if _, err := client.ApplyConfig(ctx, withBearer(&mgmtv1.ApplyConfigRequest{
		NetworkConf: "vlan 10\nvlan 30\n",
	}, adminTok)); err != nil {
		t.Fatalf("ApplyConfig vlan 30: %v", err)
	}
	if _, err := client.RollbackConfig(ctx, withBearer(&mgmtv1.RollbackConfigRequest{}, adminTok)); err != nil {
		t.Fatalf("RollbackConfig: %v", err)
	}
	runResp, err = client.GetRunningConfig(ctx, withBearer(&mgmtv1.GetRunningConfigRequest{}, viewerTok))
	if err != nil || runResp.Msg.GetNetworkConf() != "vlan 10\n" {
		t.Fatalf("RollbackConfig did not restore vlan 10: %q err=%v", runResp.Msg.GetNetworkConf(), err)
	}

	// 6. Apply + Confirm + Save persists network.conf and frr.conf cleanly.
	if _, err := client.ApplyConfig(ctx, withBearer(&mgmtv1.ApplyConfigRequest{
		NetworkConf: "vlan 10\nvlan 40\n",
		FrrConf:     "router bgp 65002\n",
		ConfirmSecs: 60,
	}, adminTok)); err != nil {
		t.Fatalf("ApplyConfig confirm_secs=60: %v", err)
	}
	if _, err := client.ConfirmConfig(ctx, withBearer(&mgmtv1.ConfirmConfigRequest{}, adminTok)); err != nil {
		t.Fatalf("ConfirmConfig: %v", err)
	}
	if _, err := client.SaveConfig(ctx, withBearer(&mgmtv1.SaveConfigRequest{}, adminTok)); err != nil {
		t.Fatalf("SaveConfig: %v", err)
	}
	savedNet, err := os.ReadFile(netPath)
	if err != nil || string(savedNet) != "vlan 10\nvlan 40\n" {
		t.Fatalf("saved network.conf = %q err=%v", string(savedNet), err)
	}
	diffResp, err := client.GetConfigDiff(ctx, withBearer(&mgmtv1.GetConfigDiffRequest{}, viewerTok))
	if err != nil || diffResp.Msg.GetHasChanges() {
		t.Fatalf("expected clean diff after SaveConfig: %+v err=%v", diffResp.Msg, err)
	}

	// 7. SetSetting / UnsetSetting write only to siteDir/local.conf, never
	// touching imgDir, and never expose API token secrets.
	if _, err := client.SetSetting(ctx, withBearer(&mgmtv1.SetSettingRequest{Name: "bad=name", Value: "x"}, adminTok)); connect.CodeOf(err) != connect.CodeInvalidArgument {
		t.Fatalf("bad setting name code = %v, want InvalidArgument", connect.CodeOf(err))
	}
	if _, err := client.SetSetting(ctx, withBearer(&mgmtv1.SetSettingRequest{Name: "#comment", Value: "x"}, adminTok)); connect.CodeOf(err) != connect.CodeInvalidArgument {
		t.Fatalf("'#' setting name code = %v, want InvalidArgument", connect.CodeOf(err))
	}
	if _, err := client.SetSetting(ctx, withBearer(&mgmtv1.SetSettingRequest{Name: "#", Value: "x"}, adminTok)); connect.CodeOf(err) != connect.CodeInvalidArgument {
		t.Fatalf("bare '#' setting name code = %v, want InvalidArgument", connect.CodeOf(err))
	}
	if _, err := client.SetSetting(ctx, withBearer(&mgmtv1.SetSettingRequest{Name: "foo", Value: "a\nb"}, adminTok)); connect.CodeOf(err) != connect.CodeInvalidArgument {
		t.Fatalf("newline value code = %v, want InvalidArgument", connect.CodeOf(err))
	}
	if _, err := client.SetSetting(ctx, withBearer(&mgmtv1.SetSettingRequest{Name: "foo", Value: "site-override"}, adminTok)); err != nil {
		t.Fatalf("SetSetting: %v", err)
	}
	gotSet, err := client.GetSetting(ctx, withBearer(&mgmtv1.GetSettingRequest{Name: "foo"}, viewerTok))
	if err != nil || gotSet.Msg.GetSetting().GetValue() != "site-override" || !gotSet.Msg.GetSetting().GetSite() {
		t.Fatalf("GetSetting(foo) after Set = (%+v, %v)", gotSet.Msg.GetSetting(), err)
	}
	imgBytes, _ := os.ReadFile(imgConf)
	if string(imgBytes) != "foo=image-default\n" {
		t.Fatalf("image defaults were modified: %q", string(imgBytes))
	}
	if _, err := client.UnsetSetting(ctx, withBearer(&mgmtv1.UnsetSettingRequest{Name: "foo"}, adminTok)); err != nil {
		t.Fatalf("UnsetSetting: %v", err)
	}
	gotSet, err = client.GetSetting(ctx, withBearer(&mgmtv1.GetSettingRequest{Name: "foo"}, viewerTok))
	if err != nil || gotSet.Msg.GetSetting().GetValue() != "image-default" || gotSet.Msg.GetSetting().GetSite() {
		t.Fatalf("GetSetting(foo) after Unset = (%+v, %v)", gotSet.Msg.GetSetting(), err)
	}

	// Secrets must never leak into ListSettings / GetRunningConfig / GetStartupConfig.
	allSettings, err := client.ListSettings(ctx, withBearer(&mgmtv1.ListSettingsRequest{}, viewerTok))
	if err != nil {
		t.Fatal(err)
	}
	for _, s := range allSettings.Msg.GetSettings() {
		if strings.Contains(s.GetValue(), adminTok) || strings.Contains(s.GetValue(), viewerTok) {
			t.Fatal("API token leaked into ListSettings")
		}
	}

	// 8. A read-only ConfigBundleReader (not implementing ConfigMutator)
	// returns CodeUnimplemented on transactional write RPCs.
	roSrv := NewServer(AuthConfig{Insecure: true})
	RegisterPhase1(roSrv, Phase1Deps{
		System: SystemDeps{Switch: mem.New(mem.Config{Ports: 2, Caps: mem.DefaultCaps()})},
		Config: ConfigDeps{Controller: fakeBundleReader{}, Log: io.Discard},
	})
	roTS := httptest.NewServer(roSrv.Handler())
	defer roTS.Close()
	roClient := mgmtv1connect.NewConfigServiceClient(roTS.Client(), roTS.URL)
	if _, err := roClient.SaveConfig(ctx, connect.NewRequest(&mgmtv1.SaveConfigRequest{})); connect.CodeOf(err) != connect.CodeUnimplemented {
		t.Fatalf("read-only controller SaveConfig code = %v, want Unimplemented", connect.CodeOf(err))
	}
}
