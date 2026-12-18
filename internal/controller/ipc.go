/* SPDX-License-Identifier: Apache-2.0 */

package controller

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"net/http"
	"net/netip"
	"os"
	"path/filepath"
	"time"

	"github.com/salvaged-silicon/nosaic-switch/internal/frr"
)

// DefaultControlSocket is the local Unix socket path served by `nosaic serve`.
const DefaultControlSocket = "/run/nosaicd.sock"

// ErrPrecondition indicates a transactional precondition failure (such as
// saving or re-applying with a commit-confirm already pending, or confirming
// when none is pending). Preserved across /run/nosaicd.sock via HTTP 412.
var ErrPrecondition = errors.New("precondition failed")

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

// Optional deletion hooks on SwitchClient and NetOps for full pruning on
// Apply/Rollback so removed resources never linger stale on the switch.
type vlanDeleter interface{ DelVLAN(vid int) error }
type sviDeleter interface{ DelSVI(vid int) error }
type lagDeleter interface{ DelLAG(name string) error }
type gatewayDeleter interface {
	DelVirtualGateway(svi string, prefix netip.Prefix) error
}
type vniDeleter interface{ DelVNI(vni int) error }
type routeDeleter interface{ DelRoute(rc RouteConfig) error }

// Apply validates and converges a candidate configuration into Running state.
func (c *Controller) Apply(ctx context.Context, req ApplyRequest) (*ApplyResult, error) {
	c.txMu.Lock()
	defer c.txMu.Unlock()

	if !req.DryRun && req.ConfirmSecs > 0 && c.confirmTimer != nil {
		err := fmt.Errorf("a commit-confirm is already pending; run confirm or rollback first: %w", ErrPrecondition)
		return &ApplyResult{Error: err.Error()}, err
	}

	_, curNetText, _, curFRRText := c.DB.Texts()
	nextCfg := c.DB.Running()
	nextNetText := curNetText
	var warns []string
	if req.NetworkConf != "" {
		nextCfg, warns = ParseNetworkConf(req.NetworkConf)
		nextNetText = req.NetworkConf
	}

	res := &ApplyResult{Warnings: warns}
	if req.DryRun {
		if req.FRRConf != "" {
			baseFRR := curFRRText
			if c.opts.ReadFRR != nil {
				if live, err := c.opts.ReadFRR(); err == nil && live != "" {
					baseFRR = live
				}
			}
			res.FRRPlan = frr.ReloadPlan(baseFRR, req.FRRConf)
		}
		return res, nil
	}

	prevSnap := &confirmSnapshot{
		cfg:     c.DB.Running(),
		netText: curNetText,
		frrText: curFRRText,
	}

	c.DB.SetRunningText(nextCfg, nextNetText)
	if req.FRRConf != "" {
		c.DB.SetFRRRunning(req.FRRConf)
	}

	var errs []error
	if err := c.reconcileWithPruneLocked(ctx, prevSnap.cfg, nextCfg); err != nil {
		errs = append(errs, err)
	}
	if req.FRRConf != "" && c.opts.ApplyFRR != nil {
		applied, err := c.opts.ApplyFRR(req.FRRConf)
		// Always report the actual applied delta (even when empty) so callers
		// never see a stale pre-computed plan from a mismatched baseline.
		res.FRRPlan = applied
		if err != nil {
			errs = append(errs, fmt.Errorf("frr reload: %w", err))
		}
	}

	if req.ConfirmSecs > 0 {
		dur := time.Duration(req.ConfirmSecs) * time.Second
		deadline := time.Now().UTC().Add(dur)
		c.confirmToken++
		tok := c.confirmToken
		c.confirmSnap = prevSnap
		c.DB.SetConfirmStatus(true, deadline)
		res.ConfirmUntil = deadline
		c.confirmTimer = time.AfterFunc(dur, func() {
			c.rollbackIfToken(context.Background(), tok, req.ConfirmSecs)
		})
	}

	if err := errors.Join(errs...); err != nil {
		res.Error = err.Error()
		return res, err
	}
	return res, nil
}

// rollbackIfToken fires from the commit-confirm timer goroutine and is a
// guaranteed no-op if Confirm() or an explicit Rollback() already invalidated
// tok (eliminating the time.Timer.Stop() race).
func (c *Controller) rollbackIfToken(ctx context.Context, tok uint64, secs int) {
	c.txMu.Lock()
	defer c.txMu.Unlock()
	if c.confirmToken != tok || c.confirmSnap == nil {
		return
	}
	fmt.Fprintf(c.opts.Log, "controller: commit-confirm expired after %ds, rolling back\n", secs)
	_ = c.rollbackLocked(ctx)
}

