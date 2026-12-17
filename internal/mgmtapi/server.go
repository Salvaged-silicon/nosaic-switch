/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"net/http"

	"connectrpc.com/connect"
)

// Server holds the shared http.ServeMux for Connect-RPC services and any raw
// HTTP endpoints (such as /healthz and future streaming firmware uploads).
type Server struct {
	mux  *http.ServeMux
	auth AuthConfig
}

// NewServer builds a Server with /healthz mounted publicly and Connect
// interceptors configured from auth.
func NewServer(auth AuthConfig) *Server {
	s := &Server{mux: http.NewServeMux(), auth: auth}
	s.HandlePublic("GET /healthz", http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		w.WriteHeader(http.StatusOK)
		_, _ = w.Write([]byte(`{"ok":true}` + "\n"))
	}))
	return s
}

// AuthConfig returns the server's active authentication configuration.
func (s *Server) AuthConfig() AuthConfig { return s.auth }

// HandlerOptions returns the standard Connect HandlerOptions (including the
// authentication and role interceptor) for mounting generated Connect services.
func (s *Server) HandlerOptions() []connect.HandlerOption {
	return []connect.HandlerOption{
		connect.WithInterceptors(NewAuthInterceptor(s.auth)),
	}
}

// Handle mounts a raw HTTP endpoint and enforces admin authentication by
// default, so callers cannot accidentally ship an unauthenticated endpoint
// (such as a firmware upload handler). Use HandleReadOnly for viewer-accessible
// raw endpoints, HandleConnect for generated Connect services (which enforce
// auth via HandlerOptions), or HandlePublic for intentionally unauthenticated
// probes like /healthz.
func (s *Server) Handle(pattern string, handler http.Handler) {
	s.mux.Handle(pattern, RequireHTTPAuth(s.auth, false, handler))
}

// HandleReadOnly mounts a raw HTTP endpoint accessible to both viewer and admin
// callers.
func (s *Server) HandleReadOnly(pattern string, handler http.Handler) {
	s.mux.Handle(pattern, RequireHTTPAuth(s.auth, true, handler))
}

// HandleConnect mounts a Connect-RPC service handler constructed with
// s.HandlerOptions().
func (s *Server) HandleConnect(pattern string, handler http.Handler) {
	s.mux.Handle(pattern, handler)
}

// HandlePublic mounts an intentionally unauthenticated HTTP endpoint (such as
// /healthz).
func (s *Server) HandlePublic(pattern string, handler http.Handler) {
	s.mux.Handle(pattern, handler)
}

// Handler returns the top-level http.Handler wrapped with TLS context
// propagation for mTLS authentication.
func (s *Server) Handler() http.Handler {
	return withTLSState(s.mux)
}
