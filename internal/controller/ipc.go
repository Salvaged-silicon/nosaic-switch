/* SPDX-License-Identifier: Apache-2.0 */

package controller

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"time"

	"github.com/salvaged-silicon/nosaic-switch/internal/frr"
)

// DefaultControlSocket is the local Unix socket path served by `nosaic serve`.
const DefaultControlSocket = "/run/nosaicd.sock"

// ConfigBundle carries network.conf and frr.conf text together.
type ConfigBundle struct {
	NetworkConf string `json:"network_conf"`
	FRRConf     string `json:"frr_conf,omitempty"`
}

// ApplyRequest applies a candidate configuration to Running state.
// If ConfirmSecs > 0, the controller automatically rolls back to the
// pre-apply snapshot unless Confirm() is called before the deadline.
type ApplyRequest struct {
	NetworkConf string `json:"network_conf,omitempty"`
	FRRConf     string `json:"frr_conf,omitempty"`
	ConfirmSecs int    `json:"confirm_secs,omitempty"`
	DryRun      bool   `json:"dry_run,omitempty"`
}

// ApplyResult summarizes an Apply() call.
type ApplyResult struct {
	Warnings     []string  `json:"warnings,omitempty"`
	FRRPlan      []string  `json:"frr_plan,omitempty"`
	ConfirmUntil time.Time `json:"confirm_until,omitempty"`
	Error        string    `json:"error,omitempty"`
}

// Optional deletion hook on SwitchClient for clean rollback of added VLANs.
type vlanDeleter interface {
	DelVLAN(vid int) error
}

// Apply validates and converges a candidate configuration into Running state.
func (c *Controller) Apply(ctx context.Context, req ApplyRequest) (*ApplyResult, error) {
	c.txMu.Lock()
	defer c.txMu.Unlock()

	_, curNetText, _, curFRRText := c.DB.Texts()
	nextCfg := c.DB.Running()
	nextNetText := curNetText
	var warns []string
	if req.NetworkConf != "" {
		nextCfg, warns = ParseNetworkConf(req.NetworkConf)
		nextNetText = req.NetworkConf
	}

	nextFRRText := curFRRText
	var frrPlan []string
	if req.FRRConf != "" {
		nextFRRText = req.FRRConf
		frrPlan = frr.ReloadPlan(curFRRText, req.FRRConf)
	}

	res := &ApplyResult{
		Warnings: warns,
		FRRPlan:  frrPlan,
	}
	if req.DryRun {
		return res, nil
	}

	prevSnap := &confirmSnapshot{
		cfg:     c.DB.Running(),
		netText: curNetText,
		frrText: curFRRText,
	}

	// Cancel any superseded confirm timer before installing the new Running state.
	c.cancelConfirmLocked()

	c.DB.SetRunningText(nextCfg, nextNetText)
	if req.FRRConf != "" {
		c.DB.SetFRRRunning(nextFRRText)
	}

	var errs []error
	if err := c.reconcileWithPruneLocked(ctx, prevSnap.cfg, nextCfg); err != nil {
		errs = append(errs, err)
	}
	if req.FRRConf != "" && c.opts.ApplyFRR != nil {
		if applied, err := c.opts.ApplyFRR(req.FRRConf); err != nil {
			errs = append(errs, fmt.Errorf("frr reload: %w", err))
		} else if len(applied) > 0 {
			res.FRRPlan = applied
		}
	}

	if req.ConfirmSecs > 0 {
		dur := time.Duration(req.ConfirmSecs) * time.Second
		deadline := time.Now().UTC().Add(dur)
		c.confirmSnap = prevSnap
		c.DB.SetConfirmStatus(true, deadline)
		res.ConfirmUntil = deadline
		c.confirmTimer = time.AfterFunc(dur, func() {
			fmt.Fprintf(c.opts.Log, "controller: commit-confirm expired after %ds, rolling back\n", req.ConfirmSecs)
			_ = c.Rollback(context.Background())
		})
	}

	if err := errors.Join(errs...); err != nil {
		res.Error = err.Error()
		return res, err
	}
	return res, nil
}

