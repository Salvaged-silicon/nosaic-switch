/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/pem"
	"math/big"
	"net"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"testing"
	"time"

	"connectrpc.com/connect"

	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1"
	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1/mgmtv1connect"
)

type fakeSystemHandler struct {
	mgmtv1connect.UnimplementedSystemServiceHandler
	lastPrincipal Principal
}

func (f *fakeSystemHandler) GetSystemInfo(
	ctx context.Context,
	_ *connect.Request[mgmtv1.GetSystemInfoRequest],
) (*connect.Response[mgmtv1.GetSystemInfoResponse], error) {
	if p, ok := PrincipalFromContext(ctx); ok {
		f.lastPrincipal = p
	}
	return connect.NewResponse(&mgmtv1.GetSystemInfoResponse{Version: "test"}), nil
}

// testPKI generates an ephemeral CA, server cert (for 127.0.0.1), and client
// certs for mTLS tests without checking keys into git.
type testPKI struct {
	caCert    *x509.Certificate
	caKey     *ecdsa.PrivateKey
	caPool    *x509.CertPool
	caPEMPath string

	serverCert tls.Certificate
	certPath   string
	keyPath    string
}

func newTestPKI(t *testing.T) *testPKI {
	t.Helper()
	dir := t.TempDir()

	caKey, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	caTmpl := &x509.Certificate{
		SerialNumber:          big.NewInt(1),
		Subject:               pkix.Name{CommonName: "nosaic-test-ca"},
		NotBefore:             time.Now().Add(-time.Hour),
		NotAfter:              time.Now().Add(time.Hour),
		KeyUsage:              x509.KeyUsageCertSign | x509.KeyUsageCRLSign,
		BasicConstraintsValid: true,
		IsCA:                  true,
	}
	caDER, err := x509.CreateCertificate(rand.Reader, caTmpl, caTmpl, &caKey.PublicKey, caKey)
	if err != nil {
		t.Fatal(err)
	}
	caCert, err := x509.ParseCertificate(caDER)
	if err != nil {
		t.Fatal(err)
	}
	caPEM := pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: caDER})
	caPath := filepath.Join(dir, "ca.crt")
	if err := os.WriteFile(caPath, caPEM, 0o600); err != nil {
		t.Fatal(err)
	}
	pool := x509.NewCertPool()
	pool.AppendCertsFromPEM(caPEM)

	srvKey, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	srvTmpl := &x509.Certificate{
		SerialNumber: big.NewInt(2),
		Subject:      pkix.Name{CommonName: "127.0.0.1"},
		IPAddresses:  []net.IP{net.ParseIP("127.0.0.1")},
		NotBefore:    time.Now().Add(-time.Hour),
		NotAfter:     time.Now().Add(time.Hour),
		KeyUsage:     x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
	}
	srvDER, err := x509.CreateCertificate(rand.Reader, srvTmpl, caCert, &srvKey.PublicKey, caKey)
	if err != nil {
		t.Fatal(err)
	}
	srvCertPEM := pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: srvDER})
	srvKeyDER, err := x509.MarshalECPrivateKey(srvKey)
	if err != nil {
		t.Fatal(err)
	}
	srvKeyPEM := pem.EncodeToMemory(&pem.Block{Type: "EC PRIVATE KEY", Bytes: srvKeyDER})
	certPath := filepath.Join(dir, "server.crt")
	keyPath := filepath.Join(dir, "server.key")
	if err := os.WriteFile(certPath, srvCertPEM, 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(keyPath, srvKeyPEM, 0o600); err != nil {
		t.Fatal(err)
	}
	srvTLSCert, err := tls.X509KeyPair(srvCertPEM, srvKeyPEM)
	if err != nil {
		t.Fatal(err)
	}

	return &testPKI{
		caCert:     caCert,
		caKey:      caKey,
		caPool:     pool,
		caPEMPath:  caPath,
		serverCert: srvTLSCert,
		certPath:   certPath,
		keyPath:    keyPath,
	}
}

