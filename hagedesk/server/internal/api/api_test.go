package api

import (
	"bytes"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"path/filepath"
	"testing"

	"github.com/hagedesk/hagedesk-server/internal/auth"
	"github.com/hagedesk/hagedesk-server/internal/config"
	"github.com/hagedesk/hagedesk-server/internal/store"
)

func newTestServer(t *testing.T) (*Server, http.Handler, string) {
	t.Helper()
	dir := t.TempDir()
	cfg := &config.Config{
		ServerName:          "HageDesk-Test",
		Domain:              "desk.hage.pw",
		SignalHost:          "desk.hage.pw",
		SignalPort:          9099,
		TurnDomain:          "turn.hage.pw",
		TurnPort:            3478,
		PreferredPublicPort: 9443,
		TLSMode:             "off",
		RegisterMode:        "open",
		RelayMaxBitrateBps:  1400000,
		DataDir:             dir,
		CertsDir:            filepath.Join(dir, "certs"),
		BinariesDir:         filepath.Join(dir, "binaries"),
		ThumbnailsDir:       filepath.Join(dir, "thumbnails"),
	}
	st, err := store.Open(filepath.Join(dir, "hub.db"))
	if err != nil {
		t.Fatalf("store.Open: %v", err)
	}
	t.Cleanup(func() { _ = st.Close() })

	pub, priv, err := auth.GenerateEd25519KeyPair()
	if err != nil {
		t.Fatalf("keygen: %v", err)
	}
	hash, _ := auth.HashPassword("adminpass123")
	u, err := st.CreateUser("admin", hash, "admin")
	if err != nil {
		t.Fatalf("create admin: %v", err)
	}
	srv := New(cfg, st, nil, []byte("test-jwt-secret-32-bytes-minimum!!"), pub, priv)
	acc, _, err := srv.issueTokens(u)
	if err != nil {
		t.Fatalf("issueTokens: %v", err)
	}
	return srv, srv.Handler(), acc
}

