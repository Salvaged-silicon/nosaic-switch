package gnmi

import (
	"context"
	"net"
	"testing"
	"time"

	gnmipb "github.com/openconfig/gnmi/proto/gnmi"
	"google.golang.org/grpc"
	"google.golang.org/grpc/credentials/insecure"

	"github.com/salvaged-silicon/nosaic-switch/internal/nosd/mem"
)

// This is the one thing the rest of the package's tests, which all call
// Server's methods directly, cannot exercise: that a request really
// survives protobuf marshaling over a real socket and comes back the same
// shape a client expects, with the credentials plumbing grpc.NewServer
// actually wired up rather than stood in for.
func TestOverRealGRPC(t *testing.T) {
	lis, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	srv := grpc.NewServer()
	gnmipb.RegisterGNMIServer(srv, NewServer(newTestSwitch(t, mem.DefaultCaps())))
	go func() { _ = srv.Serve(lis) }()
	t.Cleanup(srv.Stop)

	conn, err := grpc.NewClient(lis.Addr().String(), grpc.WithTransportCredentials(insecure.NewCredentials()))
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = conn.Close() })
	client := gnmipb.NewGNMIClient(conn)

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	caps, err := client.Capabilities(ctx, &gnmipb.CapabilityRequest{})
	if err != nil {
		t.Fatalf("Capabilities: %v", err)
	}
	if caps.GetGNMIVersion() == "" {
		t.Fatal("empty gNMI version over the wire")
	}

	get, err := client.Get(ctx, &gnmipb.GetRequest{Path: []*gnmipb.Path{portPath(t, "state", "counters", "in-pkts")}})
	if err != nil {
		t.Fatalf("Get: %v", err)
	}
	if len(get.GetNotification()) != 1 || len(get.GetNotification()[0].GetUpdate()) != 1 {
		t.Fatalf("got %+v", get)
	}

	sub, err := client.Subscribe(ctx)
	if err != nil {
		t.Fatalf("Subscribe: %v", err)
	}
	if err := sub.Send(&gnmipb.SubscribeRequest{
		Request: &gnmipb.SubscribeRequest_Subscribe{
			Subscribe: &gnmipb.SubscriptionList{
				Mode:         gnmipb.SubscriptionList_ONCE,
				Subscription: []*gnmipb.Subscription{{Path: portPath(t, "state", "counters")}},
			},
		},
	}); err != nil {
		t.Fatalf("Send: %v", err)
	}
	first, err := sub.Recv()
	if err != nil {
		t.Fatalf("Recv: %v", err)
	}
	if first.GetUpdate() == nil {
		t.Fatalf("first response was not an update: %+v", first)
	}
}