// Confirm locks in a pending commit-confirm transaction and invalidates its timer.
func (c *Controller) Confirm() error {
	c.txMu.Lock()
	defer c.txMu.Unlock()
	if c.confirmTimer == nil {
		return fmt.Errorf("no commit-confirm pending: %w", ErrPrecondition)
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
	return c.rollbackLocked(ctx)
}

func (c *Controller) rollbackLocked(ctx context.Context) error {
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

// Save atomically persists Running state to Startup on disk (ConfigPath and
// FRRConfigPath). Refuses to run while a commit-confirm is still pending so an
// unrelated save cannot silently finalize an unverified change.
func (c *Controller) Save(ctx context.Context) error {
	_ = ctx
	c.txMu.Lock()
	defer c.txMu.Unlock()

	if c.confirmTimer != nil {
		return fmt.Errorf("cannot save while a commit-confirm is pending; run confirm or rollback first: %w", ErrPrecondition)
	}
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
	c.confirmToken++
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
	pid := c.opts.ProbeNosd()
	if c.opts.DialSwitch != nil {
		var err error
		sw, closer, err = c.opts.DialSwitch()
		if err != nil {
			dialErr := fmt.Errorf("dial nosd: %w", err)
			fmt.Fprintf(c.opts.Log, "controller: %v\n", dialErr)
			c.DB.MarkConverged(pid, dialErr)
			return dialErr
		}
		if closer != nil {
			defer closer.Close()
		}
	}
	pruneRemoved(sw, c.opts.NetOps, prevCfg, nextCfg)
	err := c.reconcileConfig(ctx, sw, prevCfg, nextCfg)
	c.DB.MarkConverged(pid, err)
	return err
}

// pruneRemoved deletes resources present in prevCfg that are absent in nextCfg
// (VNIs, gateways, switchport memberships, SVIs, LAGs, VLANs, and Linux routes)
// so Apply and Rollback converge to the exact target state.
func pruneRemoved(sw SwitchClient, netOps NetOps, prevCfg, nextCfg *Config) {
	if prevCfg == nil || nextCfg == nil {
		return
	}
	if sw != nil {
		// 1. Removed VXLAN VNIs.
		if del, ok := sw.(vniDeleter); ok {
			keep := map[int]bool{}
			for _, v := range nextCfg.VXLANVNIs {
				keep[v.VNI] = true
			}
			for _, v := range prevCfg.VXLANVNIs {
				if !keep[v.VNI] {
					_ = del.DelVNI(v.VNI)
				}
			}
		}
		// 2. Removed virtual gateways.
		if del, ok := sw.(gatewayDeleter); ok {
			keep := map[string]bool{}
			for _, g := range nextCfg.Gateways {
				keep[g.SVI+"|"+g.Prefix] = true
			}
			for _, g := range prevCfg.Gateways {
				if !keep[g.SVI+"|"+g.Prefix] {
					if pfx, err := netip.ParsePrefix(g.Prefix); err == nil {
						_ = del.DelVirtualGateway(g.SVI, pfx)
					}
				}
			}
		}
		// 3. Switchports removed entirely from nextCfg -> strip memberships.
		keepSP := map[string]bool{}
		for _, sp := range nextCfg.Switchports {
			keepSP[sp.Port] = true
		}
		for _, sp := range prevCfg.Switchports {
			if !keepSP[sp.Port] {
				_ = applySwitchport(sw, SwitchportConfig{Port: sp.Port, Mode: "none"})
			}
		}
		// 4. Removed SVIs (must be removed before their VLANs).
		if del, ok := sw.(sviDeleter); ok {
			keep := map[int]bool{}
			for _, v := range nextCfg.SVIs {
				keep[v] = true
			}
			for _, v := range prevCfg.SVIs {
				if !keep[v] {
					_ = del.DelSVI(v)
				}
			}
		}
		// 5. Removed LAGs.
		if del, ok := sw.(lagDeleter); ok {
			keep := map[string]bool{}
			for _, g := range nextCfg.LAGs {
				keep[g.Name] = true
			}
			for _, g := range prevCfg.LAGs {
				if !keep[g.Name] {
					_ = del.DelLAG(g.Name)
				}
			}
		}
		// 6. Removed VLANs.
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
	// 7. Removed Linux static routes.
	if netOps != nil {
		if del, ok := netOps.(routeDeleter); ok {
			keep := map[RouteConfig]bool{}
			for _, r := range nextCfg.Routes {
				keep[r] = true
			}
			for _, r := range prevCfg.Routes {
				if !keep[r] {
					_ = del.DelRoute(r)
				}
			}
		}
	}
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
// and any future remote API frontend.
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
			if errors.Is(err, ErrPrecondition) {
				code = http.StatusPreconditionFailed
			} else {
				code = http.StatusInternalServerError
			}
		}
		writeJSON(w, code, res)
	})
	mux.HandleFunc("/config/confirm", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			http.Error(w, "method not allowed", http.StatusMethodNotAllowed)
			return
		}
		if err := c.Confirm(); err != nil {
			code := http.StatusBadRequest
			if errors.Is(err, ErrPrecondition) {
				code = http.StatusPreconditionFailed
			}
			writeJSON(w, code, map[string]string{"error": err.Error()})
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
			code := http.StatusInternalServerError
			if errors.Is(err, ErrPrecondition) {
				code = http.StatusPreconditionFailed
			}
			writeJSON(w, code, map[string]string{"error": err.Error()})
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
			code := http.StatusInternalServerError
			if errors.Is(err, ErrPrecondition) {
				code = http.StatusPreconditionFailed
			}
			writeJSON(w, code, map[string]string{"error": err.Error()})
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
