/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"errors"
	"fmt"
	"sort"

	"connectrpc.com/connect"

	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1"
	"github.com/salvaged-silicon/nosaic-switch/internal/platformhal"
)

type beaconController interface {
	SetBeacon(bool) error
	BeaconOn() (bool, error)
}

// PlatformDeps configures PlatformService's HAL opener and cross-process lock
// path. OpenHAL returns a platformhal.HAL (and optional closer) or
// platformhal.ErrUnsupported on boards without a platform HAL (e.g. virt).
type PlatformDeps struct {
	OpenHAL  func() (platformhal.HAL, func() error, error)
	LockPath string
}

// PlatformHandler implements mgmtv1connect.PlatformServiceHandler, serializing
// every hardware access against the thermal cooling loop via platformhal.WithLock.
type PlatformHandler struct {
	deps PlatformDeps
}

// NewPlatformHandler returns a PlatformService handler backed by deps.
func NewPlatformHandler(deps PlatformDeps) *PlatformHandler {
	return &PlatformHandler{deps: deps}
}

func (h *PlatformHandler) withHAL(fn func(hal platformhal.HAL) error) error {
	if h.deps.OpenHAL == nil {
		return platformhal.ErrUnsupported
	}
	return platformhal.WithLock(h.deps.LockPath, func() error {
		hal, closeFn, err := h.deps.OpenHAL()
		if err != nil {
			return err
		}
		if closeFn != nil {
			defer func() { _ = closeFn() }()
		}
		if hal == nil {
			return platformhal.ErrUnsupported
		}
		return fn(hal)
	})
}

func (h *PlatformHandler) GetPlatformStatus(
	_ context.Context,
	_ *connect.Request[mgmtv1.GetPlatformStatusRequest],
) (*connect.Response[mgmtv1.GetPlatformStatusResponse], error) {
	resp := &mgmtv1.GetPlatformStatusResponse{}
	err := h.withHAL(func(hal platformhal.HAL) error {
		if id, err := hal.Board(); err == nil {
			mac := ""
			if len(id.MAC) > 0 {
				mac = id.MAC.String()
			}
			resp.Identity = &mgmtv1.BoardIdentity{
				Model:    id.Model,
				Serial:   id.Serial,
				Revision: id.Revision,
				Sid:      id.SID,
				BaseMac:  mac,
				MacCount: int32(id.MACCount),
			}
		} else if !errors.Is(err, platformhal.ErrUnsupported) {
			return err
		}

		if temps, err := hal.Temperatures(); err == nil {
			names := make([]string, 0, len(temps))
			for k := range temps {
				names = append(names, k)
			}
			sort.Strings(names)
			for _, name := range names {
				resp.Temperatures = append(resp.Temperatures, &mgmtv1.TemperatureSensor{
					Name:          name,
					MillidegreesC: int32(temps[name]),
				})
			}
		} else if !errors.Is(err, platformhal.ErrUnsupported) {
			return err
		}

		if psus, err := hal.PSUPresent(); err == nil {
			names := make([]string, 0, len(psus))
			for k := range psus {
				names = append(names, k)
			}
			sort.Strings(names)
			for _, name := range names {
				resp.Psus = append(resp.Psus, &mgmtv1.PSUStatus{
					Name:    name,
					Present: psus[name],
				})
			}
		} else if !errors.Is(err, platformhal.ErrUnsupported) {
			return err
		}

		if c, ok := hal.(platformhal.Cooling); ok {
			if fans, err := c.Fans(); err == nil {
				for _, f := range fans {
					resp.Fans = append(resp.Fans, &mgmtv1.FanStatus{
						Index:   int32(f.Index),
						Present: f.Present,
						Rpm:     int32(f.RPM),
						Percent: int32(f.Percent),
						Raw:     f.Raw,
					})
				}
			} else if !errors.Is(err, platformhal.ErrUnsupported) {
				return err
			}
		}

		if b, ok := hal.(beaconController); ok {
			if on, err := b.BeaconOn(); err == nil {
				resp.BeaconSupported = true
				resp.BeaconOn = on
			} else if !errors.Is(err, platformhal.ErrUnsupported) {
				return err
			}
		}
		return nil
	})
	if err != nil {
		return nil, ToConnectError(err)
	}
	return connect.NewResponse(resp), nil
}

func (h *PlatformHandler) ListTransceivers(
	_ context.Context,
	req *connect.Request[mgmtv1.ListTransceiversRequest],
) (*connect.Response[mgmtv1.ListTransceiversResponse], error) {
	cageReq := int(req.Msg.GetCage())
	if cageReq < 0 {
		return nil, ToConnectError(fmt.Errorf("cage must be >= 0: %w", ErrInvalidArgument))
	}
	includeID := req.Msg.GetIncludeIdentity()
	resp := &mgmtv1.ListTransceiversResponse{}

	err := h.withHAL(func(hal platformhal.HAL) error {
		optics, ok := hal.(platformhal.Optics)
		if !ok {
			return platformhal.ErrUnsupported
		}
		count := optics.CageCount()
		start, end := 1, count
		if cageReq > 0 {
			if cageReq > count {
				return fmt.Errorf("cage %d exceeds board cage count %d: %w", cageReq, count, ErrInvalidArgument)
			}
			start, end = cageReq, cageReq
		}
		for cage := start; cage <= end; cage++ {
			mod, merr := platformhal.ReadModule(optics, cage, includeID)
			if merr != nil {
				// Leave Identifier unset when Present is false: SFF-8024 0x00
				// is a defined code ("unknown") and should not be populated on
				// a failed read.
				resp.Modules = append(resp.Modules, &mgmtv1.TransceiverModule{
					Cage:    int32(cage),
					Present: false,
					Error:   merr.Error(),
				})
				continue
			}
			lanes := make([]*mgmtv1.OpticalLane, 0, len(mod.Lanes))
			for _, l := range mod.Lanes {
				lanes = append(lanes, &mgmtv1.OpticalLane{
					Index:     int32(l.Index),
					TxBiasUa:  int32(l.TXBiasUA),
					TxPowerUw: int32(l.TXPowerUW),
					RxPowerUw: int32(l.RXPowerUW),
					TxPowerOk: l.TXPowerOK,
				})
			}
			resp.Modules = append(resp.Modules, &mgmtv1.TransceiverModule{
				Cage:              int32(cage),
				Present:           true,
				Kind:              mod.Kind.String(),
				Identifier:        uint32(mod.Identifier),
				Vendor:            mod.Vendor,
				PartNumber:        mod.PartNumber,
				SerialNumber:      mod.SerialNumber,
				TempMillidegreesC: int32(mod.TempMilliC),
				TempOk:            mod.TempOK,
				VccMv:             int32(mod.VccMV),
				VccOk:             mod.VccOK,
				Lanes:             lanes,
			})
		}
		return nil
	})
	if err != nil {
		return nil, ToConnectError(err)
	}
	return connect.NewResponse(resp), nil
}

func (h *PlatformHandler) SetBeacon(
	_ context.Context,
	req *connect.Request[mgmtv1.SetBeaconRequest],
) (*connect.Response[mgmtv1.SetBeaconResponse], error) {
	err := h.withHAL(func(hal platformhal.HAL) error {
		b, ok := hal.(beaconController)
		if !ok {
			return platformhal.ErrUnsupported
		}
		return b.SetBeacon(req.Msg.GetOn())
	})
	if err != nil {
		return nil, ToConnectError(err)
	}
	return connect.NewResponse(&mgmtv1.SetBeaconResponse{}), nil
}
