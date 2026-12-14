/* SPDX-License-Identifier: Apache-2.0 */

package controller

import (
	"sync"
	"time"
)

// Status summarizes the embedded StateDB and reconciler state.
type Status struct {
	Converged       bool      `json:"converged"`
	LastApplied     time.Time `json:"last_applied,omitempty"`
	LastNosdPID     int       `json:"last_nosd_pid"`
	Reconciles      int       `json:"reconciles"`
	Revision        int       `json:"revision"`
	LastError       string    `json:"last_error,omitempty"`
	ConfirmPending  bool      `json:"confirm_pending,omitempty"`
	ConfirmDeadline time.Time `json:"confirm_deadline,omitempty"`
}

// StateDB is the controller's in-process, thread-safe configuration store
// separating Startup (persisted on flash) from Running (active desired state).
type StateDB struct {
	mu              sync.RWMutex
	startup         *Config
	running         *Config
	startupText     string
	runningText     string
	frrStartup      string
	frrRunning      string
	converged       bool
	lastApplied     time.Time
	lastNosdPID     int
	reconciles      int
	revision        int
	lastError       string
	confirmPending  bool
	confirmDeadline time.Time
}

// NewStateDB creates an empty StateDB.
func NewStateDB() *StateDB {
	return &StateDB{
		startup: &Config{},
		running: &Config{},
	}
}

// LoadStartup sets both Startup and Running from the loaded disk config.
func (db *StateDB) LoadStartup(cfg *Config) {
	db.mu.Lock()
	defer db.mu.Unlock()
	db.startup = cfg.Clone()
	db.running = cfg.Clone()
	db.revision++
}

// Startup returns an isolated copy of the Startup configuration.
func (db *StateDB) Startup() *Config {
	db.mu.RLock()
	defer db.mu.RUnlock()
	return db.startup.Clone()
}

// Running returns an isolated copy of the Running (desired) configuration.
func (db *StateDB) Running() *Config {
	db.mu.RLock()
	defer db.mu.RUnlock()
	return db.running.Clone()
}

// SetRunning updates the Running configuration without touching Startup.
func (db *StateDB) SetRunning(cfg *Config) {
	db.mu.Lock()
	defer db.mu.Unlock()
	db.running = cfg.Clone()
	db.revision++
}

// MarkConverged records the outcome of a reconciliation pass.
func (db *StateDB) MarkConverged(nosdPID int, err error) {
	db.mu.Lock()
	defer db.mu.Unlock()
	db.reconciles++
	db.lastApplied = time.Now().UTC()
	if nosdPID > 0 {
		db.lastNosdPID = nosdPID
	}
	if err != nil {
		db.converged = false
		db.lastError = err.Error()
	} else {
		db.converged = true
		db.lastError = ""
	}
}

// LoadStartupText records both the parsed Config and raw startup text.
func (db *StateDB) LoadStartupText(cfg *Config, text string) {
	db.mu.Lock()
	defer db.mu.Unlock()
	db.startup = cfg.Clone()
	db.running = cfg.Clone()
	db.startupText = text
	db.runningText = text
	db.revision++
}

// LoadFRRStartup records initial FRR config text for Startup and Running.
func (db *StateDB) LoadFRRStartup(text string) {
	db.mu.Lock()
	defer db.mu.Unlock()
	db.frrStartup = text
	db.frrRunning = text
}

// SetRunningText updates Running config and its raw text without touching Startup.
func (db *StateDB) SetRunningText(cfg *Config, text string) {
	db.mu.Lock()
	defer db.mu.Unlock()
	db.running = cfg.Clone()
	db.runningText = text
	db.revision++
}

// SetFRRRunning updates the tracked Running FRR config text.
func (db *StateDB) SetFRRRunning(text string) {
	db.mu.Lock()
	defer db.mu.Unlock()
	db.frrRunning = text
	db.revision++
}

// Texts returns copies of (startupNet, runningNet, startupFRR, runningFRR).
func (db *StateDB) Texts() (startupNet, runningNet, startupFRR, runningFRR string) {
	db.mu.RLock()
	defer db.mu.RUnlock()
	return db.startupText, db.runningText, db.frrStartup, db.frrRunning
}

// PromoteRunningToStartup copies Running state to Startup after a save.
func (db *StateDB) PromoteRunningToStartup() {
	db.mu.Lock()
	defer db.mu.Unlock()
	db.startup = db.running.Clone()
	db.startupText = db.runningText
	db.frrStartup = db.frrRunning
}

// SetConfirmStatus updates the pending commit-confirm metadata.
func (db *StateDB) SetConfirmStatus(pending bool, deadline time.Time) {
	db.mu.Lock()
	defer db.mu.Unlock()
	db.confirmPending = pending
	db.confirmDeadline = deadline
}

// Status returns a point-in-time snapshot of controller health.
func (db *StateDB) Status() Status {
	db.mu.RLock()
	defer db.mu.RUnlock()
	return Status{
		Converged:       db.converged,
		LastApplied:     db.lastApplied,
		LastNosdPID:     db.lastNosdPID,
		Reconciles:      db.reconciles,
		Revision:        db.revision,
		LastError:       db.lastError,
		ConfirmPending:  db.confirmPending,
		ConfirmDeadline: db.confirmDeadline,
	}
}
