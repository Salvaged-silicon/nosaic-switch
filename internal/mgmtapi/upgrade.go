/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"os"
	"strings"
	"sync"

	"connectrpc.com/connect"

	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1"
	"github.com/salvaged-silicon/nosaic-switch/internal/upgrade"
)

const defaultMaxUploadBytes = 512 << 20 // 512 MiB

// UpgradeDeps configures UpgradeService and the streaming image upload handler.
type UpgradeDeps struct {
	OpenDisk       func() (upgrade.Disk, error)
	HealthCheck    func() error
	UploadTempDir  string
	MaxUploadBytes int64
}

// UpgradeHandler implements mgmtv1connect.UpgradeServiceHandler and the raw
// HTTP PUT /v1/upgrade/image endpoint.
type UpgradeHandler struct {
	deps UpgradeDeps
	mu   sync.Mutex
}

// NewUpgradeHandler returns an UpgradeHandler backed by deps.
func NewUpgradeHandler(deps UpgradeDeps) *UpgradeHandler {
	if deps.OpenDisk == nil {
		deps.OpenDisk = upgrade.Local
	}
	if deps.MaxUploadBytes <= 0 {
		deps.MaxUploadBytes = defaultMaxUploadBytes
	}
	return &UpgradeHandler{deps: deps}
}

func classifyUpgradeErr(err error) error {
	if err == nil {
		return nil
	}
	switch {
	case errors.Is(err, upgrade.ErrNotSquashfs),
		errors.Is(err, upgrade.ErrUnknownSlot),
		errors.Is(err, upgrade.ErrImageTooLarge):
		return fmt.Errorf("%v: %w", err, ErrInvalidArgument)
	case errors.Is(err, upgrade.ErrNoTrial),
		errors.Is(err, upgrade.ErrActiveSlot):
		return fmt.Errorf("%v: %w", err, ErrFailedPrecondition)
	}
	return err
}

func (h *UpgradeHandler) GetUpgradeStatus(
	_ context.Context,
	_ *connect.Request[mgmtv1.GetUpgradeStatusRequest],
) (*connect.Response[mgmtv1.GetUpgradeStatusResponse], error) {
	d, err := h.deps.OpenDisk()
	if err != nil {
		return nil, ToConnectError(err)
	}
	st, err := upgrade.Status(d)
	if err != nil {
		return nil, ToConnectError(err)
	}
	inactive, err := upgrade.Inactive(d)
	if err != nil {
		// Fall back to the opposite of active if inactive cannot be inferred.
		if st.Active == "a" {
			inactive = "b"
		} else {
			inactive = "a"
		}
	}
	return connect.NewResponse(&mgmtv1.GetUpgradeStatusResponse{
		ActiveSlot:   st.Active,
		InactiveSlot: inactive,
		TrialSlot:    st.Trial,
		Tries:        int32(st.Tries),
	}), nil
}

func (h *UpgradeHandler) CommitUpgrade(
	_ context.Context,
	_ *connect.Request[mgmtv1.CommitUpgradeRequest],
) (*connect.Response[mgmtv1.CommitUpgradeResponse], error) {
	h.mu.Lock()
	defer h.mu.Unlock()

	d, err := h.deps.OpenDisk()
	if err != nil {
		return nil, ToConnectError(err)
	}
	slot, err := upgrade.Commit(d)
	if err != nil {
		return nil, ToConnectError(classifyUpgradeErr(err))
	}
	return connect.NewResponse(&mgmtv1.CommitUpgradeResponse{CommittedSlot: slot}), nil
}

