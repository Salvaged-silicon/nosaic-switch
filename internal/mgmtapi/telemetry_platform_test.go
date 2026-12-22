/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"net"
	"net/http/httptest"
	"path/filepath"
	"testing"
	"time"

	"connectrpc.com/connect"

	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1"
	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1/mgmtv1connect"
	"github.com/salvaged-silicon/nosaic-switch/internal/nosd/mem"
	"github.com/salvaged-silicon/nosaic-switch/internal/platformhal"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

func TestTelemetryStreamCountersAndWatchEvents(t *testing.T) {
	caps := mem.DefaultCaps()
	caps.MLAG = false // WatchEvents must skip unsupported MLAG cleanly
	sw := mem.New(mem.Config{Ports: 2, Caps: caps})

	tokens := NewTokenStore(filepath.Join(t.TempDir(), "tokens"))
	viewerTok, _, err := tokens.Add("mon", RoleViewer)
	if err != nil {
		t.Fatal(err)
	}

	srv := NewServer(AuthConfig{Tokens: tokens})
	th := NewTelemetryHandler(sw)
	th.minInterval = 5 * time.Millisecond
	tPath, tHandler := mgmtv1connect.NewTelemetryServiceHandler(th, srv.HandlerOptions()...)
	srv.HandleConnect(tPath, tHandler)

	ts := httptest.NewServer(srv.Handler())
	defer ts.Close()

	cli := mgmtv1connect.NewTelemetryServiceClient(ts.Client(), ts.URL)

	// 1. StreamCounters returns exactly max_samples batches for a viewer token.
	stream, err := cli.StreamCounters(context.Background(), authReq(&mgmtv1.StreamCountersRequest{
		Ports:      []string{"swp1"},
		IntervalMs: 10,
		IncludeCpu: true,
		MaxSamples: 2,
	}, viewerTok))
	if err != nil {
		t.Fatalf("StreamCounters: %v", err)
	}
	count := 0
	for stream.Receive() {
		msg := stream.Msg()
		if len(msg.GetPorts()) != 1 || msg.GetPorts()[0].GetName() != "swp1" || len(msg.GetCpuPorts()) != 1 {
			t.Fatalf("unexpected counter sample: %+v", msg)
		}
		count++
	}
	if err := stream.Err(); err != nil {
		t.Fatalf("StreamCounters stream err: %v", err)
	}
	if count != 2 {
		t.Fatalf("received %d counter samples, want 2", count)
	}

	// 2. IncludeCpu=true on a datapath without CPUCounters returns Unimplemented.
	capsNoCPU := mem.DefaultCaps()
	capsNoCPU.CPUCounters = false
	swNoCPU := mem.New(mem.Config{Ports: 2, Caps: capsNoCPU})
	srvNoCPU := NewServer(AuthConfig{Insecure: true})
	RegisterTelemetry(srvNoCPU, swNoCPU)
	tsNoCPU := httptest.NewServer(srvNoCPU.Handler())
	defer tsNoCPU.Close()
	cliNoCPU := mgmtv1connect.NewTelemetryServiceClient(tsNoCPU.Client(), tsNoCPU.URL)
	badStream, err := cliNoCPU.StreamCounters(context.Background(), connect.NewRequest(&mgmtv1.StreamCountersRequest{
		IncludeCpu: true,
		MaxSamples: 1,
	}))
	if err == nil {
		for badStream.Receive() {
		}
		err = badStream.Err()
	}
	if connect.CodeOf(err) != connect.CodeUnimplemented {
		t.Fatalf("StreamCounters with CPUCounters=false: code = %v, want Unimplemented", connect.CodeOf(err))
	}

	// 3. WatchEvents detects live port admin/oper changes and STP changes.
	watchCtx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
	defer cancel()

	// Trigger a port admin change and an STP change shortly after watch starts.
	// Spawn before WatchEvents because Connect server-streaming writes HTTP
	// headers on the first sent message.
	go func() {
		time.Sleep(40 * time.Millisecond)
		_ = sw.SetPortAdmin("swp1", true)
		_ = sw.SetSTP(switchapi.STPConfig{Enabled: true, Priority: 4096})
	}()

	evStream, err := cli.WatchEvents(watchCtx, authReq(&mgmtv1.WatchEventsRequest{
		PollIntervalMs: 15,
	}, viewerTok))
	if err != nil {
		t.Fatalf("WatchEvents: %v", err)
	}

	gotPort, gotSTP := false, false
	for evStream.Receive() {
		ev := evStream.Msg()
		if ev.GetKind() == "port.link" && ev.GetSubject() == "swp1" {
			gotPort = true
		}
		if ev.GetKind() == "stp.change" && ev.GetSubject() == "stp" {
			gotSTP = true
		}
		if gotPort && gotSTP {
			cancel()
			break
		}
	}
	if !gotPort || !gotSTP {
		t.Fatalf("WatchEvents missed transitions: gotPort=%v gotSTP=%v err=%v", gotPort, gotSTP, evStream.Err())
	}
}