func (p *testPKI) issueClientCert(t *testing.T, cn string, ous ...string) tls.Certificate {
	t.Helper()
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	tmpl := &x509.Certificate{
		SerialNumber: big.NewInt(time.Now().UnixNano()),
		Subject:      pkix.Name{CommonName: cn, OrganizationalUnit: ous},
		NotBefore:    time.Now().Add(-time.Hour),
		NotAfter:     time.Now().Add(time.Hour),
		KeyUsage:     x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth},
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, p.caCert, &key.PublicKey, p.caKey)
	if err != nil {
		t.Fatal(err)
	}
	certPEM := pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der})
	keyDER, err := x509.MarshalECPrivateKey(key)
	if err != nil {
		t.Fatal(err)
	}
	keyPEM := pem.EncodeToMemory(&pem.Block{Type: "EC PRIVATE KEY", Bytes: keyDER})
	cert, err := tls.X509KeyPair(certPEM, keyPEM)
	if err != nil {
		t.Fatal(err)
	}
	return cert
}

func TestAuthTokenMTLSAndRoles(t *testing.T) {
	pki := newTestPKI(t)
	tokens := NewTokenStore(filepath.Join(t.TempDir(), "tokens"))
	adminTok, _, err := tokens.Add("admin", RoleAdmin)
	if err != nil {
		t.Fatal(err)
	}
	viewerTok, _, err := tokens.Add("viewer", RoleViewer)
	if err != nil {
		t.Fatal(err)
	}

	authCfg := AuthConfig{Tokens: tokens, AllowMTLS: true}
	srv := NewServer(authCfg)
	fakeSys := &fakeSystemHandler{}
	sysPath, sysHandler := mgmtv1connect.NewSystemServiceHandler(fakeSys, srv.HandlerOptions()...)
	srv.HandleConnect(sysPath, sysHandler)

	// Mount a mutating Connect unary procedure (IdempotencyUnknown) to test
	// viewer vs admin role enforcement.
	const mutateProc = "/nosaic.mgmt.v1.TestService/Mutate"
	mutateHandler := connect.NewUnaryHandler(
		mutateProc,
		func(_ context.Context, _ *connect.Request[mgmtv1.GetSystemInfoRequest]) (*connect.Response[mgmtv1.GetSystemInfoResponse], error) {
			return connect.NewResponse(&mgmtv1.GetSystemInfoResponse{Version: "mutated"}), nil
		},
		srv.HandlerOptions()...,
	)
	srv.HandleConnect(mutateProc, mutateHandler)

	// Mount a raw HTTP endpoint directly via srv.Handle (must enforce admin
	// auth automatically without callers remembering RequireHTTPAuth).
	srv.Handle("PUT /v1/raw-admin", http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) {
		w.WriteHeader(http.StatusNoContent)
	}))

	ts := httptest.NewUnstartedServer(srv.Handler())
	ts.TLS = &tls.Config{
		MinVersion:   tls.VersionTLS12,
		Certificates: []tls.Certificate{pki.serverCert},
		ClientCAs:    pki.caPool,
		ClientAuth:   tls.VerifyClientCertIfGiven,
	}
	ts.StartTLS()
	defer ts.Close()

	plainClient := &http.Client{
		Transport: &http.Transport{TLSClientConfig: &tls.Config{RootCAs: pki.caPool}},
	}

	// 1. /healthz works unauthenticated.
	resp, err := plainClient.Get(ts.URL + "/healthz")
	if err != nil || resp.StatusCode != http.StatusOK {
		t.Fatalf("GET /healthz = (%v, %v), want 200", resp, err)
	}
	resp.Body.Close()

	sysClient := mgmtv1connect.NewSystemServiceClient(plainClient, ts.URL)
	mutClient := connect.NewClient[mgmtv1.GetSystemInfoRequest, mgmtv1.GetSystemInfoResponse](plainClient, ts.URL+mutateProc)

	// 2. Unauthenticated Connect call is rejected.
	if _, err := sysClient.GetSystemInfo(context.Background(), connect.NewRequest(&mgmtv1.GetSystemInfoRequest{})); connect.CodeOf(err) != connect.CodeUnauthenticated {
		t.Fatalf("unauthenticated GetSystemInfo code = %v, want Unauthenticated", connect.CodeOf(err))
	}

	// 3. Invalid bearer token is rejected.
	badReq := connect.NewRequest(&mgmtv1.GetSystemInfoRequest{})
	badReq.Header().Set("Authorization", "Bearer nosaic_invalid")
	if _, err := sysClient.GetSystemInfo(context.Background(), badReq); connect.CodeOf(err) != connect.CodeUnauthenticated {
		t.Fatalf("bad token GetSystemInfo code = %v, want Unauthenticated", connect.CodeOf(err))
	}

	// 4. Viewer token: allowed on NO_SIDE_EFFECTS, refused on mutating RPC and raw admin HTTP.
	vRead := connect.NewRequest(&mgmtv1.GetSystemInfoRequest{})
	vRead.Header().Set("Authorization", "Bearer "+viewerTok)
	if _, err := sysClient.GetSystemInfo(context.Background(), vRead); err != nil {
		t.Fatalf("viewer GetSystemInfo failed: %v", err)
	}
	if fakeSys.lastPrincipal.Method != "token" || fakeSys.lastPrincipal.Role != RoleViewer {
		t.Fatalf("unexpected principal: %+v", fakeSys.lastPrincipal)
	}

	vMut := connect.NewRequest(&mgmtv1.GetSystemInfoRequest{})
	vMut.Header().Set("Authorization", "Bearer "+viewerTok)
	if _, err := mutClient.CallUnary(context.Background(), vMut); connect.CodeOf(err) != connect.CodePermissionDenied {
		t.Fatalf("viewer Mutate code = %v, want PermissionDenied", connect.CodeOf(err))
	}

	rawReq, _ := http.NewRequest(http.MethodPut, ts.URL+"/v1/raw-admin", nil)
	rawReq.Header.Set("Authorization", "Bearer "+viewerTok)
	rawResp, err := plainClient.Do(rawReq)
	if err != nil || rawResp.StatusCode != http.StatusForbidden {
		t.Fatalf("viewer raw admin HTTP status = (%v, %v), want 403", rawResp, err)
	}
	rawResp.Body.Close()

	// 5. Admin token: allowed on mutating RPC and raw admin HTTP.
	aMut := connect.NewRequest(&mgmtv1.GetSystemInfoRequest{})
	aMut.Header().Set("Authorization", "Bearer "+adminTok)
	if _, err := mutClient.CallUnary(context.Background(), aMut); err != nil {
		t.Fatalf("admin Mutate failed: %v", err)
	}
	rawReq.Header.Set("Authorization", "Bearer "+adminTok)
	rawResp, err = plainClient.Do(rawReq)
	if err != nil || rawResp.StatusCode != http.StatusNoContent {
		t.Fatalf("admin raw admin HTTP status = (%v, %v), want 204", rawResp, err)
	}
	rawResp.Body.Close()

	// 6. mTLS: admin client cert succeeds on mutating RPC; OU=viewer cert is read-only.
	mtlsAdminHTTP := &http.Client{
		Transport: &http.Transport{
			TLSClientConfig: &tls.Config{
				RootCAs:      pki.caPool,
				Certificates: []tls.Certificate{pki.issueClientCert(t, "controller-1")},
			},
		},
	}
	mtlsAdminMut := connect.NewClient[mgmtv1.GetSystemInfoRequest, mgmtv1.GetSystemInfoResponse](mtlsAdminHTTP, ts.URL+mutateProc)
	if _, err := mtlsAdminMut.CallUnary(context.Background(), connect.NewRequest(&mgmtv1.GetSystemInfoRequest{})); err != nil {
		t.Fatalf("mTLS admin Mutate failed: %v", err)
	}

	mtlsViewerHTTP := &http.Client{
		Transport: &http.Transport{
			TLSClientConfig: &tls.Config{
				RootCAs:      pki.caPool,
				Certificates: []tls.Certificate{pki.issueClientCert(t, "monitor-1", "viewer")},
			},
		},
	}
	mtlsViewerSys := mgmtv1connect.NewSystemServiceClient(mtlsViewerHTTP, ts.URL)
	if _, err := mtlsViewerSys.GetSystemInfo(context.Background(), connect.NewRequest(&mgmtv1.GetSystemInfoRequest{})); err != nil {
		t.Fatalf("mTLS viewer GetSystemInfo failed: %v", err)
	}
	if fakeSys.lastPrincipal.Method != "mtls" || fakeSys.lastPrincipal.Subject != "monitor-1" || fakeSys.lastPrincipal.Role != RoleViewer {
		t.Fatalf("unexpected mTLS principal: %+v", fakeSys.lastPrincipal)
	}
	mtlsViewerMut := connect.NewClient[mgmtv1.GetSystemInfoRequest, mgmtv1.GetSystemInfoResponse](mtlsViewerHTTP, ts.URL+mutateProc)
	if _, err := mtlsViewerMut.CallUnary(context.Background(), connect.NewRequest(&mgmtv1.GetSystemInfoRequest{})); connect.CodeOf(err) != connect.CodePermissionDenied {
		t.Fatalf("mTLS viewer Mutate code = %v, want PermissionDenied", connect.CodeOf(err))
	}

	// 7. mTLS client whose HTTP stack attaches a non-Bearer Authorization
	// header still authenticates via its verified client certificate.
	nonBearerReq := connect.NewRequest(&mgmtv1.GetSystemInfoRequest{})
	nonBearerReq.Header().Set("Authorization", "Basic dXNlcjpwYXNz")
	if _, err := mtlsViewerSys.GetSystemInfo(context.Background(), nonBearerReq); err != nil {
		t.Fatalf("mTLS with non-Bearer Authorization header failed: %v", err)
	}
}

