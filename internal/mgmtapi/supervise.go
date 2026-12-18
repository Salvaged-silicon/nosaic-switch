/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"crypto/tls"
	"crypto/x509"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"time"

	"github.com/salvaged-silicon/nosaic-switch/internal/config"
)

// Settings is this switch's management API listener configuration, read from
// internal/config (written by `nosaic api listen|vrf|tls|insecure` and
// replayed from network.conf).
type Settings struct {
	Listen       string
	VRF          string
	CertPath     string
	KeyPath      string
	ClientCAPath string
	Insecure     bool
	TokensPath   string
}

// LoadSettings reads the effective API listener settings from internal/config.
func LoadSettings() (Settings, error) {
	return LoadSettingsFrom(config.ImageDir, config.SiteDir, DefaultTokensPath)
}

// LoadSettingsFrom reads API listener settings from explicit image/site config
// directories and token store path (used by CLI overrides and tests).
func LoadSettingsFrom(imageDir, siteDir, tokensPath string) (Settings, error) {
	cfg, err := config.LoadFrom(imageDir, siteDir)
	if err != nil {
		return Settings{}, err
	}
	if tokensPath == "" {
		tokensPath = DefaultTokensPath
	}
	var s Settings
	s.Listen, _ = cfg.Get("api_listen")
	s.VRF, _ = cfg.Get("api_vrf")
	s.CertPath, _ = cfg.Get("api_tls_cert")
	s.KeyPath, _ = cfg.Get("api_tls_key")
	s.ClientCAPath, _ = cfg.Get("api_tls_client_ca")
	if v, _ := cfg.Get("api_insecure"); v == "true" {
		s.Insecure = true
	}
	s.TokensPath = tokensPath
	return s, nil
}

// Validate enforces fail-closed security defaults: TLS and at least one
// authentication method (bearer token or mTLS client CA) are required unless
// Insecure is explicitly enabled for lab use.
func (s Settings) Validate(tokenCount int) error {
	if s.Insecure {
		return nil
	}
	if s.CertPath == "" || s.KeyPath == "" {
		return fmt.Errorf("no TLS certificate configured; set it with " +
			"\"nosaic api tls cert <path> key <path>\", or run insecure in a lab with " +
			"\"nosaic api insecure on\"")
	}
	if s.ClientCAPath == "" && tokenCount == 0 {
		return fmt.Errorf("no authentication configured; add a bearer token with " +
			"\"nosaic api token add <name>\", configure mTLS with " +
			"\"nosaic api tls client-ca <path>\", or run insecure in a lab with " +
			"\"nosaic api insecure on\"")
	}
	return nil
}

func (s Settings) tlsConfig() (*tls.Config, error) {
	cert, err := tls.LoadX509KeyPair(s.CertPath, s.KeyPath)
	if err != nil {
		return nil, fmt.Errorf("loading TLS keypair: %w", err)
	}
	tc := &tls.Config{
		MinVersion:   tls.VersionTLS12,
		Certificates: []tls.Certificate{cert},
		NextProtos:   []string{"h2", "http/1.1"},
	}
	if s.ClientCAPath != "" {
		pemBytes, err := os.ReadFile(s.ClientCAPath)
		if err != nil {
			return nil, fmt.Errorf("reading client CA %s: %w", s.ClientCAPath, err)
		}
		pool := x509.NewCertPool()
		if !pool.AppendCertsFromPEM(pemBytes) {
			return nil, fmt.Errorf("client CA %s contains no valid PEM certificates", s.ClientCAPath)
		}
		tc.ClientCAs = pool
		// VerifyClientCertIfGiven allows both mTLS clients and bearer-token
		// clients on the same listener; the auth interceptor rejects requests
		// that present neither.
		tc.ClientAuth = tls.VerifyClientCertIfGiven
	}
	return tc, nil
}

// HandlerBuilder constructs the http.Handler for an active listener given its
// resolved Settings and TokenStore.
type HandlerBuilder func(s Settings, tokens *TokenStore) http.Handler

// Supervise watches this switch's API settings and starts, restarts, or stops
// the HTTP/Connect-RPC listener to match, re-checking every interval.
//
// Like internal/gnmi.Supervise, an active listener is only restarted when the
// settings that produced it actually change. Token file additions/deletions
// are picked up automatically by TokenStore without restarting the listener.
func Supervise(ctx context.Context, build HandlerBuilder, interval time.Duration, log io.Writer) error {
	return supervise(ctx, build, interval, log, LoadSettings, Listen)
}

