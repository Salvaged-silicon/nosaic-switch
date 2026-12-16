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

// NewServer builds a Server with /healthz mounted and Connect interceptors
// configured from auth.
func NewServer(auth AuthConfig) *Server {
	mux := http.NewServeMux()
	mux.HandleFunc("GET /healthz", func(w http.ResponseWriter, _ *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		w.WriteHeader(http.StatusOK)
		_, _ = w.Write([]byte(`{"ok":true}` + "\n"))
	})
	return &Server{mux: mux, auth: auth}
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

// Handle mounts a Connect service or raw HTTP handler on the shared mux.
func (s *Server) Handle(pattern string, handler http.Handler) {
	s.mux.Handle(pattern, handler)
}

// Handler returns the top-level http.Handler wrapped with TLS context
// propagation for mTLS authentication.
func (s *Server) Handler() http.Handler {
	return withTLSState(s.mux)
}