func TestAuthInsecureLabMode(t *testing.T) {
	srv := NewServer(AuthConfig{Insecure: true})
	path, handler := mgmtv1connect.NewSystemServiceHandler(&fakeSystemHandler{}, srv.HandlerOptions()...)
	srv.HandleConnect(path, handler)

	ts := httptest.NewServer(srv.Handler())
	defer ts.Close()

	client := mgmtv1connect.NewSystemServiceClient(ts.Client(), ts.URL)
	if _, err := client.GetSystemInfo(context.Background(), connect.NewRequest(&mgmtv1.GetSystemInfoRequest{})); err != nil {
		t.Fatalf("insecure GetSystemInfo failed: %v", err)
	}
}

func TestConnectCodeToHTTPStatus(t *testing.T) {
	cases := []struct {
		code connect.Code
		want int
	}{
		{connect.CodeCanceled, http.StatusRequestTimeout},
		{connect.CodeInvalidArgument, http.StatusBadRequest},
		{connect.CodeOutOfRange, http.StatusBadRequest},
		{connect.CodeDeadlineExceeded, http.StatusGatewayTimeout},
		{connect.CodeNotFound, http.StatusNotFound},
		{connect.CodeAlreadyExists, http.StatusConflict},
		{connect.CodeAborted, http.StatusConflict},
		{connect.CodePermissionDenied, http.StatusForbidden},
		{connect.CodeResourceExhausted, http.StatusTooManyRequests},
		{connect.CodeFailedPrecondition, http.StatusPreconditionFailed},
		{connect.CodeUnimplemented, http.StatusNotImplemented},
		{connect.CodeUnavailable, http.StatusServiceUnavailable},
		{connect.CodeUnauthenticated, http.StatusUnauthorized},
		{connect.CodeInternal, http.StatusInternalServerError},
	}
	for _, tc := range cases {
		if got := connectCodeToHTTPStatus(tc.code); got != tc.want {
			t.Errorf("connectCodeToHTTPStatus(%v) = %d, want %d", tc.code, got, tc.want)
		}
	}
}
