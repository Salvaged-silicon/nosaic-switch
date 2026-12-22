/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"net"
	"net/http"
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
	nosdclient "github.com/salvaged-silicon/nosaic-switch/internal/nosd/client"
	"github.com/salvaged-silicon/nosaic-switch/internal/nosd/mem"
	nosdserver "github.com/salvaged-silicon/nosaic-switch/internal/nosd/server"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

type fakeBundleReader struct {
	running controller.ConfigBundle
	startup controller.ConfigBundle
	err     error
}

func (f fakeBundleReader) Running() (controller.ConfigBundle, error) {
	if f.err != nil {
		return controller.ConfigBundle{}, f.err
	}
	return f.running, nil
}

func (f fakeBundleReader) Startup() (controller.ConfigBundle, error) {
	if f.err != nil {
		return controller.ConfigBundle{}, f.err
	}
	return f.startup, nil
}

func newTestPhase1Server(t *testing.T, sw switchapi.Switch, deps Phase1Deps) *httptest.Server {
	t.Helper()
	deps.System.Switch = sw
	srv := NewServer(AuthConfig{Insecure: true})
	RegisterPhase1(srv, deps)
	ts := httptest.NewServer(srv.Handler())
	t.Cleanup(ts.Close)
	return ts
}

func TestSystemServiceGetSystemInfo(t *testing.T) {
	sw := mem.New(mem.Config{Ports: 4, Caps: mem.DefaultCaps()})
	now := time.Now().UTC().Truncate(time.Second)

	ts := newTestPhase1Server(t, sw, Phase1Deps{
		System: SystemDeps{
			Version:   "0.9.0",
			Commit:    "abc1234",
			BoardID:   func() string { return "arista-7050sx2-72q" },
			Hostname:  func() string { return "leaf-01" },
			RAMBooted: func() bool { return false },
			ControllerStatus: func() (controller.Status, error) {
				return controller.Status{
					Converged:   true,
					LastApplied: now,
					LastNosdPID: 4242,
					Reconciles:  3,
					Revision:    7,
				}, nil
			},
		},
	})

	client := mgmtv1connect.NewSystemServiceClient(ts.Client(), ts.URL)
	resp, err := client.GetSystemInfo(context.Background(), connect.NewRequest(&mgmtv1.GetSystemInfoRequest{}))
	if err != nil {
		t.Fatalf("GetSystemInfo: %v", err)
	}
	got := resp.Msg
	if got.GetVersion() != "0.9.0" || got.GetCommit() != "abc1234" || got.GetBoardId() != "arista-7050sx2-72q" || got.GetHostname() != "leaf-01" {
		t.Fatalf("unexpected identity: %+v", got)
	}
	if got.GetCapabilities().GetDriver() != "mem" || got.GetCapabilities().GetContract() != switchapi.Version {
		t.Fatalf("unexpected capabilities: %+v", got.GetCapabilities())
	}
	if !got.GetController().GetRunning() || !got.GetController().GetConverged() || got.GetController().GetLastNosdPid() != 4242 {
		t.Fatalf("unexpected controller status: %+v", got.GetController())
	}
	if !got.GetController().GetLastApplied().AsTime().Equal(now) {
		t.Fatalf("last_applied = %v, want %v", got.GetController().GetLastApplied().AsTime(), now)
	}
}

func TestSystemServiceControllerDownIsNonFatal(t *testing.T) {
	sw := mem.New(mem.Config{Ports: 2, Caps: mem.DefaultCaps()})
	ts := newTestPhase1Server(t, sw, Phase1Deps{
		System: SystemDeps{
			ControllerStatus: func() (controller.Status, error) {
				return controller.Status{}, errors.New("socket missing")
			},
		},
	})

	client := mgmtv1connect.NewSystemServiceClient(ts.Client(), ts.URL)
	resp, err := client.GetSystemInfo(context.Background(), connect.NewRequest(&mgmtv1.GetSystemInfoRequest{}))
	if err != nil {
		t.Fatalf("GetSystemInfo failed when controller was down: %v", err)
	}
	if resp.Msg.GetController().GetRunning() {
		t.Fatal("expected controller.running=false when status probe fails")
	}
}

