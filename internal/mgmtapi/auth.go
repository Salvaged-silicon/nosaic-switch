/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"crypto/tls"
	"crypto/x509"
	"errors"
	"fmt"
	"net/http"
	"strings"

	"connectrpc.com/connect"
)

type ctxKey int

const (
	tlsStateKey ctxKey = iota + 1
	principalKey
)

// Principal identifies an authenticated caller and its role.
type Principal struct {
	Subject string
	Method  string // "token", "mtls", or "insecure"
	Role    Role
}

// PrincipalFromContext returns the authenticated Principal if present.
func PrincipalFromContext(ctx context.Context) (Principal, bool) {
	p, ok := ctx.Value(principalKey).(Principal)
	return p, ok
}

func withTLSState(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.TLS != nil {
			r = r.WithContext(context.WithValue(r.Context(), tlsStateKey, r.TLS))
		}
		next.ServeHTTP(w, r)
	})
}

func tlsStateFromContext(ctx context.Context) *tls.ConnectionState {
	st, _ := ctx.Value(tlsStateKey).(*tls.ConnectionState)
	return st
}

// AuthConfig configures authentication and authorization for both Connect-RPC
// handlers and raw HTTP endpoints on the same mux.
type AuthConfig struct {
	Tokens    *TokenStore
	AllowMTLS bool
	Insecure  bool
	// CertRole maps a verified mTLS client leaf certificate to a Role.
	// Nil defaults to RoleViewer when any OU is "viewer", otherwise RoleAdmin.
	CertRole func(*x509.Certificate) Role
}

func defaultCertRole(cert *x509.Certificate) Role {
	for _, ou := range cert.Subject.OrganizationalUnit {
		if strings.EqualFold(strings.TrimSpace(ou), string(RoleViewer)) {
			return RoleViewer
		}
	}
	return RoleAdmin
}

func (c AuthConfig) authenticate(ctx context.Context, authHeader string) (Principal, error) {
	scheme, rawToken, hasSpace := strings.Cut(strings.TrimSpace(authHeader), " ")
	isBearer := hasSpace && strings.EqualFold(scheme, "Bearer") && strings.TrimSpace(rawToken) != ""

	if isBearer {
		if c.Tokens == nil {
			return Principal{}, connect.NewError(connect.CodeUnauthenticated,
				errors.New("bearer tokens are not configured"))
		}
		info, valid, err := c.Tokens.Authenticate(strings.TrimSpace(rawToken))
		if err != nil {
			return Principal{}, connect.NewError(connect.CodeInternal,
				fmt.Errorf("verifying bearer token: %w", err))
		}
		if !valid {
			return Principal{}, connect.NewError(connect.CodeUnauthenticated,
				errors.New("invalid bearer token"))
		}
		return Principal{Subject: info.Name, Method: "token", Role: info.Role}, nil
	}

	if c.AllowMTLS {
		if st := tlsStateFromContext(ctx); st != nil && len(st.VerifiedChains) > 0 && len(st.VerifiedChains[0]) > 0 {
			leaf := st.VerifiedChains[0][0]
			roleFn := c.CertRole
			if roleFn == nil {
				roleFn = defaultCertRole
			}
			role := roleFn(leaf)
			if !ValidRole(role) {
				return Principal{}, connect.NewError(connect.CodePermissionDenied,
					fmt.Errorf("client certificate mapped to invalid role %q", role))
			}
			subj := leaf.Subject.CommonName
			if subj == "" {
				subj = leaf.Subject.String()
			}
			return Principal{Subject: subj, Method: "mtls", Role: role}, nil
		}
	}

	if authHeader != "" {
		return Principal{}, connect.NewError(connect.CodeUnauthenticated,
			errors.New("expected Authorization: Bearer <token>"))
	}

	if c.Insecure {
		return Principal{Subject: "lab-insecure", Method: "insecure", Role: RoleAdmin}, nil
	}

	return Principal{}, connect.NewError(connect.CodeUnauthenticated,
		errors.New("authentication required (provide a Bearer token or valid client certificate)"))
}

