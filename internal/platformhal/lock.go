/* SPDX-License-Identifier: Apache-2.0 */

package platformhal

import (
	"fmt"
	"os"
	"path/filepath"
	"sync"
	"syscall"
)

// DefaultLockPath serializes hardware/I2C/SCD transactions across processes
// (notably `nosaic platform thermal` and `nosaic api run`) so concurrent API
// sensor/transceiver reads never interleave with the cooling loop.
const DefaultLockPath = "/run/nosaic-platform.lock"

var inProcMu sync.Mutex

func resolveLockPath(path string) string {
	if path != "" {
		return path
	}
	if env := os.Getenv("NOSAIC_PLATFORM_LOCK"); env != "" {
		return env
	}
	return DefaultLockPath
}

// WithLock runs fn while holding both an in-process mutex and an exclusive
// cross-process flock on path (defaults to DefaultLockPath).
func WithLock(path string, fn func() error) error {
	p := resolveLockPath(path)

	inProcMu.Lock()
	defer inProcMu.Unlock()

	if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
		return fmt.Errorf("creating platform lock dir: %w", err)
	}
	f, err := os.OpenFile(p, os.O_CREATE|os.O_RDWR, 0o600)
	if err != nil {
		return fmt.Errorf("opening platform lock %s: %w", p, err)
	}
	defer f.Close()

	for {
		err = syscall.Flock(int(f.Fd()), syscall.LOCK_EX)
		if err == syscall.EINTR {
			continue
		}
		if err != nil {
			return fmt.Errorf("locking %s: %w", p, err)
		}
		break
	}
	defer func() { _ = syscall.Flock(int(f.Fd()), syscall.LOCK_UN) }()

	return fn()
}

// WithLockBestEffort acquires the cross-process flock when the lock file is
// accessible, falling back to in-process serialization alone if the lock file
// cannot be opened (e.g. non-root unit tests). Used by the thermal loop so a
// filesystem permission error can never prevent cooling a switch.
func WithLockBestEffort(path string, fn func() error) error {
	p := resolveLockPath(path)

	inProcMu.Lock()
	defer inProcMu.Unlock()

	f, err := os.OpenFile(p, os.O_CREATE|os.O_RDWR, 0o600)
	if err == nil {
		defer f.Close()
		for {
			lerr := syscall.Flock(int(f.Fd()), syscall.LOCK_EX)
			if lerr == syscall.EINTR {
				continue
			}
			if lerr == nil {
				defer func() { _ = syscall.Flock(int(f.Fd()), syscall.LOCK_UN) }()
			}
			break
		}
	}
	return fn()
}
