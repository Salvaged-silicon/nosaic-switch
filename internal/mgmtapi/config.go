/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"

	"connectrpc.com/connect"
	"google.golang.org/protobuf/types/known/timestamppb"

	"github.com/salvaged-silicon/nosaic-switch/internal/config"
	"github.com/salvaged-silicon/nosaic-switch/internal/controller"
	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

// ConfigBundleReader reads Running and Startup config bundles from `nosaic
// serve` (/run/nosaicd.sock). Implemented by *controller.Client.
type ConfigBundleReader interface {
	Running() (controller.ConfigBundle, error)
	Startup() (controller.ConfigBundle, error)
}

// ConfigMutator performs transactional Running/Startup config operations via
// `nosaic serve` (/run/nosaicd.sock). Implemented by *controller.Client.
type ConfigMutator interface {
	Apply(req controller.ApplyRequest) (controller.ApplyResult, error)
	Confirm() error
	Rollback() error
	Save() error
}

// ConfigDeps configures ConfigService's backing stores.
type ConfigDeps struct {
	LoadConfig         func() (*config.Config, error)
	SetSetting         func(name string, value *string) error
	Controller         ConfigBundleReader
	StartupNetworkPath string
	ImageNetworkPath   string
	StartupFRRPath     string
	Log                io.Writer
}

// ConfigHandler implements mgmtv1connect.ConfigServiceHandler.
type ConfigHandler struct {
	deps ConfigDeps
}

// NewConfigHandler returns a ConfigService handler backed by deps.
func NewConfigHandler(deps ConfigDeps) *ConfigHandler {
	if deps.LoadConfig == nil {
		deps.LoadConfig = config.Load
	}
	if deps.SetSetting == nil {
		deps.SetSetting = config.Set
	}
	if deps.StartupNetworkPath == "" {
		deps.StartupNetworkPath = filepath.Join(config.SiteDir, "network.conf")
	}
	if deps.ImageNetworkPath == "" {
		deps.ImageNetworkPath = filepath.Join(config.ImageDir, "network.conf")
	}
	if deps.StartupFRRPath == "" {
		deps.StartupFRRPath = filepath.Join(config.SiteDir, "frr.conf")
	}
	if deps.Log == nil {
		deps.Log = os.Stderr
	}
	return &ConfigHandler{deps: deps}
}

func (h *ConfigHandler) ListSettings(
	_ context.Context,
	req *connect.Request[mgmtv1.ListSettingsRequest],
) (*connect.Response[mgmtv1.ListSettingsResponse], error) {
	cfg, err := h.deps.LoadConfig()
	if err != nil {
		return nil, ToConnectError(err)
	}
	pattern := strings.TrimSpace(req.Msg.GetPattern())
	if pattern != "" {
		if _, err := filepath.Match(pattern, ""); err != nil {
			return nil, ToConnectError(fmt.Errorf("invalid glob pattern %q: %v: %w", pattern, err, ErrInvalidArgument))
		}
	}
	settings := cfg.Settings()
	out := make([]*mgmtv1.Setting, 0, len(settings))
	for _, s := range settings {
		if pattern != "" {
			ok, _ := filepath.Match(pattern, s.Name)
			if !ok {
				continue
			}
		}
		out = append(out, &mgmtv1.Setting{
			Name:  s.Name,
			Value: s.Value,
			File:  s.File,
			Site:  s.Site,
		})
	}
	return connect.NewResponse(&mgmtv1.ListSettingsResponse{Settings: out}), nil
}

func (h *ConfigHandler) GetSetting(
	_ context.Context,
	req *connect.Request[mgmtv1.GetSettingRequest],
) (*connect.Response[mgmtv1.GetSettingResponse], error) {
	name := strings.TrimSpace(req.Msg.GetName())
	if name == "" {
		return nil, ToConnectError(fmt.Errorf("setting name is required: %w", ErrInvalidArgument))
	}
	cfg, err := h.deps.LoadConfig()
	if err != nil {
		return nil, ToConnectError(err)
	}
	for _, s := range cfg.Settings() {
		if s.Name == name {
			return connect.NewResponse(&mgmtv1.GetSettingResponse{
				Setting: &mgmtv1.Setting{
					Name:  s.Name,
					Value: s.Value,
					File:  s.File,
					Site:  s.Site,
				},
			}), nil
		}
	}
	return nil, ToConnectError(fmt.Errorf("setting %q: %w", name, ErrNotFound))
}

func validateSettingName(name string) error {
	if name == "" || strings.HasPrefix(name, "#") || strings.ContainsAny(name, "=\r\n") {
		return fmt.Errorf("setting name cannot be empty, start with '#', or contain '=' or a newline: %w", ErrInvalidArgument)
	}
	return nil
}

