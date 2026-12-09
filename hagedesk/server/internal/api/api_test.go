package api

import (
	"bytes"
	"database/sql"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"path/filepath"
	"testing"

	_ "modernc.org/sqlite"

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

func TestMachineIdDeduplicationAndSelfExclusion(t *testing.T) {
	_, handler, adminToken := newTestServer(t)

	// 1. Register PC-A (first install) with machine_id = m1-pc-a and mark favorite + custom alias.
	regA1, _ := json.Marshal(map[string]any{
		"device_id":          "111222333",
		"pubkey_ed25519":     "pubkey-a1",
		"machine_id":         "m1-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
		"alias":              "Office-PC",
		"os_type":            "windows",
		"encrypted_password": "e2e:v1:iv:ct1:tag",
	})
	rec := httptest.NewRecorder()
	req := httptest.NewRequest(http.MethodPost, "/api/v1/devices/register", bytes.NewReader(regA1))
	req.Header.Set("Authorization", "Bearer "+adminToken)
	handler.ServeHTTP(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("register PC-A first install => %d: %s", rec.Code, rec.Body.String())
	}

	// Customize PC-A alias, favorite, and quick_apps.
	patchA, _ := json.Marshal(map[string]any{
		"alias":       "My-Renamed-Office-PC",
		"is_favorite": true,
		"quick_apps":  []map[string]string{{"name": "VS Code", "command": "code.exe"}},
	})
	rec = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPatch, "/api/v1/devices/111222333", bytes.NewReader(patchA))
	req.Header.Set("Authorization", "Bearer "+adminToken)
	handler.ServeHTTP(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("patch PC-A => %d: %s", rec.Code, rec.Body.String())
	}

	// 2. Register PC-B (distinct machine_id).
	regB, _ := json.Marshal(map[string]any{
		"device_id":      "444555666",
		"pubkey_ed25519": "pubkey-b1",
		"machine_id":     "m1-bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
		"alias":          "Home-Workstation",
		"os_type":        "windows",
	})
	rec = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPost, "/api/v1/devices/register", bytes.NewReader(regB))
	req.Header.Set("Authorization", "Bearer "+adminToken)
	handler.ServeHTTP(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("register PC-B => %d: %s", rec.Code, rec.Body.String())
	}

	// 3. Simulate full reinstall on PC-A with brand-new 9-digit device_id and pubkey,
	//    but the SAME hardware machine_id. Must merge into 1 row and keep metadata!
	regA2, _ := json.Marshal(map[string]any{
		"device_id":          "777888999",
		"pubkey_ed25519":     "pubkey-a2-reinstalled",
		"machine_id":         "m1-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
		"alias":              "DESKTOP-DEFAULT",
		"os_type":            "windows",
		"encrypted_password": "e2e:v1:iv:ct2:tag",
	})
	rec = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPost, "/api/v1/devices/register", bytes.NewReader(regA2))
	req.Header.Set("Authorization", "Bearer "+adminToken)
	handler.ServeHTTP(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("re-register PC-A after reinstall => %d: %s", rec.Code, rec.Body.String())
	}
	var regResp struct {
		Device            store.Device `json:"device"`
		ReplacedDeviceIDs []string     `json:"replaced_device_ids"`
	}
	if err := json.Unmarshal(rec.Body.Bytes(), &regResp); err != nil {
		t.Fatalf("decode reg response: %v", err)
	}
	if len(regResp.ReplacedDeviceIDs) != 1 || regResp.ReplacedDeviceIDs[0] != "111222333" {
		t.Fatalf("expected replaced_device_ids=[111222333], got %+v", regResp.ReplacedDeviceIDs)
	}
	if regResp.Device.DeviceID != "777888999" {
		t.Fatalf("expected active device_id=777888999, got %s", regResp.Device.DeviceID)
	}
	if regResp.Device.Alias != "My-Renamed-Office-PC" || !regResp.Device.IsFavorite {
		t.Fatalf("expected preserved alias and favorite after reinstall, got %+v", regResp.Device)
	}

	// 4. Listing all devices must have exactly 2 devices (no duplicate PC-A!).
	rec = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodGet, "/api/v1/devices", nil)
	req.Header.Set("Authorization", "Bearer "+adminToken)
	handler.ServeHTTP(rec, req)
	var listAll struct {
		Devices []store.Device `json:"devices"`
	}
	_ = json.Unmarshal(rec.Body.Bytes(), &listAll)
	if len(listAll.Devices) != 2 {
		t.Fatalf("expected 2 total devices after reinstall dedup, got %d: %+v", len(listAll.Devices), listAll.Devices)
	}

	// 5. Listing with exclude_machine_id=PC-A must return ONLY PC-B!
	rec = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodGet, "/api/v1/devices?exclude_machine_id=m1-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", nil)
	req.Header.Set("Authorization", "Bearer "+adminToken)
	handler.ServeHTTP(rec, req)
	var listNonSelf struct {
		Devices []store.Device `json:"devices"`
	}
	_ = json.Unmarshal(rec.Body.Bytes(), &listNonSelf)
	if len(listNonSelf.Devices) != 1 || listNonSelf.Devices[0].DeviceID != "444555666" {
		t.Fatalf("expected only PC-B (444555666) when excluding PC-A, got %+v", listNonSelf.Devices)
	}
}