func authorize(p Principal, readOnly bool) error {
	if readOnly || p.Role == RoleAdmin {
		return nil
	}
	return connect.NewError(connect.CodePermissionDenied,
		fmt.Errorf("role %q is read-only; admin role required", p.Role))
}

// NewAuthInterceptor enforces bearer-token / mTLS authentication and
// viewer-vs-admin authorization on every Connect-RPC call. Read-only RPCs are
// identified automatically by `option idempotency_level = NO_SIDE_EFFECTS`.
func NewAuthInterceptor(cfg AuthConfig) connect.Interceptor {
	return &authInterceptor{cfg: cfg}
}

type authInterceptor struct {
	cfg AuthConfig
}

func (a *authInterceptor) WrapUnary(next connect.UnaryFunc) connect.UnaryFunc {
	return func(ctx context.Context, req connect.AnyRequest) (connect.AnyResponse, error) {
		if req.Spec().IsClient {
			return next(ctx, req)
		}
		p, err := a.cfg.authenticate(ctx, req.Header().Get("Authorization"))
		if err != nil {
			return nil, err
		}
		readOnly := req.Spec().IdempotencyLevel == connect.IdempotencyNoSideEffects
		if err := authorize(p, readOnly); err != nil {
			return nil, err
		}
		ctx = context.WithValue(ctx, principalKey, p)
		return next(ctx, req)
	}
}

func (a *authInterceptor) WrapStreamingClient(next connect.StreamingClientFunc) connect.StreamingClientFunc {
	return next
}

func (a *authInterceptor) WrapStreamingHandler(next connect.StreamingHandlerFunc) connect.StreamingHandlerFunc {
	return func(ctx context.Context, conn connect.StreamingHandlerConn) error {
		p, err := a.cfg.authenticate(ctx, conn.RequestHeader().Get("Authorization"))
		if err != nil {
			return err
		}
		readOnly := conn.Spec().IdempotencyLevel == connect.IdempotencyNoSideEffects
		if err := authorize(p, readOnly); err != nil {
			return err
		}
		ctx = context.WithValue(ctx, principalKey, p)
		return next(ctx, conn)
	}
}

// RequireHTTPAuth wraps a raw net/http handler (such as PUT /v1/upgrade/image)
// with the same authentication and role checks as Connect-RPC handlers.
func RequireHTTPAuth(cfg AuthConfig, readOnly bool, next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		p, err := cfg.authenticate(r.Context(), r.Header.Get("Authorization"))
		if err != nil {
			writeHTTPError(w, err)
			return
		}
		if err := authorize(p, readOnly); err != nil {
			writeHTTPError(w, err)
			return
		}
		next.ServeHTTP(w, r.WithContext(context.WithValue(r.Context(), principalKey, p)))
	})
}

func connectCodeToHTTPStatus(c connect.Code) int {
	switch c {
	case connect.CodeCanceled:
		return http.StatusRequestTimeout
	case connect.CodeInvalidArgument, connect.CodeOutOfRange:
		return http.StatusBadRequest
	case connect.CodeDeadlineExceeded:
		return http.StatusGatewayTimeout
	case connect.CodeNotFound:
		return http.StatusNotFound
	case connect.CodeAlreadyExists, connect.CodeAborted:
		return http.StatusConflict
	case connect.CodePermissionDenied:
		return http.StatusForbidden
	case connect.CodeResourceExhausted:
		return http.StatusTooManyRequests
	case connect.CodeFailedPrecondition:
		return http.StatusPreconditionFailed
	case connect.CodeUnimplemented:
		return http.StatusNotImplemented
	case connect.CodeUnavailable:
		return http.StatusServiceUnavailable
	case connect.CodeUnauthenticated:
		return http.StatusUnauthorized
	default:
		return http.StatusInternalServerError
	}
}

func writeHTTPError(w http.ResponseWriter, err error) {
	code := http.StatusInternalServerError
	var ce *connect.Error
	if errors.As(err, &ce) {
		code = connectCodeToHTTPStatus(ce.Code())
	}
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(code)
	_, _ = fmt.Fprintf(w, `{"error":%q}`+"\n", err.Error())
}
