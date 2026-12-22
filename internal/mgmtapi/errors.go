/* SPDX-License-Identifier: Apache-2.0 */

// Package mgmtapi implements NOSaic's Connect-RPC management API server,
// config-driven listener supervisor, VRF binding, and authentication layer.
//
// Like internal/gnmi, this package is a northbound consumer sitting beside the
// CLI rather than inside nosd: handlers speak to switchapi.Switch over
// /run/nosd.sock and to internal/controller over /run/nosaicd.sock.
package mgmtapi

import (
	"context"
	"errors"
	"net"
	"syscall"

	"connectrpc.com/connect"

	"github.com/salvaged-silicon/nosaic-switch/internal/platformhal"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

// Sentinel errors translated by ToConnectError so handlers can stay decoupled
// from wire status codes.
var (
	ErrInvalidArgument    = errors.New("invalid argument")
	ErrNotFound           = errors.New("not found")
	ErrFailedPrecondition = errors.New("failed precondition")
	ErrUnavailable        = errors.New("unavailable")
)

// ToConnectError translates internal and switchapi errors into Connect status
// codes. Preserving switchapi.ErrUnsupported as CodeUnimplemented keeps
// NOSaic's capability-honesty contract intact across Connect JSON, gRPC, and
// gRPC-Web.
func ToConnectError(err error) error {
	if err == nil {
		return nil
	}
	var ce *connect.Error
	if errors.As(err, &ce) {
		return err
	}
	switch {
	case errors.Is(err, switchapi.ErrUnsupported),
		errors.Is(err, platformhal.ErrUnsupported):
		return connect.NewError(connect.CodeUnimplemented, err)
	case errors.Is(err, ErrInvalidArgument):
		return connect.NewError(connect.CodeInvalidArgument, err)
	case errors.Is(err, ErrNotFound):
		return connect.NewError(connect.CodeNotFound, err)
	case errors.Is(err, ErrFailedPrecondition):
		return connect.NewError(connect.CodeFailedPrecondition, err)
	case errors.Is(err, ErrUnavailable),
		errors.Is(err, context.DeadlineExceeded),
		errors.Is(err, syscall.ECONNREFUSED),
		errors.Is(err, syscall.ENOENT):
		return connect.NewError(connect.CodeUnavailable, err)
	case errors.Is(err, context.Canceled):
		return connect.NewError(connect.CodeCanceled, err)
	}
	var ne net.Error
	if errors.As(err, &ne) {
		return connect.NewError(connect.CodeUnavailable, err)
	}
	return connect.NewError(connect.CodeInternal, err)
}
