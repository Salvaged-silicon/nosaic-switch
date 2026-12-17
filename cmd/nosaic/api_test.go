/* SPDX-License-Identifier: Apache-2.0 */

package main

import (
	"bytes"
	"path/filepath"
	"strings"
	"testing"
	"text/tabwriter"

	"github.com/salvaged-silicon/nosaic-switch/internal/config"
)

func TestAPICmdConfigAndTokens(t *testing.T) {
	dir := t.TempDir()
	siteDir := filepath.Join(dir, "config")
	tokPath := filepath.Join(dir, "secrets", "tokens")
	t.Setenv("NOSAIC_SITE_DIR", siteDir)
	t.Setenv("NOSAIC_API_TOKENS", tokPath)

	if err := apiCmd([]string{"listen", "0.0.0.0:8443"}); err != nil {
		t.Fatalf("api listen: %v", err)
	}
	if err := apiCmd([]string{"vrf", "mgmt"}); err != nil {
		t.Fatalf("api vrf: %v", err)
	}
	if err := apiCmd([]string{"tls", "cert", "/tmp/a.crt", "key", "/tmp/a.key"}); err != nil {
		t.Fatalf("api tls cert/key: %v", err)
	}
	if err := apiCmd([]string{"tls", "client-ca", "/tmp/ca.crt"}); err != nil {
		t.Fatalf("api tls client-ca: %v", err)
	}
	if err := apiCmd([]string{"token", "add", "ops", "role", "admin"}); err != nil {
		t.Fatalf("api token add admin: %v", err)
	}
	if err := apiCmd([]string{"token", "add", "mon", "role", "viewer"}); err != nil {
		t.Fatalf("api token add viewer: %v", err)
	}

	var buf bytes.Buffer
	w := tabwriter.NewWriter(&buf, 0, 0, 2, ' ', 0)
	if err := showAPICmd(w); err != nil {
		t.Fatalf("showAPICmd: %v", err)
	}
	w.Flush()
	out := buf.String()
	for _, want := range []string{"0.0.0.0:8443", "mgmt", "/tmp/a.crt / /tmp/a.key", "/tmp/ca.crt", "2 configured (1 admin, 1 viewer)"} {
		if !strings.Contains(out, want) {
			t.Fatalf("show api missing %q:\n%s", want, out)
		}
	}

	if err := apiCmd([]string{"token", "del", "mon"}); err != nil {
		t.Fatalf("api token del: %v", err)
	}
	if err := apiCmd([]string{"listen", "off"}); err != nil {
		t.Fatalf("api listen off: %v", err)
	}
	cfg, err := config.LoadFrom(filepath.Join(dir, "empty-img"), siteDir)
	if err != nil {
		t.Fatal(err)
	}
	if v, ok := cfg.Get("api_listen"); ok && v != "" {
		t.Fatalf("api_listen still set after off: %q", v)
	}
}