// Confirm locks in a pending commit-confirm transaction and cancels its timer.
func (c *Controller) Confirm() error {
	c.txMu.Lock()
	defer c.txMu.Unlock()
	if c.confirmTimer == nil {
		return fmt.Errorf("no commit-confirm pending")
	}
	c.cancelConfirmLocked()
	fmt.Fprintf(c.opts.Log, "controller: commit-confirm confirmed\n")
	return nil
}

// Rollback reverts Running state to the pre-confirm snapshot (if a
// commit-confirm is pending) or to Startup state, then reconciles.
func (c *Controller) Rollback(ctx context.Context) error {
	c.txMu.Lock()
	defer c.txMu.Unlock()

	prevRunning := c.DB.Running()
	var targetCfg *Config
	var targetNet, targetFRR string
	if c.confirmSnap != nil {
		targetCfg = c.confirmSnap.cfg.Clone()
		targetNet = c.confirmSnap.netText
		targetFRR = c.confirmSnap.frrText
	} else {
		targetCfg = c.DB.Startup()
		targetNet, _, targetFRR, _ = c.DB.Texts()
	}
	c.cancelConfirmLocked()

	c.DB.SetRunningText(targetCfg, targetNet)
	if targetFRR != "" {
		c.DB.SetFRRRunning(targetFRR)
	}

	var errs []error
	if err := c.reconcileWithPruneLocked(ctx, prevRunning, targetCfg); err != nil {
		errs = append(errs, err)
	}
	if targetFRR != "" && c.opts.ApplyFRR != nil {
		if _, err := c.opts.ApplyFRR(targetFRR); err != nil {
			errs = append(errs, fmt.Errorf("frr rollback: %w", err))
		}
	}
	return errors.Join(errs...)
}

// Save confirms any pending commit-confirm and atomically persists Running
// state to Startup on disk (ConfigPath and FRRConfigPath).
func (c *Controller) Save(ctx context.Context) error {
	_ = ctx
	c.txMu.Lock()
	defer c.txMu.Unlock()

	c.cancelConfirmLocked()
	_, runNet, _, _ := c.DB.Texts()

	if c.opts.ConfigPath != "" {
		if err := atomicWriteFile(c.opts.ConfigPath, []byte(runNet), 0o644); err != nil {
			return fmt.Errorf("save %s: %w", c.opts.ConfigPath, err)
		}
	}
	if c.opts.FRRConfigPath != "" && c.opts.SaveFRR != nil {
		if err := c.opts.SaveFRR(c.opts.FRRConfigPath); err != nil {
			return fmt.Errorf("save %s: %w", c.opts.FRRConfigPath, err)
		}
	}
	c.DB.PromoteRunningToStartup()
	return nil
}

func (c *Controller) cancelConfirmLocked() {
	if c.confirmTimer != nil {
		c.confirmTimer.Stop()
		c.confirmTimer = nil
	}
	c.confirmSnap = nil
	c.DB.SetConfirmStatus(false, time.Time{})
}

func (c *Controller) reconcileWithPruneLocked(ctx context.Context, prevCfg, nextCfg *Config) error {
	var sw SwitchClient
	var closer interface{ Close() error }
	if c.opts.DialSwitch != nil {
		var err error
		sw, closer, err = c.opts.DialSwitch()
		if err == nil && closer != nil {
			defer closer.Close()
		}
	}
	// Prune VLANs that existed in prevCfg and were removed in nextCfg.
	if sw != nil && prevCfg != nil && nextCfg != nil {
		if del, ok := sw.(vlanDeleter); ok {
			keep := map[int]bool{}
			for _, v := range nextCfg.VLANs {
				keep[v] = true
			}
			for _, v := range prevCfg.VLANs {
				if !keep[v] {
					_ = del.DelVLAN(v)
				}
			}
		}
	}
	pid := c.opts.ProbeNosd()
	err := Reconcile(ctx, sw, c.opts.NetOps, nextCfg, c.opts.Log)
	c.DB.MarkConverged(pid, err)
	return err
}