func TestHubEndToEndWorkflow(t *testing.T) {
	_, handler, adminToken := newTestServer(t)

	// 1. Health + version.json + server info
	for _, path := range []string{"/health", "/version.json", "/api/v1/server/info", "/api/v1/client/gpu-blacklist"} {
		rec := httptest.NewRecorder()
		req := httptest.NewRequest(http.MethodGet, path, nil)
		handler.ServeHTTP(rec, req)
		if rec.Code != http.StatusOK {
			t.Fatalf("GET %s => %d: %s", path, rec.Code, rec.Body.String())
		}
	}

	// 2. Register a device with E2E encrypted password ciphertext
	regBody, _ := json.Marshal(map[string]any{
		"device_id":          "400002798",
		"pubkey_ed25519":     "deadbeef01",
		"alias":              "G1-Workstation",
		"os_type":            "windows",
		"gpu_name":           "NVIDIA GeForce RTX 2060",
		"encrypted_password": "e2e:v1:aesgcm:ciphertext_sample",
	})
	rec := httptest.NewRecorder()
	req := httptest.NewRequest(http.MethodPost, "/api/v1/devices/register", bytes.NewReader(regBody))
	req.Header.Set("Authorization", "Bearer "+adminToken)
	handler.ServeHTTP(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("register device => %d: %s", rec.Code, rec.Body.String())
	}

	// 3. Fetch E2E encrypted password vault for the device
	rec = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodGet, "/api/v1/devices/400002798/vault", nil)
	req.Header.Set("Authorization", "Bearer "+adminToken)
	handler.ServeHTTP(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("get vault => %d: %s", rec.Code, rec.Body.String())
	}
	var vaultResp map[string]any
	_ = json.Unmarshal(rec.Body.Bytes(), &vaultResp)
	if vaultResp["encrypted_password"] != "e2e:v1:aesgcm:ciphertext_sample" {
		t.Fatalf("unexpected vault ciphertext: %+v", vaultResp)
	}
	if int(vaultResp["signal_port"].(float64)) != 9099 {
		t.Fatalf("unexpected signal_port: %+v", vaultResp)
	}

	// 4. Legacy 6-digit assist & unauthenticated redeem endpoints must be disabled (404)
	for _, ep := range []string{"/api/v1/codes/assist", "/api/v1/codes/redeem"} {
		rec = httptest.NewRecorder()
		req = httptest.NewRequest(http.MethodPost, ep, bytes.NewReader([]byte(`{"code":"123456"}`)))
		req.Header.Set("Authorization", "Bearer "+adminToken)
		handler.ServeHTTP(rec, req)
		if rec.Code != http.StatusNotFound && rec.Code != http.StatusMethodNotAllowed {
			t.Fatalf("expected disabled endpoint %s to return 404/405, got %d", ep, rec.Code)
		}
	}

	// 5. Anonymous device registration must be rejected (401)
	anonBody, _ := json.Marshal(map[string]any{
		"device_id":      "999888777",
		"pubkey_ed25519": "deadbeef02",
		"alias":          "<img src=x onerror=alert(1)>",
	})
	rec = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPost, "/api/v1/devices/register", bytes.NewReader(anonBody))
	handler.ServeHTTP(rec, req)
	if rec.Code != http.StatusUnauthorized {
		t.Fatalf("expected anonymous device register to return 401, got %d", rec.Code)
	}

	// 6. Another user cannot hijack an already-owned device even with the same pubkey
	userRegBody, _ := json.Marshal(map[string]any{
		"username": "bob",
		"password": "password123",
	})
	rec = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPost, "/api/v1/auth/register", bytes.NewReader(userRegBody))
	handler.ServeHTTP(rec, req)
	if rec.Code != http.StatusCreated {
		t.Fatalf("register bob => %d: %s", rec.Code, rec.Body.String())
	}
	var bobResp map[string]any
	_ = json.Unmarshal(rec.Body.Bytes(), &bobResp)
	bobToken := bobResp["access_token"].(string)

	rec = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPost, "/api/v1/devices/register", bytes.NewReader(regBody))
	req.Header.Set("Authorization", "Bearer "+bobToken)
	handler.ServeHTTP(rec, req)
	if rec.Code != http.StatusForbidden {
		t.Fatalf("expected cross-account device hijack to return 403, got %d: %s", rec.Code, rec.Body.String())
	}

	// 7. One-time bind code works once via /api/v1/devices/register and fails on replay
	rec = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPost, "/api/v1/codes/bind", bytes.NewReader([]byte(`{}`)))
	req.Header.Set("Authorization", "Bearer "+bobToken)
	handler.ServeHTTP(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("create bind code => %d: %s", rec.Code, rec.Body.String())
	}
	var bindResp map[string]any
	_ = json.Unmarshal(rec.Body.Bytes(), &bindResp)
	bindCode := bindResp["bind_code"].(string)

	bindDevBody, _ := json.Marshal(map[string]any{
		"device_id":      "500001234",
		"pubkey_ed25519": "cafebabe01",
		"alias":          "Bob-Laptop",
		"bind_code":      bindCode,
	})
	rec = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPost, "/api/v1/devices/register", bytes.NewReader(bindDevBody))
	handler.ServeHTTP(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("register via bind_code => %d: %s", rec.Code, rec.Body.String())
	}
	// Replay must fail
	rec = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPost, "/api/v1/devices/register", bytes.NewReader(bindDevBody))
	handler.ServeHTTP(rec, req)
	if rec.Code != http.StatusForbidden {
		t.Fatalf("expected bind_code replay to fail with 403, got %d", rec.Code)
	}

	// 8. Admin HTML sets CSP header and login sets HttpOnly session cookie
	rec = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodGet, "/admin", nil)
	handler.ServeHTTP(rec, req)
	if rec.Header().Get("Content-Security-Policy") == "" {
		t.Fatalf("expected Content-Security-Policy header on /admin")
	}
	if rec.Header().Get("Access-Control-Allow-Origin") == "*" {
		t.Fatalf("wildcard CORS must not be emitted")
	}
}
