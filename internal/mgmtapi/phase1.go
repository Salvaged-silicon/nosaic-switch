/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1/mgmtv1connect"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

// Phase1Deps bundles the dependencies for mounting the management API
// services.
type Phase1Deps struct {
	System   SystemDeps
	Config   ConfigDeps
	FRR      FRRDeps
	Upgrade  UpgradeDeps
	Platform PlatformDeps
}

// RegisterPhase1 mounts all Connect-RPC services (System, Port, Config, L2,
// L3/Protocols, FRR, Upgrade, Telemetry, Platform) onto srv using srv's shared
// authentication and authorization options.
func RegisterPhase1(srv *Server, deps Phase1Deps) {
	opts := srv.HandlerOptions()

	cfgHandler := NewConfigHandler(deps.Config)
	if deps.System.RunningNetworkConf == nil {
		deps.System.RunningNetworkConf = func() (string, error) {
			b, err := cfgHandler.readRunningBundle()
			if err != nil {
				return "", err
			}
			return b.NetworkConf, nil
		}
	}
	// Merge Phase1Deps.FRR field-by-field so partial overrides on
	// SystemDeps.FRR still inherit any remaining shared/mocked callbacks.
	if deps.System.FRR.Available == nil {
		deps.System.FRR.Available = deps.FRR.Available
	}
	if deps.System.FRR.Exec == nil {
		deps.System.FRR.Exec = deps.FRR.Exec
	}
	if deps.System.FRR.RunningConfig == nil {
		deps.System.FRR.RunningConfig = deps.FRR.RunningConfig
	}
	if deps.System.FRR.Configure == nil {
		deps.System.FRR.Configure = deps.FRR.Configure
	}

	sysPath, sysHandler := mgmtv1connect.NewSystemServiceHandler(NewSystemHandler(deps.System), opts...)
	srv.HandleConnect(sysPath, sysHandler)

	portPath, portHandler := mgmtv1connect.NewPortServiceHandler(NewPortHandler(deps.System.Switch), opts...)
	srv.HandleConnect(portPath, portHandler)

	cfgPath, cfgH := mgmtv1connect.NewConfigServiceHandler(cfgHandler, opts...)
	srv.HandleConnect(cfgPath, cfgH)

	RegisterL2(srv, deps.System.Switch)
	RegisterL3Protocols(srv, deps.System.Switch)
	RegisterFRR(srv, deps.FRR)
	RegisterUpgrade(srv, deps.Upgrade)
	RegisterTelemetry(srv, deps.System.Switch)
	RegisterPlatform(srv, deps.Platform)
}

// RegisterTelemetry mounts TelemetryService (server-streaming counters &
// operational state-change events) onto srv.
func RegisterTelemetry(srv *Server, sw switchapi.Switch) {
	path, handler := mgmtv1connect.NewTelemetryServiceHandler(NewTelemetryHandler(sw), srv.HandlerOptions()...)
	srv.HandleConnect(path, handler)
}

// RegisterPlatform mounts PlatformService onto srv.
func RegisterPlatform(srv *Server, deps PlatformDeps) {
	path, handler := mgmtv1connect.NewPlatformServiceHandler(NewPlatformHandler(deps), srv.HandlerOptions()...)
	srv.HandleConnect(path, handler)
}

// RegisterUpgrade mounts UpgradeService (Connect-RPC) and the admin-only raw
// HTTP streaming upload endpoint `PUT /v1/upgrade/image`.
func RegisterUpgrade(srv *Server, deps UpgradeDeps) {
	h := NewUpgradeHandler(deps)
	upgPath, upgHandler := mgmtv1connect.NewUpgradeServiceHandler(h, srv.HandlerOptions()...)
	srv.HandleConnect(upgPath, upgHandler)
	srv.Handle("PUT /v1/upgrade/image", h.UploadHandler())
}

// RegisterFRR mounts FRRService onto srv using srv's shared auth interceptors.
func RegisterFRR(srv *Server, deps FRRDeps) {
	opts := srv.HandlerOptions()
	frrPath, frrHandler := mgmtv1connect.NewFRRServiceHandler(NewFRRHandler(deps), opts...)
	srv.HandleConnect(frrPath, frrHandler)
}

// RegisterL3Protocols mounts STPService, MLAGService, GatewayService,
// RouteService, ACLService, and VXLANService onto srv using srv's shared auth
// interceptors.
func RegisterL3Protocols(srv *Server, sw switchapi.Switch) {
	opts := srv.HandlerOptions()

	stpPath, stpHandler := mgmtv1connect.NewSTPServiceHandler(NewSTPHandler(sw), opts...)
	srv.HandleConnect(stpPath, stpHandler)

	mlagPath, mlagHandler := mgmtv1connect.NewMLAGServiceHandler(NewMLAGHandler(sw), opts...)
	srv.HandleConnect(mlagPath, mlagHandler)

	gwPath, gwHandler := mgmtv1connect.NewGatewayServiceHandler(NewGatewayHandler(sw), opts...)
	srv.HandleConnect(gwPath, gwHandler)

	routePath, routeHandler := mgmtv1connect.NewRouteServiceHandler(NewRouteHandler(sw), opts...)
	srv.HandleConnect(routePath, routeHandler)

	aclPath, aclHandler := mgmtv1connect.NewACLServiceHandler(NewACLHandler(sw), opts...)
	srv.HandleConnect(aclPath, aclHandler)

	vxlanPath, vxlanHandler := mgmtv1connect.NewVXLANServiceHandler(NewVXLANHandler(sw), opts...)
	srv.HandleConnect(vxlanPath, vxlanHandler)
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
