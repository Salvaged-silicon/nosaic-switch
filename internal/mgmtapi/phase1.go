/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1/mgmtv1connect"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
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

	RegisterL2(srv, deps.System.Switch)
}

// RegisterL2 mounts the L2 switching services (VLANService, LAGService,
// MACService, LLDPService) onto srv using srv's shared auth interceptors.
func RegisterL2(srv *Server, sw switchapi.Switch) {
	opts := srv.HandlerOptions()

	vlanPath, vlanHandler := mgmtv1connect.NewVLANServiceHandler(NewVLANHandler(sw), opts...)
	srv.HandleConnect(vlanPath, vlanHandler)

	lagPath, lagHandler := mgmtv1connect.NewLAGServiceHandler(NewLAGHandler(sw), opts...)
	srv.HandleConnect(lagPath, lagHandler)

	macPath, macHandler := mgmtv1connect.NewMACServiceHandler(NewMACHandler(sw), opts...)
	srv.HandleConnect(macPath, macHandler)

	lldpPath, lldpHandler := mgmtv1connect.NewLLDPServiceHandler(NewLLDPHandler(sw), opts...)
	srv.HandleConnect(lldpPath, lldpHandler)
}
