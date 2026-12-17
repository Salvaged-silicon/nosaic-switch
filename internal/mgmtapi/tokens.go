/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"syscall"
	"time"
)

// DefaultTokensPath lives under /mnt/data/secrets so API credentials survive
// reboots and A/B slot upgrades (matching SSH key persistence) and never leak
// into network.conf or local.conf.
const DefaultTokensPath = "/mnt/data/secrets/api/tokens"

// Role scopes what an authenticated API caller may invoke.
type Role string

const (
	RoleViewer Role = "viewer"
	RoleAdmin  Role = "admin"
)

// ValidRole reports whether r is a recognised API role.
func ValidRole(r Role) bool {
	return r == RoleViewer || r == RoleAdmin
}

// TokenRecord is one persisted bearer token (salted hash only; plaintext is
// returned once on creation and never stored).
type TokenRecord struct {
	Name      string    `json:"name"`
	Role      Role      `json:"role"`
	Salt      string    `json:"salt"`
	Hash      string    `json:"hash"`
	CreatedAt time.Time `json:"created_at"`
}

// TokenInfo is the non-secret view of a TokenRecord for listing.
type TokenInfo struct {
	Name      string
	Role      Role
	CreatedAt time.Time
}

type tokenFile struct {
	Tokens []TokenRecord `json:"tokens"`
}

// TokenStore manages salted-hash bearer tokens in a mode-0600 JSON file and
// reloads automatically when the file changes on disk so `nosaic api token
// add|del` takes effect without restarting the listener.
type TokenStore struct {
	path string

	mu      sync.Mutex
	loaded  bool
	modTime time.Time
	size    int64
	records []TokenRecord
}

// NewTokenStore returns a store backed by path (defaults to DefaultTokensPath).
func NewTokenStore(path string) *TokenStore {
	if path == "" {
		path = DefaultTokensPath
	}
	return &TokenStore{path: path}
}

// Path returns the backing file path.
func (s *TokenStore) Path() string { return s.path }

func (s *TokenStore) reloadLocked() error {
	fi, err := os.Stat(s.path)
	if os.IsNotExist(err) {
		s.loaded = true
		s.modTime = time.Time{}
		s.size = 0
		s.records = nil
		return nil
	}
	if err != nil {
		return err
	}
	if s.loaded && fi.ModTime().Equal(s.modTime) && fi.Size() == s.size {
		return nil
	}
	raw, err := os.ReadFile(s.path)
	if err != nil {
		return err
	}
	var tf tokenFile
	if len(strings.TrimSpace(string(raw))) > 0 {
		if err := json.Unmarshal(raw, &tf); err != nil {
			return fmt.Errorf("parsing %s: %w", s.path, err)
		}
	}
	s.loaded = true
	s.modTime = fi.ModTime()
	s.size = fi.Size()
	s.records = tf.Tokens
	return nil
}

func (s *TokenStore) saveLocked() error {
	if err := os.MkdirAll(filepath.Dir(s.path), 0o700); err != nil {
		return err
	}
	data, err := json.MarshalIndent(tokenFile{Tokens: s.records}, "", "  ")
	if err != nil {
		return err
	}
	data = append(data, '\n')

	tmp := s.path + ".new"
	f, err := os.OpenFile(tmp, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, 0o600)
	if err != nil {
		return err
	}
	if _, err := f.Write(data); err != nil {
		f.Close()
		os.Remove(tmp)
		return err
	}
	if err := f.Sync(); err != nil {
		f.Close()
		os.Remove(tmp)
		return err
	}
	if err := f.Close(); err != nil {
		os.Remove(tmp)
		return err
	}
	if err := os.Rename(tmp, s.path); err != nil {
		os.Remove(tmp)
		return err
	}
	if fi, err := os.Stat(s.path); err == nil {
		s.loaded = true
		s.modTime = fi.ModTime()
		s.size = fi.Size()
	}
	return nil
}

func hashToken(saltHex, secret string) string {
	h := sha256.New()
	h.Write([]byte(saltHex))
	h.Write([]byte(":"))
	h.Write([]byte(secret))
	return hex.EncodeToString(h.Sum(nil))
}

// lockFile acquires an exclusive cross-process flock on a stable sidecar lock
// file (s.path + ".lock"). Flocking a sidecar rather than s.path itself keeps
// the lock valid across saveLocked()'s atomic os.Rename().
func (s *TokenStore) lockFile() (func(), error) {
	if err := os.MkdirAll(filepath.Dir(s.path), 0o700); err != nil {
		return nil, err
	}
	f, err := os.OpenFile(s.path+".lock", os.O_CREATE|os.O_RDWR, 0o600)
	if err != nil {
		return nil, err
	}
	for {
		err = syscall.Flock(int(f.Fd()), syscall.LOCK_EX)
		if err == syscall.EINTR {
			continue
		}
		if err != nil {
			f.Close()
			return nil, fmt.Errorf("locking %s: %w", s.path+".lock", err)
		}
		break
	}
	return func() {
		_ = syscall.Flock(int(f.Fd()), syscall.LOCK_UN)
		_ = f.Close()
	}, nil
}

