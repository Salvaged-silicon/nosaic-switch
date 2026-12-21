/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"testing"

	"connectrpc.com/connect"

	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1"
	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1/mgmtv1connect"
	"github.com/salvaged-silicon/nosaic-switch/internal/upgrade"
)

func newFileBackedTestDisk(t *testing.T, active string) (upgrade.Disk, string) {
	t.Helper()
	bootDir := filepath.Join(t.TempDir(), "boot")
	if err := os.MkdirAll(filepath.Join(bootDir, "boot"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(bootDir, "boot", "active"), []byte(active+"\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	return upgrade.Disk{Path: bootDir, Data: bootDir, Files: true}, bootDir
}

func fakeSquashfsBytes(size int) []byte {
	b := make([]byte, size)
	copy(b, []byte{'h', 's', 'q', 's'})
	return b
}

func TestUpgradeServiceAndStreamingImageUpload(t *testing.T) {
	disk, bootDir := newFileBackedTestDisk(t, "a")
	healthy := false

	tokens := NewTokenStore(filepath.Join(t.TempDir(), "tokens"))
	adminTok, _, err := tokens.Add("ops", RoleAdmin)
	if err != nil {
		t.Fatal(err)
	}
	viewerTok, _, err := tokens.Add("mon", RoleViewer)
	if err != nil {
		t.Fatal(err)
	}

	srv := NewServer(AuthConfig{Tokens: tokens})
	RegisterUpgrade(srv, UpgradeDeps{
		OpenDisk: func() (upgrade.Disk, error) { return disk, nil },
		HealthCheck: func() error {
			if !healthy {
				return errors.New("datapath not converged")
			}
			return nil
		},
		UploadTempDir:  t.TempDir(),
		MaxUploadBytes: 64 * 1024,
	})
	ts := httptest.NewServer(srv.Handler())
	defer ts.Close()

	ctx := context.Background()
	cli := mgmtv1connect.NewUpgradeServiceClient(ts.Client(), ts.URL)

	// 1. Viewer can read status, but is refused on Commit, Confirm, and PUT upload.
	st, err := cli.GetUpgradeStatus(ctx, authReq(&mgmtv1.GetUpgradeStatusRequest{}, viewerTok))
	if err != nil || st.Msg.GetActiveSlot() != "a" || st.Msg.GetInactiveSlot() != "b" || st.Msg.GetTrialSlot() != "" {
		t.Fatalf("initial GetUpgradeStatus = (%+v, %v)", st.Msg, err)
	}
	if _, err := cli.CommitUpgrade(ctx, authReq(&mgmtv1.CommitUpgradeRequest{}, viewerTok)); connect.CodeOf(err) != connect.CodePermissionDenied {
		t.Fatalf("viewer CommitUpgrade code = %v, want PermissionDenied", connect.CodeOf(err))
	}
	if _, err := cli.ConfirmUpgrade(ctx, authReq(&mgmtv1.ConfirmUpgradeRequest{}, viewerTok)); connect.CodeOf(err) != connect.CodePermissionDenied {
		t.Fatalf("viewer ConfirmUpgrade code = %v, want PermissionDenied", connect.CodeOf(err))
	}

	putReq, _ := http.NewRequest(http.MethodPut, ts.URL+"/v1/upgrade/image", bytes.NewReader(fakeSquashfsBytes(4096)))
	putReq.Header.Set("Authorization", "Bearer "+viewerTok)
	putResp, err := ts.Client().Do(putReq)
	if err != nil || putResp.StatusCode != http.StatusForbidden {
		t.Fatalf("viewer PUT /v1/upgrade/image = (%v, %v), want 403", putResp, err)
	}
	putResp.Body.Close()

	// 2. Commit with nothing on trial -> FailedPrecondition.
	if _, err := cli.CommitUpgrade(ctx, authReq(&mgmtv1.CommitUpgradeRequest{}, adminTok)); connect.CodeOf(err) != connect.CodeFailedPrecondition {
		t.Fatalf("CommitUpgrade with no trial: code = %v, want FailedPrecondition", connect.CodeOf(err))
	}

	// 3. Refusing active slot overwrite (slot=a) -> 412 Precondition Failed.
	activeReq, _ := http.NewRequest(http.MethodPut, ts.URL+"/v1/upgrade/image?slot=a", bytes.NewReader(fakeSquashfsBytes(4096)))
	activeReq.Header.Set("Authorization", "Bearer "+adminTok)
	activeResp, err := ts.Client().Do(activeReq)
	if err != nil || activeResp.StatusCode != http.StatusPreconditionFailed {
		t.Fatalf("PUT active slot status = (%v, %v), want 412", activeResp, err)
	}
	activeResp.Body.Close()

	// 4. Non-squashfs image rejected with 400 Bad Request.
	badImgReq, _ := http.NewRequest(http.MethodPut, ts.URL+"/v1/upgrade/image", bytes.NewReader([]byte("not a squashfs")))
	badImgReq.Header.Set("Authorization", "Bearer "+adminTok)
	badImgResp, err := ts.Client().Do(badImgReq)
	if err != nil || badImgResp.StatusCode != http.StatusBadRequest {
		t.Fatalf("PUT non-squashfs status = (%v, %v), want 400", badImgResp, err)
	}
	badImgResp.Body.Close()

	// 5. Oversized upload rejected with 413 Request Entity Too Large.
	bigReq, _ := http.NewRequest(http.MethodPut, ts.URL+"/v1/upgrade/image", bytes.NewReader(fakeSquashfsBytes(64*1024+16)))
	bigReq.Header.Set("Authorization", "Bearer "+adminTok)
	bigResp, err := ts.Client().Do(bigReq)
	if err != nil || bigResp.StatusCode != http.StatusRequestEntityTooLarge {
		t.Fatalf("PUT oversized status = (%v, %v), want 413", bigResp, err)
	}
	bigResp.Body.Close()

	// 6. Valid squashfs image uploads into inactive slot b and marks trial.
	img := fakeSquashfsBytes(8192)
	okReq, _ := http.NewRequest(http.MethodPut, ts.URL+"/v1/upgrade/image", bytes.NewReader(img))
	okReq.Header.Set("Authorization", "Bearer "+adminTok)
	okResp, err := ts.Client().Do(okReq)
	if err != nil || okResp.StatusCode != http.StatusOK {
		t.Fatalf("PUT valid image status = (%v, %v), want 200", okResp, err)
	}
	var uploadRes struct {
		OK    bool   `json:"ok"`
		Slot  string `json:"slot"`
		Bytes int    `json:"bytes"`
	}
	if err := json.NewDecoder(okResp.Body).Decode(&uploadRes); err != nil {
		t.Fatal(err)
	}
	okResp.Body.Close()
	if !uploadRes.OK || uploadRes.Slot != "b" || uploadRes.Bytes != len(img) {
		t.Fatalf("unexpected upload response: %+v", uploadRes)
	}
	if _, err := os.Stat(filepath.Join(bootDir, "nosaic-slot-b.sqsh")); err != nil {
		t.Fatalf("slot b image file missing: %v", err)
	}

	st, err = cli.GetUpgradeStatus(ctx, authReq(&mgmtv1.GetUpgradeStatusRequest{}, viewerTok))
	if err != nil || st.Msg.GetActiveSlot() != "a" || st.Msg.GetTrialSlot() != "b" {
		t.Fatalf("post-upload GetUpgradeStatus = (%+v, %v)", st.Msg, err)
	}

	// 7. ConfirmUpgrade declines when HealthCheck fails (trial remains pending).
	declined, err := cli.ConfirmUpgrade(ctx, authReq(&mgmtv1.ConfirmUpgradeRequest{}, adminTok))
	if err != nil || declined.Msg.GetConfirmed() || declined.Msg.GetHealthy() {
		t.Fatalf("unhealthy ConfirmUpgrade = (%+v, %v)", declined.Msg, err)
	}

	// 8. ConfirmUpgrade commits slot b once HealthCheck passes.
	healthy = true
	confirmed, err := cli.ConfirmUpgrade(ctx, authReq(&mgmtv1.ConfirmUpgradeRequest{}, adminTok))
	if err != nil || !confirmed.Msg.GetConfirmed() || !confirmed.Msg.GetHealthy() || confirmed.Msg.GetCommittedSlot() != "b" {
		t.Fatalf("healthy ConfirmUpgrade = (%+v, %v)", confirmed.Msg, err)
	}
	st, err = cli.GetUpgradeStatus(ctx, authReq(&mgmtv1.GetUpgradeStatusRequest{}, viewerTok))
	if err != nil || st.Msg.GetActiveSlot() != "b" || st.Msg.GetTrialSlot() != "" {
		t.Fatalf("post-confirm GetUpgradeStatus = (%+v, %v)", st.Msg, err)
	}

	// 9. Explicit CommitUpgrade on a fresh trial into slot a works directly.
	okReqA, _ := http.NewRequest(http.MethodPut, ts.URL+"/v1/upgrade/image", bytes.NewReader(img))
	okReqA.Header.Set("Authorization", "Bearer "+adminTok)
	okRespA, err := ts.Client().Do(okReqA)
	if err != nil || okRespA.StatusCode != http.StatusOK {
		t.Fatalf("PUT slot a status = (%v, %v), want 200", okRespA, err)
	}
	okRespA.Body.Close()

	committed, err := cli.CommitUpgrade(ctx, authReq(&mgmtv1.CommitUpgradeRequest{}, adminTok))
	if err != nil || committed.Msg.GetCommittedSlot() != "a" {
		t.Fatalf("CommitUpgrade(a) = (%+v, %v)", committed.Msg, err)
	}
}

func TestClassifyUpgradeErrSentinels(t *testing.T) {
	cases := []struct {
		err  error
		want connect.Code
	}{
		{upgrade.ErrUnknownSlot, connect.CodeInvalidArgument},
		{upgrade.ErrNotSquashfs, connect.CodeInvalidArgument},
		{upgrade.ErrImageTooLarge, connect.CodeInvalidArgument},
		{upgrade.ErrActiveSlot, connect.CodeFailedPrecondition},
		{upgrade.ErrNoTrial, connect.CodeFailedPrecondition},
	}
	for _, tc := range cases {
		if got := connect.CodeOf(ToConnectError(classifyUpgradeErr(tc.err))); got != tc.want {
			t.Errorf("classifyUpgradeErr(%v) code = %v, want %v", tc.err, got, tc.want)
		}
	}
}