func atomicWriteFile(path string, data []byte, mode os.FileMode) error {
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return err
	}
	if prev, err := os.ReadFile(path); err == nil {
		_ = os.WriteFile(path+".bak", prev, mode)
	}
	tmp := path + ".tmp"
	if err := os.WriteFile(tmp, data, mode); err != nil {
		return err
	}
	if err := os.Rename(tmp, path); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	return nil
}

// Handler returns the HTTP handler used by both the local Unix control socket
// and (in Phase 3) the opt-in REST API.
func (c *Controller) Handler() http.Handler {
	mux := http.NewServeMux()
	mux.HandleFunc("/status", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodGet {
			http.Error(w, "method not allowed", http.StatusMethodNotAllowed)
			return
		}
		writeJSON(w, http.StatusOK, c.DB.Status())
	})
	mux.HandleFunc("/config/running", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodGet {
			http.Error(w, "method not allowed", http.StatusMethodNotAllowed)
			return
		}
		_, runNet, _, runFRR := c.DB.Texts()
		writeJSON(w, http.StatusOK, ConfigBundle{NetworkConf: runNet, FRRConf: runFRR})
	})
	mux.HandleFunc("/config/startup", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodGet {
			http.Error(w, "method not allowed", http.StatusMethodNotAllowed)
			return
		}
		startNet, _, startFRR, _ := c.DB.Texts()
		writeJSON(w, http.StatusOK, ConfigBundle{NetworkConf: startNet, FRRConf: startFRR})
	})
	mux.HandleFunc("/config/apply", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			http.Error(w, "method not allowed", http.StatusMethodNotAllowed)
			return
		}
		var req ApplyRequest
		if err := json.NewDecoder(r.Body).Decode(&req); err != nil {
			writeJSON(w, http.StatusBadRequest, map[string]string{"error": err.Error()})
			return
		}
		res, err := c.Apply(r.Context(), req)
		code := http.StatusOK
		if err != nil {
			code = http.StatusInternalServerError
		}
		writeJSON(w, code, res)
	})
	mux.HandleFunc("/config/confirm", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			http.Error(w, "method not allowed", http.StatusMethodNotAllowed)
			return
		}
		if err := c.Confirm(); err != nil {
			writeJSON(w, http.StatusBadRequest, map[string]string{"error": err.Error()})
			return
		}
		writeJSON(w, http.StatusOK, map[string]bool{"ok": true})
	})
	mux.HandleFunc("/config/rollback", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			http.Error(w, "method not allowed", http.StatusMethodNotAllowed)
			return
		}
		if err := c.Rollback(r.Context()); err != nil {
			writeJSON(w, http.StatusInternalServerError, map[string]string{"error": err.Error()})
			return
		}
		writeJSON(w, http.StatusOK, map[string]bool{"ok": true})
	})
	mux.HandleFunc("/config/save", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			http.Error(w, "method not allowed", http.StatusMethodNotAllowed)
			return
		}
		if err := c.Save(r.Context()); err != nil {
			writeJSON(w, http.StatusInternalServerError, map[string]string{"error": err.Error()})
			return
		}
		writeJSON(w, http.StatusOK, map[string]bool{"ok": true})
	})
	return mux
}

func writeJSON(w http.ResponseWriter, status int, v any) {
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(status)
	_ = json.NewEncoder(w).Encode(v)
}

// ServeUnix listens on a Unix domain socket and serves the controller API
// until ctx is cancelled.
func (c *Controller) ServeUnix(ctx context.Context, sockPath string) error {
	if sockPath == "" {
		sockPath = DefaultControlSocket
	}
	if err := os.MkdirAll(filepath.Dir(sockPath), 0o755); err != nil {
		return err
	}
	_ = os.Remove(sockPath)
	ln, err := net.Listen("unix", sockPath)
	if err != nil {
		return fmt.Errorf("listen %s: %w", sockPath, err)
	}
	_ = os.Chmod(sockPath, 0o660)

	srv := &http.Server{Handler: c.Handler()}
	go func() {
		<-ctx.Done()
		shutCtx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
		defer cancel()
		_ = srv.Shutdown(shutCtx)
		_ = os.Remove(sockPath)
	}()

	err = srv.Serve(ln)
	if errors.Is(err, http.ErrServerClosed) {
		return nil
	}
	return err
}
