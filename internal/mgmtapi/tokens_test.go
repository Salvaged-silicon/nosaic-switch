/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"errors"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestTokenStoreLifecycleAndReload(t *testing.T) {
	path := filepath.Join(t.TempDir(), "secrets", "tokens")
	writer := NewTokenStore(path)
	reader := NewTokenStore(path)

	if n, err := reader.Count(); err != nil || n != 0 {
		t.Fatalf("initial Count() = (%d, %v), want (0, nil)", n, err)
	}

	// Validation errors.
	if _, _, err := writer.Add("", RoleAdmin); !errors.Is(err, ErrInvalidArgument) {
		t.Fatalf("empty name err = %v, want ErrInvalidArgument", err)
	}
	if _, _, err := writer.Add("bad name", RoleAdmin); !errors.Is(err, ErrInvalidArgument) {
		t.Fatalf("whitespace name err = %v, want ErrInvalidArgument", err)
	}
	if _, _, err := writer.Add("ops", Role("root")); !errors.Is(err, ErrInvalidArgument) {
		t.Fatalf("invalid role err = %v, want ErrInvalidArgument", err)
	}

	adminTok, adminInfo, err := writer.Add("admin-cli", RoleAdmin)
	if err != nil {
		t.Fatalf("Add admin: %v", err)
	}
	if !strings.HasPrefix(adminTok, "nosaic_") || adminInfo.Role != RoleAdmin {
		t.Fatalf("unexpected token/info: %q %+v", adminTok, adminInfo)
	}

	// Duplicate name rejected.
	if _, _, err := writer.Add("admin-cli", RoleViewer); !errors.Is(err, ErrInvalidArgument) {
		t.Fatalf("duplicate add err = %v, want ErrInvalidArgument", err)
	}

	viewerTok, _, err := writer.Add("ro-monitor", RoleViewer)
	if err != nil {
		t.Fatalf("Add viewer: %v", err)
	}

	// File permissions must be 0600 and must never store plaintext tokens.
	fi, err := os.Stat(path)
	if err != nil {
		t.Fatalf("stat tokens file: %v", err)
	}
	if mode := fi.Mode().Perm(); mode != 0o600 {
		t.Fatalf("tokens file mode = %#o, want 0600", mode)
	}
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatalf("read tokens file: %v", err)
	}
	if strings.Contains(string(raw), adminTok) || strings.Contains(string(raw), viewerTok) {
		t.Fatal("plaintext token leaked into tokens file")
	}

	// Separate reader instance reloads automatically from disk.
	got, ok, err := reader.Authenticate(adminTok)
	if err != nil || !ok || got.Name != "admin-cli" || got.Role != RoleAdmin {
		t.Fatalf("Authenticate(admin) = (%+v, %v, %v)", got, ok, err)
	}
	got, ok, err = reader.Authenticate(viewerTok)
	if err != nil || !ok || got.Name != "ro-monitor" || got.Role != RoleViewer {
		t.Fatalf("Authenticate(viewer) = (%+v, %v, %v)", got, ok, err)
	}
	if _, ok, err := reader.Authenticate("nosaic_wrong"); err != nil || ok {
		t.Fatalf("Authenticate(wrong) = (%v, %v), want (false, nil)", ok, err)
	}

	list, err := reader.List()
	if err != nil || len(list) != 2 {
		t.Fatalf("List() = (%+v, %v), want 2 entries", list, err)
	}

	// Delete propagates to reader without recreating it.
	if err := writer.Delete("ro-monitor"); err != nil {
		t.Fatalf("Delete: %v", err)
	}
	if err := writer.Delete("ro-monitor"); !errors.Is(err, ErrNotFound) {
		t.Fatalf("second Delete err = %v, want ErrNotFound", err)
	}
	if _, ok, err := reader.Authenticate(viewerTok); err != nil || ok {
		t.Fatalf("deleted token still authenticated: ok=%v err=%v", ok, err)
	}
}
