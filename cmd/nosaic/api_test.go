/* SPDX-License-Identifier: Apache-2.0 */

package main

import (
	"bytes"
	"errors"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"text/tabwriter"

	"github.com/salvaged-silicon/nosaic-switch/internal/config"
	"github.com/salvaged-silicon/nosaic-switch/internal/platformhal"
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

func TestOpenAPIPlatformHALErrorClassification(t *testing.T) {
	orig := installedBoardFile
	t.Cleanup(func() { installedBoardFile = orig })

	// 1. Missing installed board.yml -> ErrUnsupported.
	installedBoardFile = filepath.Join(t.TempDir(), "missing-board.yml")
	if _, _, err := openAPIPlatformHAL(); !errors.Is(err, platformhal.ErrUnsupported) {
		t.Fatalf("missing board.yml err = %v, want ErrUnsupported", err)
	}

	// 2. Corrupt board.yml -> real error, NOT masked as ErrUnsupported.
	badFile := filepath.Join(t.TempDir(), "bad-board.yml")
	if err := os.WriteFile(badFile, []byte(":::not yaml::: [\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	installedBoardFile = badFile
	if _, _, err := openAPIPlatformHAL(); err == nil || errors.Is(err, platformhal.ErrUnsupported) {
		t.Fatalf("corrupt board.yml err = %v, want non-ErrUnsupported error", err)
	}

	// 3. Valid board with no platform_hal.driver -> ErrUnsupported.
	noHAL := filepath.Join(t.TempDir(), "virt-board.yml")
	if err := os.WriteFile(noHAL, []byte("id: virt-x86_64\nvendor: nosaic\nmodel: virt\narch: x86_64\nasic: virt\nboot: virt\nprofile: minimal\nstatus: bringup\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	installedBoardFile = noHAL
	if _, _, err := openAPIPlatformHAL(); !errors.Is(err, platformhal.ErrUnsupported) {
		t.Fatalf("board without platform_hal.driver err = %v, want ErrUnsupported", err)
	}

	// 4. Valid board with unknown/failing driver -> NOT masked as ErrUnsupported.
	badDrv := filepath.Join(t.TempDir(), "bad-drv.yml")
	if err := os.WriteFile(badDrv, []byte("id: test\nvendor: test\nmodel: test\narch: x86_64\nasic: virt\nboot: virt\nprofile: minimal\nstatus: bringup\nplatform_hal:\n  driver: nonexistent-driver\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	installedBoardFile = badDrv
	if _, _, err := openAPIPlatformHAL(); err == nil || errors.Is(err, platformhal.ErrUnsupported) {
		t.Fatalf("failing platform driver err = %v, want non-ErrUnsupported error", err)
	}
}