func (h *ConfigHandler) SetSetting(
	_ context.Context,
	req *connect.Request[mgmtv1.SetSettingRequest],
) (*connect.Response[mgmtv1.SetSettingResponse], error) {
	name := strings.TrimSpace(req.Msg.GetName())
	if err := validateSettingName(name); err != nil {
		return nil, ToConnectError(err)
	}
	val := req.Msg.GetValue()
	if strings.ContainsAny(val, "\r\n") {
		return nil, ToConnectError(fmt.Errorf("setting value cannot contain a newline: %w", ErrInvalidArgument))
	}
	if err := h.deps.SetSetting(name, &val); err != nil {
		return nil, ToConnectError(err)
	}
	return connect.NewResponse(&mgmtv1.SetSettingResponse{}), nil
}

func (h *ConfigHandler) UnsetSetting(
	_ context.Context,
	req *connect.Request[mgmtv1.UnsetSettingRequest],
) (*connect.Response[mgmtv1.UnsetSettingResponse], error) {
	name := strings.TrimSpace(req.Msg.GetName())
	if err := validateSettingName(name); err != nil {
		return nil, ToConnectError(err)
	}
	if err := h.deps.SetSetting(name, nil); err != nil {
		return nil, ToConnectError(err)
	}
	return connect.NewResponse(&mgmtv1.UnsetSettingResponse{}), nil
}

func (h *ConfigHandler) mutator() (ConfigMutator, error) {
	if h.deps.Controller == nil {
		return nil, fmt.Errorf("controller is not configured: %w", ErrFailedPrecondition)
	}
	m, ok := h.deps.Controller.(ConfigMutator)
	if !ok {
		return nil, switchapi.Unsupported("config mutations")
	}
	return m, nil
}

func classifyControllerErr(err error) error {
	if err == nil {
		return nil
	}
	if errors.Is(err, controller.ErrPrecondition) {
		return fmt.Errorf("%v: %w", err, ErrFailedPrecondition)
	}
	return err
}

func (h *ConfigHandler) ApplyConfig(
	_ context.Context,
	req *connect.Request[mgmtv1.ApplyConfigRequest],
) (*connect.Response[mgmtv1.ApplyConfigResponse], error) {
	m, err := h.mutator()
	if err != nil {
		return nil, ToConnectError(err)
	}
	if req.Msg.GetConfirmSecs() < 0 {
		return nil, ToConnectError(fmt.Errorf("confirm_secs must be >= 0: %w", ErrInvalidArgument))
	}
	if req.Msg.GetDryRun() && req.Msg.GetConfirmSecs() > 0 {
		return nil, ToConnectError(fmt.Errorf("confirm_secs cannot be set when dry_run is true: %w", ErrInvalidArgument))
	}
	if req.Msg.GetNetworkConf() == "" && req.Msg.GetFrrConf() == "" {
		return nil, ToConnectError(fmt.Errorf("network_conf or frr_conf is required: %w", ErrInvalidArgument))
	}
	res, err := m.Apply(controller.ApplyRequest{
		NetworkConf: req.Msg.GetNetworkConf(),
		FRRConf:     req.Msg.GetFrrConf(),
		DryRun:      req.Msg.GetDryRun(),
		ConfirmSecs: int(req.Msg.GetConfirmSecs()),
	})
	if err != nil {
		return nil, ToConnectError(classifyControllerErr(err))
	}
	out := &mgmtv1.ApplyConfigResponse{
		Warnings: res.Warnings,
		FrrPlan:  res.FRRPlan,
	}
	if !res.ConfirmUntil.IsZero() {
		out.ConfirmUntil = timestamppb.New(res.ConfirmUntil)
	}
	return connect.NewResponse(out), nil
}

func (h *ConfigHandler) ConfirmConfig(
	_ context.Context,
	_ *connect.Request[mgmtv1.ConfirmConfigRequest],
) (*connect.Response[mgmtv1.ConfirmConfigResponse], error) {
	m, err := h.mutator()
	if err != nil {
		return nil, ToConnectError(err)
	}
	if err := m.Confirm(); err != nil {
		return nil, ToConnectError(classifyControllerErr(err))
	}
	return connect.NewResponse(&mgmtv1.ConfirmConfigResponse{}), nil
}

func (h *ConfigHandler) RollbackConfig(
	_ context.Context,
	_ *connect.Request[mgmtv1.RollbackConfigRequest],
) (*connect.Response[mgmtv1.RollbackConfigResponse], error) {
	m, err := h.mutator()
	if err != nil {
		return nil, ToConnectError(err)
	}
	if err := m.Rollback(); err != nil {
		return nil, ToConnectError(classifyControllerErr(err))
	}
	return connect.NewResponse(&mgmtv1.RollbackConfigResponse{}), nil
}

func (h *ConfigHandler) SaveConfig(
	_ context.Context,
	_ *connect.Request[mgmtv1.SaveConfigRequest],
) (*connect.Response[mgmtv1.SaveConfigResponse], error) {
	m, err := h.mutator()
	if err != nil {
		return nil, ToConnectError(err)
	}
	if err := m.Save(); err != nil {
		return nil, ToConnectError(classifyControllerErr(err))
	}
	return connect.NewResponse(&mgmtv1.SaveConfigResponse{}), nil
}

