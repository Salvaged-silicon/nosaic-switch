/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"fmt"
	"net"
	"syscall"
)

// Listen opens a TCP listener on addr. When vrf is non-empty (e.g. "mgmt"),
// the listening socket is bound to that VRF device via SO_BINDTODEVICE so
// `net.ipv4.tcp_l3mdev_accept=1` cannot expose the management API on
// front-panel routed interfaces.
func Listen(ctx context.Context, addr, vrf string) (net.Listener, error) {
	lc := net.ListenConfig{}
	if vrf != "" {
		lc.Control = func(network, address string, c syscall.RawConn) error {
			var sockErr error
			if err := c.Control(func(fd uintptr) {
				sockErr = syscall.SetsockoptString(int(fd), syscall.SOL_SOCKET, syscall.SO_BINDTODEVICE, vrf)
			}); err != nil {
				return err
			}
			if sockErr != nil {
				return fmt.Errorf("binding socket to VRF %q (SO_BINDTODEVICE): %w", vrf, sockErr)
			}
			return nil
		}
	}
	return lc.Listen(ctx, "tcp", addr)
}
