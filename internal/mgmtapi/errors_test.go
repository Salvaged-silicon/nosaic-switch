/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"errors"
	"fmt"
	"syscall"
	"testing"

	"connectrpc.com/connect"

	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

func TestToConnectError(t *testing.T) {
	if err := ToConnectError(nil); err != nil {
		t.Fatalf("ToConnectError(nil) = %v, want nil", err)
	}

	already := connect.NewError(connect.CodeAlreadyExists, errors.New("dup"))
	if got := ToConnectError(already); got != already {
		t.Fatalf("existing connect.Error was altered: got %v", got)
	}

	cases := []struct {
		name string
		err  error
		want connect.Code
	}{
		{"unsupported sentinel", switchapi.ErrUnsupported, connect.CodeUnimplemented},
		{"unsupported wrapped", switchapi.Unsupported("MLAG"), connect.CodeUnimplemented},
		{"invalid argument", fmt.Errorf("bad vid: %w", ErrInvalidArgument), connect.CodeInvalidArgument},
		{"not found", fmt.Errorf("port swp99: %w", ErrNotFound), connect.CodeNotFound},
		{"failed precondition", fmt.Errorf("frr absent: %w", ErrFailedPrecondition), connect.CodeFailedPrecondition},
		{"unavailable", fmt.Errorf("nosd down: %w", ErrUnavailable), connect.CodeUnavailable},
		{"deadline exceeded", context.DeadlineExceeded, connect.CodeUnavailable},
		{"conn refused", fmt.Errorf("dial: %w", syscall.ECONNREFUSED), connect.CodeUnavailable},
		{"canceled", context.Canceled, connect.CodeCanceled},
		{"unknown", errors.New("boom"), connect.CodeInternal},
	}

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			got := ToConnectError(tc.err)
			if code := connect.CodeOf(got); code != tc.want {
				t.Fatalf("ToConnectError(%v): code = %v, want %v", tc.err, code, tc.want)
			}
		})
	}
}