type fakePlatformHAL struct {
	beaconOn bool
	sfpA0    []byte
	sfpA2    []byte
}

func (f *fakePlatformHAL) Board() (platformhal.Identity, error) {
	mac, _ := net.ParseMAC("44:4c:a8:01:02:03")
	return platformhal.Identity{
		Model:    "DCS-7050SX2-72Q",
		Serial:   "JPE12345678",
		Revision: "01.02",
		SID:      "7050SX2",
		MAC:      mac,
		MACCount: 64,
	}, nil
}

func (f *fakePlatformHAL) ResetState(platformhal.Reset) (bool, error) {
	return false, platformhal.ErrUnsupported
}
func (f *fakePlatformHAL) ReleaseSwitchChip(context.Context) error { return platformhal.ErrUnsupported }
func (f *fakePlatformHAL) Watchdog() (platformhal.Watchdog, error) {
	return nil, platformhal.ErrUnsupported
}
func (f *fakePlatformHAL) Temperatures() (map[string]int, error) {
	return map[string]int{"inlet": 28500, "switch": 51000}, nil
}
func (f *fakePlatformHAL) PSUPresent() (map[string]bool, error) {
	return map[string]bool{"PSU1": true, "PSU2": false}, nil
}
func (f *fakePlatformHAL) Fans() ([]platformhal.Fan, error) {
	return []platformhal.Fan{{Index: 1, Present: true, RPM: 6200, Percent: 50}}, nil
}
func (f *fakePlatformHAL) SetFanPercent(int) (int, error) { return 0, nil }
func (f *fakePlatformHAL) FanFloorPercent() int           { return 40 }
func (f *fakePlatformHAL) FanCount() int                  { return 1 }
func (f *fakePlatformHAL) BeaconOn() (bool, error)        { return f.beaconOn, nil }
func (f *fakePlatformHAL) SetBeacon(on bool) error {
	f.beaconOn = on
	return nil
}
func (f *fakePlatformHAL) CageCount() int { return 2 }
func (f *fakePlatformHAL) ReadModuleBytes(cage, addr, _page, offset, n int) ([]byte, error) {
	if cage == 2 {
		return nil, platformhal.ErrUnsupported
	}
	var src []byte
	if addr == 0x50 {
		src = f.sfpA0
	} else {
		src = f.sfpA2
	}
	if offset+n > len(src) {
		return nil, platformhal.ErrUnsupported
	}
	out := make([]byte, n)
	copy(out, src[offset:offset+n])
	return out, nil
}

func makeFakeSFP() (a0, a2 []byte) {
	a0 = make([]byte, 96)
	a0[0] = 0x03 // SFP
	copy(a0[20:36], "SALVAGED        ")
	copy(a0[40:56], "SFP-10G-SR      ")
	copy(a0[68:84], "SN0001          ")
	a0[92] = 0x60 // DDM implemented (bit 6) + internally calibrated (bit 5)

	a2 = make([]byte, 112)
	// Temp: 35.0 C => 35 * 256 = 8960 (0x2300)
	a2[96], a2[97] = 0x23, 0x00
	// Vcc: 3.30 V => 33000 * 100uV (0x80e8)
	a2[98], a2[99] = 0x80, 0xe8
	// TX bias, TX power, RX power
	a2[100], a2[101] = 0x0b, 0xb8 // 6000 uA
	a2[102], a2[103] = 0x13, 0x88 // 500 uW
	a2[104], a2[105] = 0x0f, 0xa0 // 400 uW
	return a0, a2
}