// Add generates a new high-entropy bearer token, stores its salted hash, and
// returns the plaintext token once.
func (s *TokenStore) Add(name string, role Role) (string, TokenInfo, error) {
	name = strings.TrimSpace(name)
	if name == "" || strings.ContainsAny(name, " \t\r\n") {
		return "", TokenInfo{}, fmt.Errorf("token name %q must be non-empty without whitespace: %w", name, ErrInvalidArgument)
	}
	if !ValidRole(role) {
		return "", TokenInfo{}, fmt.Errorf("invalid role %q (expected viewer or admin): %w", role, ErrInvalidArgument)
	}

	var secretBytes [32]byte
	if _, err := rand.Read(secretBytes[:]); err != nil {
		return "", TokenInfo{}, fmt.Errorf("generating token: %w", err)
	}
	var saltBytes [16]byte
	if _, err := rand.Read(saltBytes[:]); err != nil {
		return "", TokenInfo{}, fmt.Errorf("generating salt: %w", err)
	}
	plaintext := "nosaic_" + base64.RawURLEncoding.EncodeToString(secretBytes[:])
	saltHex := hex.EncodeToString(saltBytes[:])

	s.mu.Lock()
	defer s.mu.Unlock()
	unlock, err := s.lockFile()
	if err != nil {
		return "", TokenInfo{}, err
	}
	defer unlock()
	s.loaded = false // force fresh disk read under flock
	if err := s.reloadLocked(); err != nil {
		return "", TokenInfo{}, err
	}
	for _, r := range s.records {
		if r.Name == name {
			return "", TokenInfo{}, fmt.Errorf("token %q already exists: %w", name, ErrInvalidArgument)
		}
	}
	rec := TokenRecord{
		Name:      name,
		Role:      role,
		Salt:      saltHex,
		Hash:      hashToken(saltHex, plaintext),
		CreatedAt: time.Now().UTC(),
	}
	s.records = append(s.records, rec)
	sort.Slice(s.records, func(i, j int) bool { return s.records[i].Name < s.records[j].Name })
	if err := s.saveLocked(); err != nil {
		return "", TokenInfo{}, err
	}
	return plaintext, TokenInfo{Name: rec.Name, Role: rec.Role, CreatedAt: rec.CreatedAt}, nil
}

// Delete removes the named token.
func (s *TokenStore) Delete(name string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	unlock, err := s.lockFile()
	if err != nil {
		return err
	}
	defer unlock()
	s.loaded = false // force fresh disk read under flock
	if err := s.reloadLocked(); err != nil {
		return err
	}
	idx := -1
	for i, r := range s.records {
		if r.Name == name {
			idx = i
			break
		}
	}
	if idx < 0 {
		return fmt.Errorf("token %q: %w", name, ErrNotFound)
	}
	s.records = append(s.records[:idx], s.records[idx+1:]...)
	return s.saveLocked()
}

// List returns non-secret metadata for every configured token.
func (s *TokenStore) List() ([]TokenInfo, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if err := s.reloadLocked(); err != nil {
		return nil, err
	}
	out := make([]TokenInfo, len(s.records))
	for i, r := range s.records {
		out[i] = TokenInfo{Name: r.Name, Role: r.Role, CreatedAt: r.CreatedAt}
	}
	return out, nil
}

// Count returns the number of configured tokens.
func (s *TokenStore) Count() (int, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if err := s.reloadLocked(); err != nil {
		return 0, err
	}
	return len(s.records), nil
}

// Authenticate verifies a bearer token in constant time across all stored
// records.
func (s *TokenStore) Authenticate(secret string) (TokenInfo, bool, error) {
	if secret == "" {
		return TokenInfo{}, false, nil
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if err := s.reloadLocked(); err != nil {
		return TokenInfo{}, false, err
	}
	var matched TokenInfo
	found := false
	for _, r := range s.records {
		want := hashToken(r.Salt, secret)
		if subtle.ConstantTimeCompare([]byte(want), []byte(r.Hash)) == 1 {
			matched = TokenInfo{Name: r.Name, Role: r.Role, CreatedAt: r.CreatedAt}
			found = true
		}
	}
	return matched, found, nil
}