// SuperviseFrom is Supervise with explicit image/site config directories and
// token store path (used for non-default paths and integration tests).
func SuperviseFrom(ctx context.Context, imageDir, siteDir, tokensPath string, build HandlerBuilder, interval time.Duration, log io.Writer) error {
	return supervise(ctx, build, interval, log, func() (Settings, error) {
		return LoadSettingsFrom(imageDir, siteDir, tokensPath)
	}, Listen)
}

type listenFunc func(ctx context.Context, addr, vrf string) (net.Listener, error)

func supervise(
	ctx context.Context,
	build HandlerBuilder,
	interval time.Duration,
	log io.Writer,
	load func() (Settings, error),
	listen listenFunc,
) error {
	var (
		srv *http.Server
		cur Settings
	)
	stop := func() {
		if srv != nil {
			shutCtx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
			_ = srv.Shutdown(shutCtx)
			cancel()
		}
		srv, cur = nil, Settings{}
	}
	defer stop()

	tick := func() {
		want, err := load()
		if err != nil {
			fmt.Fprintf(log, "api: could not read configuration: %v\n", err)
			return
		}
		if want.Listen == "" {
			if srv != nil {
				fmt.Fprintln(log, "api: api_listen unset; stopping the listener")
				stop()
			}
			cur = Settings{}
			return
		}
		if want.TokensPath == "" {
			want.TokensPath = DefaultTokensPath
		}
		if want == cur && srv != nil {
			return
		}

		// Validate the new configuration and load TLS material BEFORE stopping
		// any currently-running listener so a typo (bad VRF, missing cert,
		// invalid CA, empty token file) leaves the existing working API up.
		tokens := NewTokenStore(want.TokensPath)
		tokenCount, err := tokens.Count()
		if err != nil {
			fmt.Fprintf(log, "api: reading tokens: %v\n", err)
			return
		}
		if err := want.Validate(tokenCount); err != nil {
			fmt.Fprintf(log, "api: %v\n", err)
			return
		}

		var tc *tls.Config
		if !want.Insecure {
			tc, err = want.tlsConfig()
			if err != nil {
				fmt.Fprintf(log, "api: %v\n", err)
				return
			}
		}

		// When the bind target (listen address or VRF) changed, open the new
		// socket BEFORE tearing down the old server so bind errors (e.g. an
		// unknown VRF name) never take down a working listener. When rebinding
		// the exact same addr+VRF (e.g. cert rotation or insecure toggle),
		// stop the old listener first to free the port.
		sameBind := srv != nil && want.Listen == cur.Listen && want.VRF == cur.VRF
		if sameBind {
			fmt.Fprintln(log, "api: configuration changed; restarting the listener")
			stop()
		}

		l, err := listen(ctx, want.Listen, want.VRF)
		if err != nil {
			fmt.Fprintf(log, "api: listen %s: %v\n", want.Listen, err)
			return
		}
		if srv != nil {
			fmt.Fprintln(log, "api: configuration changed; restarting the listener")
			stop()
		}

		protos := new(http.Protocols)
		protos.SetHTTP1(true)
		if want.Insecure {
			// Allow h2c only in explicit lab-insecure mode so unencrypted gRPC
			// clients work alongside HTTP/1.1 Connect JSON.
			protos.SetUnencryptedHTTP2(true)
		} else {
			protos.SetHTTP2(true)
		}

		s := &http.Server{
			Handler:           build(want, tokens),
			TLSConfig:         tc,
			Protocols:         protos,
			ReadHeaderTimeout: 10 * time.Second,
		}

		serveListener := l
		how := "TLS"
		if want.Insecure {
			how = "insecure"
		} else {
			if want.ClientCAPath != "" {
				how = "mTLS"
			}
			serveListener = tls.NewListener(l, tc)
		}
		if want.VRF != "" {
			fmt.Fprintf(log, "api: listening on %s in vrf %s (%s)\n", l.Addr(), want.VRF, how)
		} else {
			fmt.Fprintf(log, "api: listening on %s (%s)\n", l.Addr(), how)
		}

		go func() {
			if err := s.Serve(serveListener); err != nil && err != http.ErrServerClosed {
				fmt.Fprintf(log, "api: server stopped: %v\n", err)
			}
		}()
		srv, cur = s, want
	}

	tick()
	t := time.NewTicker(interval)
	defer t.Stop()
	for {
		select {
		case <-ctx.Done():
			return nil
		case <-t.C:
			tick()
		}
	}
}