func TestPortServiceReadAndCapabilities(t *testing.T) {
	caps := mem.DefaultCaps()
	caps.CPUCounters = false
	sw := mem.New(mem.Config{Ports: 3, Caps: caps})
	if err := sw.SetPortAdmin("swp1", true); err != nil {
		t.Fatal(err)
	}
	if err := sw.SetPortMTU("swp1", 9000); err != nil {
		t.Fatal(err)
	}

	ts := newTestPhase1Server(t, sw, Phase1Deps{})
	client := mgmtv1connect.NewPortServiceClient(ts.Client(), ts.URL)

	list, err := client.ListPorts(context.Background(), connect.NewRequest(&mgmtv1.ListPortsRequest{}))
	if err != nil {
		t.Fatalf("ListPorts: %v", err)
	}
	if len(list.Msg.GetPorts()) != 3 {
		t.Fatalf("ListPorts returned %d ports, want 3", len(list.Msg.GetPorts()))
	}

	one, err := client.GetPort(context.Background(), connect.NewRequest(&mgmtv1.GetPortRequest{Name: "swp1"}))
	if err != nil {
		t.Fatalf("GetPort(swp1): %v", err)
	}
	if !one.Msg.GetPort().GetAdminUp() || one.Msg.GetPort().GetMtu() != 9000 {
		t.Fatalf("unexpected swp1 status: %+v", one.Msg.GetPort())
	}

	if _, err := client.GetPort(context.Background(), connect.NewRequest(&mgmtv1.GetPortRequest{})); connect.CodeOf(err) != connect.CodeInvalidArgument {
		t.Fatalf("empty GetPort code = %v, want InvalidArgument", connect.CodeOf(err))
	}
	if _, err := client.GetPort(context.Background(), connect.NewRequest(&mgmtv1.GetPortRequest{Name: "swp99"})); connect.CodeOf(err) != connect.CodeNotFound {
		t.Fatalf("unknown GetPort code = %v, want NotFound", connect.CodeOf(err))
	}

	ctrs, err := client.GetPortCounters(context.Background(), connect.NewRequest(&mgmtv1.GetPortCountersRequest{}))
	if err != nil {
		t.Fatalf("GetPortCounters: %v", err)
	}
	if len(ctrs.Msg.GetPorts()) != 3 {
		t.Fatalf("GetPortCounters returned %d entries, want 3", len(ctrs.Msg.GetPorts()))
	}

	// CPUCounters=false must surface honestly as CodeUnimplemented.
	if _, err := client.GetPortCPUCounters(context.Background(), connect.NewRequest(&mgmtv1.GetPortCPUCountersRequest{Name: "swp1"})); connect.CodeOf(err) != connect.CodeUnimplemented {
		t.Fatalf("GetPortCPUCounters when unsupported: code = %v, want Unimplemented", connect.CodeOf(err))
	}
}

