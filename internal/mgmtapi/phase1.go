/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1/mgmtv1connect"
)

// Phase1Deps bundles the dependencies for mounting the Phase 1 read-only
// management services (SystemService, PortService, ConfigService).
type Phase1Deps struct {
	System SystemDeps
	Config ConfigDeps
}

// RegisterPhase1 mounts SystemService, PortService, and ConfigService onto srv
// using srv's shared authentication and authorization options.
func RegisterPhase1(srv *Server, deps Phase1Deps) {
	opts := srv.HandlerOptions()

	sysPath, sysHandler := mgmtv1connect.NewSystemServiceHandler(NewSystemHandler(deps.System), opts...)
	srv.HandleConnect(sysPath, sysHandler)

	portPath, portHandler := mgmtv1connect.NewPortServiceHandler(NewPortHandler(deps.System.Switch), opts...)
	srv.HandleConnect(portPath, portHandler)

	cfgPath, cfgHandler := mgmtv1connect.NewConfigServiceHandler(NewConfigHandler(deps.Config), opts...)
	srv.HandleConnect(cfgPath, cfgHandler)
}