func TestPlatformServiceStatusTransceiversBeaconAndRoles(t *testing.T) {
	a0, a2 := makeFakeSFP()
	hal := &fakePlatformHAL{sfpA0: a0, sfpA2: a2}
	lockPath := filepath.Join(t.TempDir(), "platform.lock")

	tokens := NewTokenStore(filepath.Join(t.TempDir(), "tokens"))
	adminTok, _, err := tokens.Add("ops", RoleAdmin)
	if err != nil {
		t.Fatal(err)
	}
	viewerTok, _, err := tokens.Add("mon", RoleViewer)
	if err != nil {
		t.Fatal(err)
	}

	srv := NewServer(AuthConfig{Tokens: tokens})
	RegisterPlatform(srv, PlatformDeps{
		OpenHAL:  func() (platformhal.HAL, func() error, error) { return hal, nil, nil },
		LockPath: lockPath,
	})
	ts := httptest.NewServer(srv.Handler())
	defer ts.Close()

	ctx := context.Background()
	cli := mgmtv1connect.NewPlatformServiceClient(ts.Client(), ts.URL)

	// Viewer reads status & transceivers, but cannot toggle beacon.
	st, err := cli.GetPlatformStatus(ctx, authReq(&mgmtv1.GetPlatformStatusRequest{}, viewerTok))
	if err != nil {
		t.Fatalf("GetPlatformStatus: %v", err)
	}
	if st.Msg.GetIdentity().GetModel() != "DCS-7050SX2-72Q" || len(st.Msg.GetTemperatures()) != 2 || len(st.Msg.GetFans()) != 1 || len(st.Msg.GetPsus()) != 2 || !st.Msg.GetBeaconSupported() || st.Msg.GetBeaconOn() {
		t.Fatalf("unexpected PlatformStatus: %+v", st.Msg)
	}

	xcvr, err := cli.ListTransceivers(ctx, authReq(&mgmtv1.ListTransceiversRequest{IncludeIdentity: true}, viewerTok))
	if err != nil || len(xcvr.Msg.GetModules()) != 2 {
		t.Fatalf("ListTransceivers = (%+v, %v)", xcvr.Msg, err)
	}
	m1 := xcvr.Msg.GetModules()[0]
	if !m1.GetPresent() || m1.GetKind() != "SFP" || m1.GetVendor() != "SALVAGED" || !m1.GetTempOk() || len(m1.GetLanes()) != 1 {
		t.Fatalf("unexpected cage 1 module: %+v", m1)
	}
	if xcvr.Msg.GetModules()[1].GetPresent() {
		t.Fatalf("expected cage 2 absent: %+v", xcvr.Msg.GetModules()[1])
	}
	if _, err := cli.ListTransceivers(ctx, authReq(&mgmtv1.ListTransceiversRequest{Cage: 99}, viewerTok)); connect.CodeOf(err) != connect.CodeInvalidArgument {
		t.Fatalf("out-of-range cage code = %v, want InvalidArgument", connect.CodeOf(err))
	}

	if _, err := cli.SetBeacon(ctx, authReq(&mgmtv1.SetBeaconRequest{On: true}, viewerTok)); connect.CodeOf(err) != connect.CodePermissionDenied {
		t.Fatalf("viewer SetBeacon code = %v, want PermissionDenied", connect.CodeOf(err))
	}
	if _, err := cli.SetBeacon(ctx, authReq(&mgmtv1.SetBeaconRequest{On: true}, adminTok)); err != nil {
		t.Fatalf("admin SetBeacon(true): %v", err)
	}
	st, err = cli.GetPlatformStatus(ctx, authReq(&mgmtv1.GetPlatformStatusRequest{}, viewerTok))
	if err != nil || !st.Msg.GetBeaconOn() {
		t.Fatalf("expected beacon_on=true after SetBeacon(true): %+v err=%v", st.Msg, err)
	}

	// Board with no platform HAL returns CodeUnimplemented.
	srvNone := NewServer(AuthConfig{Insecure: true})
	RegisterPlatform(srvNone, PlatformDeps{LockPath: lockPath})
	tsNone := httptest.NewServer(srvNone.Handler())
	defer tsNone.Close()
	noneCli := mgmtv1connect.NewPlatformServiceClient(tsNone.Client(), tsNone.URL)
	if _, err := noneCli.GetPlatformStatus(ctx, connect.NewRequest(&mgmtv1.GetPlatformStatusRequest{})); connect.CodeOf(err) != connect.CodeUnimplemented {
		t.Fatalf("nil HAL GetPlatformStatus code = %v, want Unimplemented", connect.CodeOf(err))
	}
}