func TestConfigServiceReadAndDiff(t *testing.T) {
	imgDir := t.TempDir()
	siteDir := t.TempDir()
	if err := os.WriteFile(filepath.Join(imgDir, "base.conf"), []byte("foo=img\nbar=1\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(siteDir, "local.conf"), []byte("foo=site\napi_listen=0.0.0.0:8443\n"), 0o644); err != nil {
		t.Fatal(err)
	}

	bundles := fakeBundleReader{
		startup: controller.ConfigBundle{
			NetworkConf: "vlan 10\nvlan 20\n",
			FRRConf:     "router bgp 65001\n",
		},
		running: controller.ConfigBundle{
			NetworkConf: "vlan 10\nvlan 30\n",
			FRRConf:     "router bgp 65001\n",
		},
	}

	ts := newTestPhase1Server(t, mem.New(mem.Config{Ports: 2, Caps: mem.DefaultCaps()}), Phase1Deps{
		Config: ConfigDeps{
			LoadConfig: func() (*config.Config, error) { return config.LoadFrom(imgDir, siteDir) },
			Controller: bundles,
		},
	})
	client := mgmtv1connect.NewConfigServiceClient(ts.Client(), ts.URL)

	all, err := client.ListSettings(context.Background(), connect.NewRequest(&mgmtv1.ListSettingsRequest{}))
	if err != nil || len(all.Msg.GetSettings()) != 3 {
		t.Fatalf("ListSettings() = (%d, %v), want 3", len(all.Msg.GetSettings()), err)
	}

	filtered, err := client.ListSettings(context.Background(), connect.NewRequest(&mgmtv1.ListSettingsRequest{Pattern: "api_*"}))
	if err != nil || len(filtered.Msg.GetSettings()) != 1 || filtered.Msg.GetSettings()[0].GetName() != "api_listen" {
		t.Fatalf("ListSettings(api_*) = (%+v, %v)", filtered.Msg.GetSettings(), err)
	}

	if _, err := client.ListSettings(context.Background(), connect.NewRequest(&mgmtv1.ListSettingsRequest{Pattern: "["})); connect.CodeOf(err) != connect.CodeInvalidArgument {
		t.Fatalf("bad glob code = %v, want InvalidArgument", connect.CodeOf(err))
	}

	got, err := client.GetSetting(context.Background(), connect.NewRequest(&mgmtv1.GetSettingRequest{Name: "foo"}))
	if err != nil || got.Msg.GetSetting().GetValue() != "site" || !got.Msg.GetSetting().GetSite() {
		t.Fatalf("GetSetting(foo) = (%+v, %v)", got.Msg.GetSetting(), err)
	}
	if _, err := client.GetSetting(context.Background(), connect.NewRequest(&mgmtv1.GetSettingRequest{Name: "missing"})); connect.CodeOf(err) != connect.CodeNotFound {
		t.Fatalf("GetSetting(missing) code = %v, want NotFound", connect.CodeOf(err))
	}

	runResp, err := client.GetRunningConfig(context.Background(), connect.NewRequest(&mgmtv1.GetRunningConfigRequest{}))
	if err != nil || runResp.Msg.GetNetworkConf() != bundles.running.NetworkConf {
		t.Fatalf("GetRunningConfig = (%+v, %v)", runResp.Msg, err)
	}
	startResp, err := client.GetStartupConfig(context.Background(), connect.NewRequest(&mgmtv1.GetStartupConfigRequest{}))
	if err != nil || startResp.Msg.GetNetworkConf() != bundles.startup.NetworkConf {
		t.Fatalf("GetStartupConfig = (%+v, %v)", startResp.Msg, err)
	}

	diffResp, err := client.GetConfigDiff(context.Background(), connect.NewRequest(&mgmtv1.GetConfigDiffRequest{}))
	if err != nil {
		t.Fatalf("GetConfigDiff: %v", err)
	}
	if !diffResp.Msg.GetHasChanges() || !strings.Contains(diffResp.Msg.GetNetworkDiff(), "-vlan 20") || !strings.Contains(diffResp.Msg.GetNetworkDiff(), "+vlan 30") {
		t.Fatalf("unexpected diff: %+v", diffResp.Msg)
	}
	if diffResp.Msg.GetFrrDiff() != "" {
		t.Fatalf("expected empty FRR diff, got %q", diffResp.Msg.GetFrrDiff())
	}

	// When Controller returns an error, fallback to disk must log the reason
	// instead of silently swallowing it.
	diskNet := filepath.Join(siteDir, "network.conf")
	if err := os.WriteFile(diskNet, []byte("vlan 99\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	var logBuf bytes.Buffer
	tsFallback := newTestPhase1Server(t, mem.New(mem.Config{Ports: 2, Caps: mem.DefaultCaps()}), Phase1Deps{
		Config: ConfigDeps{
			LoadConfig:         func() (*config.Config, error) { return config.LoadFrom(imgDir, siteDir) },
			Controller:         fakeBundleReader{err: errors.New("nosaicd permission denied")},
			StartupNetworkPath: diskNet,
			StartupFRRPath:     filepath.Join(siteDir, "frr.conf"),
			Log:                &logBuf,
		},
	})
	fbClient := mgmtv1connect.NewConfigServiceClient(tsFallback.Client(), tsFallback.URL)
	fbResp, err := fbClient.GetRunningConfig(context.Background(), connect.NewRequest(&mgmtv1.GetRunningConfigRequest{}))
	if err != nil || fbResp.Msg.GetNetworkConf() != "vlan 99\n" {
		t.Fatalf("fallback GetRunningConfig = (%+v, %v)", fbResp.Msg, err)
	}
	if !strings.Contains(logBuf.String(), "nosaicd permission denied") {
		t.Fatalf("expected controller error to be logged on fallback, got %q", logBuf.String())
	}
}

// startTestNosd serves sw on a temporary Unix socket and cleanly closes the
// listener and waits for its accept goroutine on test cleanup.
func startTestNosd(t *testing.T, sw switchapi.Switch) *nosdclient.Client {
	t.Helper()
	sock := filepath.Join(t.TempDir(), "nosd.sock")
	ln, err := net.Listen("unix", sock)
	if err != nil {
		t.Fatalf("listen %s: %v", sock, err)
	}
	done := make(chan struct{})
	go func() {
		defer close(done)
		_ = nosdserver.New(sw, nil).Serve(ln)
	}()
	t.Cleanup(func() {
		_ = ln.Close()
		<-done
	})
	c, err := nosdclient.Dial(sock)
	if err != nil {
		t.Fatalf("dial %s: %v", sock, err)
	}
	t.Cleanup(func() { _ = c.Close() })
	return c
}

// End-to-end wire test across a real nosd Unix socket and HTTP Connect JSON +
// Connect Go client, proving capability refusal survives both hops.
func TestPhase1OverNosdSocketWire(t *testing.T) {
	caps := mem.DefaultCaps()
	caps.CPUCounters = false
	sw := mem.New(mem.Config{Ports: 2, Caps: caps})
	c := startTestNosd(t, sw)

	tokens := NewTokenStore(filepath.Join(t.TempDir(), "tokens"))
	viewerTok, _, err := tokens.Add("mon", RoleViewer)
	if err != nil {
		t.Fatal(err)
	}

	srv := NewServer(AuthConfig{Tokens: tokens})
	RegisterPhase1(srv, Phase1Deps{System: SystemDeps{Switch: c}})
	ts := httptest.NewServer(srv.Handler())
	defer ts.Close()

	// Exercise plain Connect JSON over HTTP/1.1 (curl-style) with Bearer auth.
	req, _ := http.NewRequest(http.MethodPost, ts.URL+"/nosaic.mgmt.v1.PortService/ListPorts", bytes.NewReader([]byte(`{}`)))
	req.Header.Set("Content-Type", "application/json")
	req.Header.Set("Authorization", "Bearer "+viewerTok)
	resp, err := ts.Client().Do(req)
	if err != nil {
		t.Fatalf("Connect JSON ListPorts: %v", err)
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		t.Fatalf("ListPorts HTTP status = %d, want 200", resp.StatusCode)
	}
	var payload struct {
		Ports []struct {
			Name string `json:"name"`
		} `json:"ports"`
	}
	if err := json.NewDecoder(resp.Body).Decode(&payload); err != nil {
		t.Fatalf("decoding ListPorts JSON: %v", err)
	}
	if len(payload.Ports) != 2 || payload.Ports[0].Name != "swp1" {
		t.Fatalf("unexpected ListPorts payload: %+v", payload)
	}

	// Verify CPUCounters=false traverses nosd socket -> Connect CodeUnimplemented.
	portClient := mgmtv1connect.NewPortServiceClient(ts.Client(), ts.URL)
	cpuReq := connect.NewRequest(&mgmtv1.GetPortCPUCountersRequest{Name: "swp1"})
	cpuReq.Header().Set("Authorization", "Bearer "+viewerTok)
	if _, err := portClient.GetPortCPUCounters(context.Background(), cpuReq); connect.CodeOf(err) != connect.CodeUnimplemented {
		t.Fatalf("wire GetPortCPUCounters code = %v, want Unimplemented", connect.CodeOf(err))
	}
}
