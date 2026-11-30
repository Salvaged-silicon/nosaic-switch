package gnmi

import (
	"context"
	"strings"
	"testing"

	gnmipb "github.com/openconfig/gnmi/proto/gnmi"
	"google.golang.org/grpc/metadata"

	"github.com/salvaged-silicon/nosaic-switch/internal/nosd/mem"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

func newTestSwitch(t *testing.T, caps switchapi.Capabilities) *mem.Switch {
	t.Helper()
	sw := mem.New(mem.Config{Ports: 2, Caps: caps})
	if err := sw.Start(); err != nil {
		t.Fatalf("Start: %v", err)
	}
	t.Cleanup(func() { _ = sw.Close() })
	return sw
}

func portPath(t *testing.T, elems ...string) *gnmipb.Path {
	t.Helper()
	pe := []*gnmipb.PathElem{{Name: "interfaces"}, {Name: "interface", Key: map[string]string{"name": "swp1"}}}
	for _, e := range elems {
		pe = append(pe, &gnmipb.PathElem{Name: e})
	}
	return &gnmipb.Path{Elem: pe}
}

func TestCapabilities(t *testing.T) {
	s := NewServer(newTestSwitch(t, mem.DefaultCaps()))
	resp, err := s.Capabilities(context.Background(), &gnmipb.CapabilityRequest{})
	if err != nil {
		t.Fatal(err)
	}
	if resp.GetGNMIVersion() == "" {
		t.Fatal("empty gNMI version")
	}
	if len(resp.GetSupportedModels()) == 0 {
		t.Fatal("no supported models reported")
	}
}

func TestGetASICLeaf(t *testing.T) {
	s := NewServer(newTestSwitch(t, mem.DefaultCaps()))
	resp, err := s.Get(context.Background(), &gnmipb.GetRequest{
		Path: []*gnmipb.Path{portPath(t, "state", "counters", "in-pkts")},
	})
	if err != nil {
		t.Fatal(err)
	}
	if len(resp.GetNotification()) != 1 || len(resp.GetNotification()[0].GetUpdate()) != 1 {
		t.Fatalf("got %+v", resp)
	}
	u := resp.GetNotification()[0].GetUpdate()[0]
	if got := u.GetPath().GetElem()[len(u.GetPath().GetElem())-1].GetName(); got != "in-pkts" {
		t.Fatalf("leaf = %q, want in-pkts", got)
	}
}

// A bare interface path covers both counter groups and must not fail just
// because this datapath has no CPU counters -- it should report what it
// does have.
func TestGetBareInterfaceToleratesMissingCPUGroup(t *testing.T) {
	caps := mem.DefaultCaps()
	caps.CPUCounters = false
	s := NewServer(newTestSwitch(t, caps))

	resp, err := s.Get(context.Background(), &gnmipb.GetRequest{Path: []*gnmipb.Path{portPath(t)}})
	if err != nil {
		t.Fatal(err)
	}
	updates := resp.GetNotification()[0].GetUpdate()
	if len(updates) != 8 {
		t.Fatalf("got %d updates, want 8 (ASIC counters only)", len(updates))
	}
	for _, u := range updates {
		last := u.GetPath().GetElem()[len(u.GetPath().GetElem())-1].GetName()
		if strings.HasPrefix(last, "to-cpu") || strings.HasPrefix(last, "from-cpu") {
			t.Fatalf("CPU leaf %q leaked into a datapath without CPUCounters", last)
		}
	}
}

// Asking for the CPU group by name on a datapath that refuses it is owed
// the refusal, not a silently empty result.
func TestGetExplicitUnsupportedGroupErrors(t *testing.T) {
	caps := mem.DefaultCaps()
	caps.CPUCounters = false
	s := NewServer(newTestSwitch(t, caps))

	_, err := s.Get(context.Background(), &gnmipb.GetRequest{
		Path: []*gnmipb.Path{portPath(t, "nosaic-cpu", "state")},
	})
	if err == nil {
		t.Fatal("expected an error asking for an explicitly unsupported group")
	}
}

func TestSubscribeOnce(t *testing.T) {
	s := NewServer(newTestSwitch(t, mem.DefaultCaps()))
	fs := &fakeStream{
		ctx: context.Background(),
		in: []*gnmipb.SubscribeRequest{{
			Request: &gnmipb.SubscribeRequest_Subscribe{
				Subscribe: &gnmipb.SubscriptionList{
					Mode:         gnmipb.SubscriptionList_ONCE,
					Subscription: []*gnmipb.Subscription{{Path: portPath(t, "state", "counters")}},
				},
			},
		}},
	}
	if err := s.Subscribe(fs); err != nil {
		t.Fatal(err)
	}
	if len(fs.out) < 2 {
		t.Fatalf("got %d responses, want at least an update and a sync", len(fs.out))
	}
	if _, ok := fs.out[len(fs.out)-1].GetResponse().(*gnmipb.SubscribeResponse_SyncResponse); !ok {
		t.Fatalf("last response was not sync_response: %+v", fs.out[len(fs.out)-1])
	}
}

func TestSubscribeOnChangeRefused(t *testing.T) {
	s := NewServer(newTestSwitch(t, mem.DefaultCaps()))
	fs := &fakeStream{
		ctx: context.Background(),
		in: []*gnmipb.SubscribeRequest{{
			Request: &gnmipb.SubscribeRequest_Subscribe{
				Subscribe: &gnmipb.SubscriptionList{
					Mode: gnmipb.SubscriptionList_STREAM,
					Subscription: []*gnmipb.Subscription{{
						Path: portPath(t, "state", "counters"),
						Mode: gnmipb.SubscriptionMode_ON_CHANGE,
					}},
				},
			},
		}},
	}
	if err := s.Subscribe(fs); err == nil {
		t.Fatal("expected ON_CHANGE to be refused")
	}
}

// --- a minimal fake of gnmipb.GNMI_SubscribeServer ---

type fakeStream struct {
	ctx context.Context
	in  []*gnmipb.SubscribeRequest
	out []*gnmipb.SubscribeResponse
}

func (f *fakeStream) Recv() (*gnmipb.SubscribeRequest, error) {
	if len(f.in) == 0 {
		return nil, context.Canceled
	}
	req := f.in[0]
	f.in = f.in[1:]
	return req, nil
}

func (f *fakeStream) Send(r *gnmipb.SubscribeResponse) error {
	f.out = append(f.out, r)
	return nil
}

func (f *fakeStream) Context() context.Context          { return f.ctx }
func (f *fakeStream) SetHeader(metadata.MD) error        { return nil }
func (f *fakeStream) SendHeader(metadata.MD) error       { return nil }
func (f *fakeStream) SetTrailer(metadata.MD)             {}
func (f *fakeStream) SendMsg(m any) error                { return nil }
func (f *fakeStream) RecvMsg(m any) error                { return nil }
