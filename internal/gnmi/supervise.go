package gnmi

import (
	"context"
	"crypto/tls"
	"fmt"
	"io"
	"net"
	"time"

	gnmipb "github.com/openconfig/gnmi/proto/gnmi"
	"google.golang.org/grpc"
	"google.golang.org/grpc/credentials"
	"google.golang.org/grpc/credentials/insecure"

	"github.com/salvaged-silicon/nosaic-switch/internal/config"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

// settings is this switch's own gNMI configuration, read from internal/config
// the same way every other persisted setting is -- written by `nosaic gnmi
// listen|tls|insecure`, and by the "gnmi ..." line in network.conf that
// replays the same commands at boot.
type settings struct {
	listen   string
	certPath string
	keyPath  string
	insecure bool
}

func loadSettings() (settings, error) {
	cfg, err := config.Load()
	if err != nil {
		return settings{}, err
	}
	var s settings
	s.listen, _ = cfg.Get("gnmi_listen")
	s.certPath, _ = cfg.Get("gnmi_tls_cert")
	s.keyPath, _ = cfg.Get("gnmi_tls_key")
	if v, _ := cfg.Get("gnmi_insecure"); v == "true" {
		s.insecure = true
	}
	return s, nil
}

func (s settings) credentials() (grpc.ServerOption, error) {
	if s.insecure {
		return grpc.Creds(insecure.NewCredentials()), nil
	}
	if s.certPath == "" || s.keyPath == "" {
		return nil, fmt.Errorf("no TLS certificate configured; set it with " +
			"\"nosaic gnmi tls cert <path> key <path>\", or run insecure in a lab with " +
			"\"nosaic gnmi insecure on\"")
	}
	cert, err := tls.LoadX509KeyPair(s.certPath, s.keyPath)
	if err != nil {
		return nil, fmt.Errorf("loading TLS keypair: %w", err)
	}
	return grpc.Creds(credentials.NewServerTLSFromCert(&cert)), nil
}

// Supervise watches this switch's gNMI settings and starts or stops a gRPC
// listener to match, re-checking every interval -- the same cadence
// apply-network.sh's own reconcile pass uses, so a change made through the
// CLI or network.conf takes effect without restarting this process.
//
// A listener restarts only when the settings that produced it have actually
// changed. Tearing it down every tick regardless would drop every open
// Subscribe stream every interval, which is worse than the staleness it
// would be avoiding.
func Supervise(ctx context.Context, sw switchapi.Switch, interval time.Duration, log io.Writer) error {
	return supervise(ctx, sw, interval, log, loadSettings)
}

// supervise is Supervise with its settings source injectable, for tests that
// cannot read the real /etc/nosaic and /mnt/data/config.
func supervise(ctx context.Context, sw switchapi.Switch, interval time.Duration, log io.Writer,
	load func() (settings, error)) error {
	var (
		srv *grpc.Server
		cur settings
	)
	stop := func() {
		if srv != nil {
			srv.Stop()
		}
		srv, cur = nil, settings{}
	}
	defer stop()

	tick := func() {
		want, err := load()
		if err != nil {
			fmt.Fprintf(log, "gnmi: could not read configuration: %v\n", err)
			return
		}
		if want == cur && (srv != nil || want.listen == "") {
			return
		}
		if want.listen == "" {
			fmt.Fprintln(log, "gnmi: gnmi_listen unset; stopping the listener")
			stop()
			return
		}
		if srv != nil {
			fmt.Fprintln(log, "gnmi: configuration changed; restarting the listener")
			stop()
		}
		creds, err := want.credentials()
		if err != nil {
			fmt.Fprintf(log, "gnmi: %v\n", err)
			return
		}
		l, err := net.Listen("tcp", want.listen)
		if err != nil {
			fmt.Fprintf(log, "gnmi: listen %s: %v\n", want.listen, err)
			return
		}
		s := grpc.NewServer(creds)
		gnmipb.RegisterGNMIServer(s, NewServer(sw))
		how := "TLS"
		if want.insecure {
			how = "insecure"
		}
		fmt.Fprintf(log, "gnmi: listening on %s (%s)\n", want.listen, how)
		go func() {
			if err := s.Serve(l); err != nil {
				fmt.Fprintf(log, "gnmi: server stopped: %v\n", err)
			}
		}()
		srv, cur = s, want
	}

	tick()
	for {
		select {
		case <-ctx.Done():
			return nil
		case <-time.After(interval):
			tick()
		}
	}
}