func (h *UpgradeHandler) ConfirmUpgrade(
	_ context.Context,
	_ *connect.Request[mgmtv1.ConfirmUpgradeRequest],
) (*connect.Response[mgmtv1.ConfirmUpgradeResponse], error) {
	h.mu.Lock()
	defer h.mu.Unlock()

	d, err := h.deps.OpenDisk()
	if err != nil {
		return nil, ToConnectError(err)
	}
	st, err := upgrade.Status(d)
	if err != nil {
		return nil, ToConnectError(err)
	}
	if st.Trial == "" {
		return connect.NewResponse(&mgmtv1.ConfirmUpgradeResponse{
			Confirmed: false,
			Healthy:   true,
			Detail:    "no trial slot pending",
		}), nil
	}
	if h.deps.HealthCheck != nil {
		if herr := h.deps.HealthCheck(); herr != nil {
			return connect.NewResponse(&mgmtv1.ConfirmUpgradeResponse{
				Confirmed: false,
				Healthy:   false,
				Detail:    herr.Error(),
			}), nil
		}
	}
	slot, err := upgrade.Commit(d)
	if err != nil {
		return nil, ToConnectError(classifyUpgradeErr(err))
	}
	return connect.NewResponse(&mgmtv1.ConfirmUpgradeResponse{
		Confirmed:     true,
		Healthy:       true,
		CommittedSlot: slot,
		Detail:        fmt.Sprintf("committed trial slot %s", slot),
	}), nil
}

// UploadHandler returns a raw http.Handler for `PUT /v1/upgrade/image`.
// Must be mounted with Server.Handle() so admin authentication is enforced.
//
// Streams the request body into a temporary file (bounded by MaxUploadBytes)
// and installs it into the inactive slot (or `?slot=a|b`, which upgrade.Install
// still refuses if it names the active slot).
func (h *UpgradeHandler) UploadHandler() http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		h.mu.Lock()
		defer h.mu.Unlock()

		d, err := h.deps.OpenDisk()
		if err != nil {
			writeHTTPError(w, ToConnectError(err))
			return
		}
		slot := strings.TrimSpace(r.URL.Query().Get("slot"))
		if slot == "" {
			slot, err = upgrade.Inactive(d)
			if err != nil {
				writeHTTPError(w, ToConnectError(err))
				return
			}
		} else if slot != "a" && slot != "b" {
			writeHTTPError(w, ToConnectError(fmt.Errorf("unknown slot %q: slots are a and b: %w", slot, ErrInvalidArgument)))
			return
		}

		// Check active-slot refusal before buffering up to MaxUploadBytes
		// (default 512 MiB) into a temporary file, failing closed if the slot
		// state itself cannot be read.
		st, serr := upgrade.Status(d)
		if serr != nil {
			writeHTTPError(w, ToConnectError(classifyUpgradeErr(serr)))
			return
		}
		if st.Active == slot {
			writeHTTPError(w, ToConnectError(fmt.Errorf("slot %s is currently active; refusing to overwrite the running slot: %w", slot, ErrFailedPrecondition)))
			return
		}

		tmp, err := os.CreateTemp(h.deps.UploadTempDir, "nosaic-upgrade-*.sqsh")
		if err != nil {
			writeHTTPError(w, ToConnectError(err))
			return
		}
		tmpPath := tmp.Name()
		defer os.Remove(tmpPath)

		limited := io.LimitReader(r.Body, h.deps.MaxUploadBytes+1)
		n, err := io.Copy(tmp, limited)
		if err != nil {
			tmp.Close()
			writeHTTPError(w, ToConnectError(err))
			return
		}
		if err := tmp.Close(); err != nil {
			writeHTTPError(w, ToConnectError(err))
			return
		}
		if n == 0 {
			writeHTTPError(w, ToConnectError(fmt.Errorf("empty image body: %w", ErrInvalidArgument)))
			return
		}
		if n > h.deps.MaxUploadBytes {
			// Signal Connection: close before returning 413 so HTTP/1.1
			// keep-alive clients/proxies read the JSON error cleanly instead
			// of hitting a reset on the unread request remainder.
			w.Header().Set("Connection", "close")
			w.Header().Set("Content-Type", "application/json")
			w.WriteHeader(http.StatusRequestEntityTooLarge)
			_, _ = fmt.Fprintf(w, `{"error":"image exceeds maximum upload size (%d bytes)"}`+"\n", h.deps.MaxUploadBytes)
			return
		}

		if err := upgrade.Install(d, slot, tmpPath); err != nil {
			writeHTTPError(w, ToConnectError(classifyUpgradeErr(err)))
			return
		}

		w.Header().Set("Content-Type", "application/json")
		w.WriteHeader(http.StatusOK)
		_ = json.NewEncoder(w).Encode(map[string]any{
			"ok":    true,
			"slot":  slot,
			"bytes": n,
		})
	})
}