func (h *ConfigHandler) readStartupBundle() (controller.ConfigBundle, error) {
	if h.deps.Controller != nil {
		b, err := h.deps.Controller.Startup()
		if err == nil {
			return b, nil
		}
		fmt.Fprintf(h.deps.Log, "api: controller Startup() failed (%v); falling back to on-disk config\n", err)
	}
	return h.readDiskStartupBundle()
}

func (h *ConfigHandler) readDiskStartupBundle() (controller.ConfigBundle, error) {
	var b controller.ConfigBundle
	if raw, err := os.ReadFile(h.deps.StartupNetworkPath); err == nil {
		b.NetworkConf = string(raw)
	} else if os.IsNotExist(err) {
		if raw2, err2 := os.ReadFile(h.deps.ImageNetworkPath); err2 == nil {
			b.NetworkConf = string(raw2)
		}
	} else {
		return b, err
	}
	if raw, err := os.ReadFile(h.deps.StartupFRRPath); err == nil {
		b.FRRConf = string(raw)
	} else if !os.IsNotExist(err) {
		return b, err
	}
	return b, nil
}

func (h *ConfigHandler) readRunningBundle() (controller.ConfigBundle, error) {
	if h.deps.Controller != nil {
		b, err := h.deps.Controller.Running()
		if err == nil {
			return b, nil
		}
		fmt.Fprintf(h.deps.Log, "api: controller Running() failed (%v); falling back to on-disk config\n", err)
	}
	// Fall back to the on-disk startup bundle when `nosaic serve` is not
	// running (e.g. standalone virt or minimal bring-up).
	return h.readDiskStartupBundle()
}

func (h *ConfigHandler) GetRunningConfig(
	_ context.Context,
	_ *connect.Request[mgmtv1.GetRunningConfigRequest],
) (*connect.Response[mgmtv1.GetRunningConfigResponse], error) {
	b, err := h.readRunningBundle()
	if err != nil {
		return nil, ToConnectError(err)
	}
	return connect.NewResponse(&mgmtv1.GetRunningConfigResponse{
		NetworkConf: b.NetworkConf,
		FrrConf:     b.FRRConf,
	}), nil
}

func (h *ConfigHandler) GetStartupConfig(
	_ context.Context,
	_ *connect.Request[mgmtv1.GetStartupConfigRequest],
) (*connect.Response[mgmtv1.GetStartupConfigResponse], error) {
	b, err := h.readStartupBundle()
	if err != nil {
		return nil, ToConnectError(err)
	}
	return connect.NewResponse(&mgmtv1.GetStartupConfigResponse{
		NetworkConf: b.NetworkConf,
		FrrConf:     b.FRRConf,
	}), nil
}

func (h *ConfigHandler) GetConfigDiff(
	_ context.Context,
	_ *connect.Request[mgmtv1.GetConfigDiffRequest],
) (*connect.Response[mgmtv1.GetConfigDiffResponse], error) {
	startup, err := h.readStartupBundle()
	if err != nil {
		return nil, ToConnectError(err)
	}
	running, err := h.readRunningBundle()
	if err != nil {
		return nil, ToConnectError(err)
	}
	netDiff := lineDiff("startup/network.conf", startup.NetworkConf, "running/network.conf", running.NetworkConf)
	frrDiff := lineDiff("startup/frr.conf", startup.FRRConf, "running/frr.conf", running.FRRConf)
	return connect.NewResponse(&mgmtv1.GetConfigDiffResponse{
		NetworkDiff: netDiff,
		FrrDiff:     frrDiff,
		HasChanges:  netDiff != "" || frrDiff != "",
	}), nil
}

// lineDiff computes a minimal, readable line diff between a and b using LCS
// without pulling in an external diff dependency.
func lineDiff(aName, a, bName, b string) string {
	if a == b {
		return ""
	}
	al := splitLines(a)
	bl := splitLines(b)
	n, m := len(al), len(bl)

	dp := make([][]int, n+1)
	for i := range dp {
		dp[i] = make([]int, m+1)
	}
	for i := n - 1; i >= 0; i-- {
		for j := m - 1; j >= 0; j-- {
			if al[i] == bl[j] {
				dp[i][j] = dp[i+1][j+1] + 1
			} else if dp[i+1][j] >= dp[i][j+1] {
				dp[i][j] = dp[i+1][j]
			} else {
				dp[i][j] = dp[i][j+1]
			}
		}
	}

	var out strings.Builder
	fmt.Fprintf(&out, "--- %s\n+++ %s\n", aName, bName)
	i, j := 0, 0
	for i < n && j < m {
		if al[i] == bl[j] {
			out.WriteString(" " + al[i] + "\n")
			i++
			j++
		} else if dp[i+1][j] >= dp[i][j+1] {
			out.WriteString("-" + al[i] + "\n")
			i++
		} else {
			out.WriteString("+" + bl[j] + "\n")
			j++
		}
	}
	for ; i < n; i++ {
		out.WriteString("-" + al[i] + "\n")
	}
	for ; j < m; j++ {
		out.WriteString("+" + bl[j] + "\n")
	}
	return out.String()
}

func splitLines(s string) []string {
	if s == "" {
		return nil
	}
	s = strings.TrimSuffix(s, "\n")
	return strings.Split(s, "\n")
}