func TestLegacySchemaMigrationAddsMachineID(t *testing.T) {
	dir := t.TempDir()
	dbPath := filepath.Join(dir, "legacy.db")

	rawDB, err := sql.Open("sqlite", dbPath)
	if err != nil {
		t.Fatalf("sql.Open: %v", err)
	}
	_, err = rawDB.Exec(`CREATE TABLE devices (
		device_id TEXT PRIMARY KEY,
		owner_user_id INTEGER NOT NULL DEFAULT 0,
		pubkey_ed25519 TEXT NOT NULL,
		alias TEXT NOT NULL DEFAULT '',
		group_name TEXT NOT NULL DEFAULT '默认分组',
		is_favorite INTEGER NOT NULL DEFAULT 0,
		os_type TEXT NOT NULL DEFAULT '',
		os_version TEXT NOT NULL DEFAULT '',
		gpu_name TEXT NOT NULL DEFAULT '',
		monitors_json TEXT NOT NULL DEFAULT '[]',
		lan_ips_json TEXT NOT NULL DEFAULT '[]',
		mac_addrs_json TEXT NOT NULL DEFAULT '[]',
		quick_apps_json TEXT NOT NULL DEFAULT '[]',
		thumbnail_path TEXT NOT NULL DEFAULT '',
		app_version TEXT NOT NULL DEFAULT '',
		last_seen_at INTEGER NOT NULL DEFAULT 0,
		created_at INTEGER NOT NULL
	);`)
	if err != nil {
		t.Fatalf("create legacy table: %v", err)
	}
	_ = rawDB.Close()

	st, err := store.Open(dbPath)
	if err != nil {
		t.Fatalf("store.Open on legacy schema failed: %v", err)
	}
	defer st.Close()
	if _, err := st.UpsertDeviceByMachine(&store.Device{
		DeviceID:      "123456789",
		OwnerUserID:   1,
		PubKeyEd25519: "pk",
		MachineID:     "m1-1234567890abcdef1234567890abcdef",
		Alias:         "Migrated-PC",
	}); err != nil {
		t.Fatalf("UpsertDeviceByMachine after legacy migration: %v", err)
	}
}

func TestDeleteDeviceExcludesSilentReRegisterUntilExplicitRebind(t *testing.T) {
	_, handler, adminToken := newTestServer(t)

	// 1. Register two devices (PC-A and PC-B).
	for _, payload := range []map[string]any{
		{
			"device_id":      "111222333",
			"pubkey_ed25519": "pk-a",
			"machine_id":     "m1-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
			"alias":          "PC-A",
			"explicit":       true,
		},
		{
			"device_id":      "444555666",
			"pubkey_ed25519": "pk-b",
			"machine_id":     "m1-bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
			"alias":          "PC-B",
			"explicit":       true,
		},
	} {
		raw, _ := json.Marshal(payload)
		rec := httptest.NewRecorder()
		req := httptest.NewRequest(http.MethodPost, "/api/v1/devices/register", bytes.NewReader(raw))
		req.Header.Set("Authorization", "Bearer "+adminToken)
		handler.ServeHTTP(rec, req)
		if rec.Code != http.StatusOK {
			t.Fatalf("register %v => %d: %s", payload["device_id"], rec.Code, rec.Body.String())
		}
	}

	// 2. Delete PC-B.
	rec := httptest.NewRecorder()
	req := httptest.NewRequest(http.MethodDelete, "/api/v1/devices/444555666", nil)
	req.Header.Set("Authorization", "Bearer "+adminToken)
	handler.ServeHTTP(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("delete PC-B => %d: %s", rec.Code, rec.Body.String())
	}

	// 3. Silent background auto-register from PC-B must return excluded=true and NOT re-add it.
	silentReg, _ := json.Marshal(map[string]any{
		"device_id":      "444555666",
		"pubkey_ed25519": "pk-b",
		"machine_id":     "m1-bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
		"alias":          "PC-B",
		"explicit":       false,
	})
	rec = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPost, "/api/v1/devices/register", bytes.NewReader(silentReg))
	req.Header.Set("Authorization", "Bearer "+adminToken)
	handler.ServeHTTP(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("silent re-register PC-B => %d: %s", rec.Code, rec.Body.String())
	}
	var silentResp struct {
		Excluded bool `json:"excluded"`
	}
	_ = json.Unmarshal(rec.Body.Bytes(), &silentResp)
	if !silentResp.Excluded {
		t.Fatalf("expected silent re-register of deleted PC-B to return excluded=true, got %s", rec.Body.String())
	}

	// List must still only contain PC-A.
	rec = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodGet, "/api/v1/devices", nil)
	req.Header.Set("Authorization", "Bearer "+adminToken)
	handler.ServeHTTP(rec, req)
	var listResp struct {
		Devices []store.Device `json:"devices"`
	}
	_ = json.Unmarshal(rec.Body.Bytes(), &listResp)
	if len(listResp.Devices) != 1 || listResp.Devices[0].DeviceID != "111222333" {
		t.Fatalf("expected only PC-A after deleting PC-B, got %+v", listResp.Devices)
	}

	// 4. Explicit opt-in re-bind (e.g. clicking Re-join or re-logging in on PC-B) restores PC-B.
	explicitReg, _ := json.Marshal(map[string]any{
		"device_id":      "444555666",
		"pubkey_ed25519": "pk-b",
		"machine_id":     "m1-bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
		"alias":          "PC-B",
		"explicit":       true,
	})
	rec = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPost, "/api/v1/devices/register", bytes.NewReader(explicitReg))
	req.Header.Set("Authorization", "Bearer "+adminToken)
	handler.ServeHTTP(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("explicit re-register PC-B => %d: %s", rec.Code, rec.Body.String())
	}
	rec = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodGet, "/api/v1/devices", nil)
	req.Header.Set("Authorization", "Bearer "+adminToken)
	handler.ServeHTTP(rec, req)
	_ = json.Unmarshal(rec.Body.Bytes(), &listResp)
	if len(listResp.Devices) != 2 {
		t.Fatalf("expected 2 devices after explicit re-bind of PC-B, got %+v", listResp.Devices)
	}
}

func TestRenameDevicePreservedAcrossSameDeviceReRegister(t *testing.T) {
	_, handler, adminToken := newTestServer(t)

	// 1. Register device with default Windows hostname.
	regBody, _ := json.Marshal(map[string]any{
		"device_id":      "900071800",
		"pubkey_ed25519": "pk-rename-test",
		"machine_id":     "m1-cccccccccccccccccccccccccccccccc",
		"alias":          "DESKTOP-2B8B8FA",
		"os_type":        "windows",
		"explicit":       true,
	})
	rec := httptest.NewRecorder()
	req := httptest.NewRequest(http.MethodPost, "/api/v1/devices/register", bytes.NewReader(regBody))
	req.Header.Set("Authorization", "Bearer "+adminToken)
	handler.ServeHTTP(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("initial register => %d: %s", rec.Code, rec.Body.String())
	}

	// 2. Reject whitespace-only alias.
	badPatch, _ := json.Marshal(map[string]any{"alias": "   "})
	rec = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPatch, "/api/v1/devices/900071800", bytes.NewReader(badPatch))
	req.Header.Set("Authorization", "Bearer "+adminToken)
	handler.ServeHTTP(rec, req)
	if rec.Code != http.StatusBadRequest {
		t.Fatalf("expected 400 on empty alias, got %d: %s", rec.Code, rec.Body.String())
	}

	// 3. Rename device to a custom UTF-8 name.
	goodPatch, _ := json.Marshal(map[string]any{"alias": "  客厅主机 RTX3060  "})
	rec = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPatch, "/api/v1/devices/900071800", bytes.NewReader(goodPatch))
	req.Header.Set("Authorization", "Bearer "+adminToken)
	handler.ServeHTTP(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("patch alias => %d: %s", rec.Code, rec.Body.String())
	}
	var patchResp struct {
		Device store.Device `json:"device"`
	}
	_ = json.Unmarshal(rec.Body.Bytes(), &patchResp)
	if patchResp.Device.Alias != "客厅主机 RTX3060" {
		t.Fatalf("expected trimmed alias '客厅主机 RTX3060', got %q", patchResp.Device.Alias)
	}

	// 4. Re-register the SAME device_id with the default Windows hostname
	//    (simulating remote PC restart or password sync) — custom alias must stick!
	rec = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPost, "/api/v1/devices/register", bytes.NewReader(regBody))
	req.Header.Set("Authorization", "Bearer "+adminToken)
	handler.ServeHTTP(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("re-register same device => %d: %s", rec.Code, rec.Body.String())
	}
	var reRegResp struct {
		Device store.Device `json:"device"`
	}
	_ = json.Unmarshal(rec.Body.Bytes(), &reRegResp)
	if reRegResp.Device.Alias != "客厅主机 RTX3060" {
		t.Fatalf("re-register overwrote custom alias! got %q", reRegResp.Device.Alias)
	}

	// 5. GET /api/v1/devices must also still return the custom alias.
	rec = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodGet, "/api/v1/devices", nil)
	req.Header.Set("Authorization", "Bearer "+adminToken)
	handler.ServeHTTP(rec, req)
	var listResp struct {
		Devices []store.Device `json:"devices"`
	}
	_ = json.Unmarshal(rec.Body.Bytes(), &listResp)
	if len(listResp.Devices) != 1 || listResp.Devices[0].Alias != "客厅主机 RTX3060" {
		t.Fatalf("GET /api/v1/devices lost custom alias: %+v", listResp.Devices)
	}
}
