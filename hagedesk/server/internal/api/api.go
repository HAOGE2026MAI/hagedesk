package api

import (
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/hagedesk/hagedesk-server/internal/auth"
	"github.com/hagedesk/hagedesk-server/internal/config"
	"github.com/hagedesk/hagedesk-server/internal/signal"
	"github.com/hagedesk/hagedesk-server/internal/stamper"
	"github.com/hagedesk/hagedesk-server/internal/store"
	"github.com/hagedesk/hagedesk-server/internal/tlsutil"
	"github.com/hagedesk/hagedesk-server/internal/turn"
	"github.com/hagedesk/hagedesk-server/internal/web"
)

const ServerVersion = "1.0.0-hub"

const DefaultGPUBlacklistJSON = `{
  "version": 1,
  "disable_h265_decoder": [
    {
      "platforms": ["windows"],
      "graphic_cards": ["GTX\\s*[6-9]", "GT\\s*[6-9]", "NVIDIA\\s*QUADRO\\s*[KM]"]
    }
  ],
  "disable_av1_encoder": []
}`

type Server struct {
	Cfg           *config.Config
	Store         *store.Store
	Hub           *signal.Hub
	TLS           *tlsutil.Bundle
	JWTSecret     []byte
	ServerPubHex  string
	ServerPrivHex string
	StartedAt     time.Time

	rateMu       sync.Mutex
	rateHit      map[string][]time.Time
	lastRateGC   time.Time
	argonSem     chan struct{}
}

func New(cfg *config.Config, st *store.Store, tlsBundle *tlsutil.Bundle, jwtSecret []byte, pubHex, privHex string) *Server {
	s := &Server{
		Cfg:           cfg,
		Store:         st,
		TLS:           tlsBundle,
		JWTSecret:     jwtSecret,
		ServerPubHex:  pubHex,
		ServerPrivHex: privHex,
		StartedAt:     time.Now(),
		rateHit:       make(map[string][]time.Time),
		lastRateGC:    time.Now(),
		argonSem:      make(chan struct{}, 4),
	}
	s.Hub = signal.NewHub(cfg, st, jwtSecret, s.RelayMaxBitrateBps)
	return s
}

func (s *Server) ServerName() string {
	if v, ok, _ := s.Store.GetSetting("server_name"); ok && v != "" {
		return v
	}
	return s.Cfg.ServerName
}

func (s *Server) RegisterMode() string {
	if v, ok, _ := s.Store.GetSetting("register_mode"); ok && v != "" {
		return v
	}
	return s.Cfg.RegisterMode
}

func (s *Server) RelayMaxBitrateBps() int64 {
	if v, ok, _ := s.Store.GetSetting("relay_max_bitrate_bps"); ok && v != "" {
		if n, err := strconv.ParseInt(v, 10, 64); err == nil && n >= 200000 {
			return n
		}
	}
	return s.Cfg.RelayMaxBitrateBps
}

func (s *Server) GPUBlacklistJSON() string {
	if v, ok, _ := s.Store.GetSetting("gpu_blacklist_json"); ok && v != "" {
		return v
	}
	return DefaultGPUBlacklistJSON
}

func (s *Server) buildServerProfile(inviteCode string, compact bool) stamper.ServerProfile {
	host := s.Cfg.PublicHost()
	schemeHTTP := "https"
	schemeWS := "wss"
	if s.Cfg.TLSMode == "off" {
		schemeHTTP = "http"
		schemeWS = "ws"
	}

	fmtURL := func(scheme string, port int, path string) string {
		if (scheme == "https" || scheme == "wss") && port == 443 {
			return fmt.Sprintf("%s://%s%s", scheme, host, path)
		}
		if (scheme == "http" || scheme == "ws") && port == 80 {
			return fmt.Sprintf("%s://%s%s", scheme, host, path)
		}
		return fmt.Sprintf("%s://%s:%d%s", scheme, host, port, path)
	}

	primaryPort := s.Cfg.PreferredPublicPort
	hubURL := fmtURL(schemeHTTP, primaryPort, "")
	hubWSURL := fmtURL(schemeWS, primaryPort, "/ws/hub")

	prof := stamper.ServerProfile{
		Version:            2,
		Name:               s.ServerName(),
		SignalHost:         s.Cfg.EffectiveSignalHost(),
		SignalPort:         s.Cfg.SignalPort,
		HubURL:             hubURL,
		HubWSURL:           hubWSURL,
		TurnHost:           s.Cfg.TurnHost(),
		TurnPort:           s.Cfg.TurnPort,
		RelayMaxBitrateBps: s.RelayMaxBitrateBps(),
		ServerPubKey:       s.ServerPubHex,
		InviteCode:         inviteCode,
	}
	if s.TLS != nil && !s.TLS.UsingACME && !s.TLS.UsingExternalCert {
		prof.LeafSPKIPinHex = s.TLS.LeafSPKIPinHex
		if !compact {
			prof.CAPEM = s.TLS.RootCAPEM
		}
	}
	return prof
}

func (s *Server) BuildConfigToken(inviteCode string) (string, error) {
	return stamper.EncodeToken(s.buildServerProfile(inviteCode, false), s.ServerPrivHex)
}

func (s *Server) BuildCompactConfigToken(inviteCode string) (string, error) {
	return stamper.EncodeToken(s.buildServerProfile(inviteCode, true), s.ServerPrivHex)
}

func (s *Server) Handler() http.Handler {
	mux := http.NewServeMux()

	// Health & Web Portal
	mux.HandleFunc("GET /health", s.handleHealth)
	mux.HandleFunc("GET /", s.handleAdminHTML)
	mux.HandleFunc("GET /admin", s.handleAdminHTML)
	mux.HandleFunc("GET /ws/hub", s.Hub.ServeWS)
	mux.HandleFunc("GET /ws/signal", s.Hub.ServeWS) // Backward-compatible alias
	mux.HandleFunc("GET /version.json", s.handleVersionJSON)
	mux.HandleFunc("GET /api/v1/version.json", s.handleVersionJSON)
	mux.HandleFunc("GET /downloads/{filename}", s.handleDownloadFile)

	// Public Server & Client Bootstrap
	mux.HandleFunc("GET /api/v1/server/info", s.handleServerInfo)
	mux.HandleFunc("GET /api/v1/client/config-token", s.handleConfigToken)
	mux.HandleFunc("GET /api/v1/client/gpu-blacklist", s.handleGPUBlacklist)
	mux.HandleFunc("GET /api/v1/client/download/{platform}", s.handleDownloadClient)

	// Auth
	mux.HandleFunc("POST /api/v1/auth/register", s.handleRegister)
	mux.HandleFunc("POST /api/v1/auth/login", s.handleLogin)
	mux.HandleFunc("POST /api/v1/auth/refresh", s.handleRefresh)
	mux.HandleFunc("POST /api/v1/auth/logout", s.handleLogout)
	mux.HandleFunc("GET /api/v1/auth/me", s.requireAuth(s.handleMe))

	// Devices & Account Fleet
	mux.HandleFunc("GET /api/v1/devices", s.requireAuth(s.handleListDevices))
	mux.HandleFunc("POST /api/v1/devices/register", s.handleRegisterDevice)
	mux.HandleFunc("PATCH /api/v1/devices/{id}", s.requireAuth(s.handlePatchDevice))
	mux.HandleFunc("DELETE /api/v1/devices/{id}", s.requireAuth(s.handleDeleteDevice))
	mux.HandleFunc("GET /api/v1/devices/{id}/vault", s.requireAuth(s.handleGetDeviceVault))
	mux.HandleFunc("PUT /api/v1/devices/{id}/vault", s.requireAuth(s.handlePutDeviceVault))
	mux.HandleFunc("POST /api/v1/devices/{id}/thumbnail", s.requireAuth(s.handleUploadThumbnail))
	mux.HandleFunc("GET /api/v1/devices/{id}/thumbnail", s.requireAuth(s.handleGetThumbnail))
	mux.HandleFunc("POST /api/v1/devices/{id}/wol", s.requireAuth(s.handleWOL))

	// One-Code Binding (6-digit assist code & unauthenticated /codes/redeem removed for security)
	mux.HandleFunc("POST /api/v1/codes/bind", s.requireAuth(s.handleCreateBindCode))

	// TURN Credentials REST
	mux.HandleFunc("GET /api/v1/turn/credentials", s.requireAuth(s.handleTurnCreds))

	// Admin Console APIs
	mux.HandleFunc("GET /api/v1/admin/overview", s.requireAdmin(s.handleAdminOverview))
	mux.HandleFunc("GET /api/v1/admin/users", s.requireAdmin(s.handleAdminUsers))
	mux.HandleFunc("POST /api/v1/admin/users", s.requireAdmin(s.handleAdminCreateUser))
	mux.HandleFunc("PATCH /api/v1/admin/users/{id}", s.requireAdmin(s.handleAdminPatchUser))
	mux.HandleFunc("GET /api/v1/admin/invites", s.requireAdmin(s.handleAdminListInvites))
	mux.HandleFunc("POST /api/v1/admin/invites", s.requireAdmin(s.handleAdminCreateInvite))
	mux.HandleFunc("GET /api/v1/admin/devices", s.requireAdmin(s.handleAdminDevices))
	mux.HandleFunc("POST /api/v1/admin/devices/{id}/kick", s.requireAdmin(s.handleAdminKickDevice))
	mux.HandleFunc("GET /api/v1/admin/sessions", s.requireAdmin(s.handleAdminSessions))
	mux.HandleFunc("GET /api/v1/admin/settings", s.requireAdmin(s.handleAdminGetSettings))
	mux.HandleFunc("PUT /api/v1/admin/settings", s.requireAdmin(s.handleAdminPutSettings))
	mux.HandleFunc("POST /api/v1/admin/binaries/{platform}", s.requireAdmin(s.handleAdminUploadBinary))

	return withMiddleware(mux)
}

func withMiddleware(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("X-Content-Type-Options", "nosniff")
		w.Header().Set("X-Frame-Options", "SAMEORIGIN")
		w.Header().Set("Referrer-Policy", "no-referrer")
		if r.Method == http.MethodOptions {
			w.WriteHeader(http.StatusNoContent)
			return
		}
		next.ServeHTTP(w, r)
	})
}

func clientIP(r *http.Request) string {
	host, _, err := net.SplitHostPort(strings.TrimSpace(r.RemoteAddr))
	if err == nil && host != "" {
		return host
	}
	return strings.TrimSpace(r.RemoteAddr)
}

func (s *Server) allowRate(key string, limit int, window time.Duration) bool {
	now := time.Now()
	s.rateMu.Lock()
	defer s.rateMu.Unlock()
	// Periodically evict stale rate-limit buckets so rateHit stays bounded.
	if now.Sub(s.lastRateGC) > 5*time.Minute || len(s.rateHit) > 4096 {
		for k, hits := range s.rateHit {
			kept := hits[:0]
			for _, t := range hits {
				if now.Sub(t) < 10*time.Minute {
					kept = append(kept, t)
				}
			}
			if len(kept) == 0 {
				delete(s.rateHit, k)
			} else {
				s.rateHit[k] = kept
			}
		}
		s.lastRateGC = now
	}
	prev := s.rateHit[key]
	kept := prev[:0]
	for _, t := range prev {
		if now.Sub(t) < window {
			kept = append(kept, t)
		}
	}
	if len(kept) >= limit {
		s.rateHit[key] = kept
		return false
	}
	s.rateHit[key] = append(kept, now)
	return true
}

func (s *Server) acquireArgonSlot(r *http.Request) bool {
	select {
	case s.argonSem <- struct{}{}:
		return true
	case <-r.Context().Done():
		return false
	case <-time.After(3 * time.Second):
		return false
	}
}

func (s *Server) releaseArgonSlot() {
	<-s.argonSem
}

func writeJSON(w http.ResponseWriter, status int, v any) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.WriteHeader(status)
	_ = json.NewEncoder(w).Encode(v)
}

func readJSON(r *http.Request, dst any, maxBytes int64) error {
	if maxBytes <= 0 {
		maxBytes = 64 * 1024
	}
	dec := json.NewDecoder(io.LimitReader(r.Body, maxBytes))
	return dec.Decode(dst)
}

const adminSessionCookieName = "hagedesk_session"

func (s *Server) extractUser(r *http.Request) (*store.User, error) {
	var tok string
	hdr := r.Header.Get("Authorization")
	if strings.HasPrefix(hdr, "Bearer ") {
		tok = strings.TrimSpace(strings.TrimPrefix(hdr, "Bearer "))
	} else if c, err := r.Cookie(adminSessionCookieName); err == nil && strings.TrimSpace(c.Value) != "" {
		tok = strings.TrimSpace(c.Value)
	}
	if tok == "" {
		return nil, errors.New("missing bearer token")
	}
	claims, err := auth.VerifyJWT(s.JWTSecret, tok)
	if err != nil {
		return nil, err
	}
	u, err := s.Store.GetUserByID(claims.Sub)
	if err != nil || u.Disabled {
		return nil, errors.New("account unavailable")
	}
	return u, nil
}

func (s *Server) requireAuth(fn func(http.ResponseWriter, *http.Request, *store.User)) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		u, err := s.extractUser(r)
		if err != nil {
			writeJSON(w, http.StatusUnauthorized, map[string]string{"error": err.Error()})
			return
		}
		fn(w, r, u)
	}
}

func (s *Server) requireAdmin(fn func(http.ResponseWriter, *http.Request, *store.User)) http.HandlerFunc {
	return s.requireAuth(func(w http.ResponseWriter, r *http.Request, u *store.User) {
		if u.Role != "admin" {
			writeJSON(w, http.StatusForbidden, map[string]string{"error": "admin required"})
			return
		}
		fn(w, r, u)
	})
}

func (s *Server) issueTokens(u *store.User) (accessToken, refreshToken string, err error) {
	now := time.Now().Unix()
	accessToken, err = auth.SignJWT(s.JWTSecret, auth.Claims{
		Sub:      u.ID,
		Username: u.Username,
		Role:     u.Role,
		Type:     "access",
		Iat:      now,
		Exp:      now + 3600*24, // 24h access token
	})
	if err != nil {
		return "", "", err
	}
	refreshToken = "hdrt_" + auth.RandomHex(32)
	err = s.Store.SaveRefreshToken(auth.SHA256Hex(refreshToken), u.ID, now+3600*24*30)
	return accessToken, refreshToken, err
}

// --- Handlers ---

func (s *Server) handleHealth(w http.ResponseWriter, r *http.Request) {
	online, watchers := s.Hub.OnlineCounts()
	writeJSON(w, http.StatusOK, map[string]any{
		"ok":              true,
		"service":         "hagedesk-hub",
		"version":         ServerVersion,
		"server_name":     s.ServerName(),
		"signal_host":     s.Cfg.EffectiveSignalHost(),
		"signal_port":     s.Cfg.SignalPort,
		"uptime_seconds":  int64(time.Since(s.StartedAt).Seconds()),
		"online_devices":  online,
		"active_watchers": watchers,
	})
}

func (s *Server) handleVersionJSON(w http.ResponseWriter, r *http.Request) {
	// Prefer a live manifest file placed in BinariesDir (e.g. /opt/hagedesk/data/binaries/version.json)
	// so new releases can update /version.json atomically without restarting the container.
	if s.Cfg.BinariesDir != "" {
		manifestPath := filepath.Join(s.Cfg.BinariesDir, "version.json")
		if raw, err := os.ReadFile(manifestPath); err == nil && len(raw) > 0 {
			w.Header().Set("Content-Type", "application/json; charset=utf-8")
			w.Header().Set("Cache-Control", "no-cache")
			_, _ = w.Write(raw)
			return
		}
	}
	if custom, ok, _ := s.Store.GetSetting("version_manifest_json"); ok && custom != "" {
		w.Header().Set("Content-Type", "application/json; charset=utf-8")
		w.Header().Set("Cache-Control", "no-cache")
		_, _ = w.Write([]byte(custom))
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{
		"version":     "1.0.1",
		"releaseName": "HageDesk v1.0.1",
		"releaseDate": "2026-12-07",
		"patch":       0,
		"downloads":   map[string]any{},
	})
}

func isAllowedDownloadArtifact(name string) bool {
	lower := strings.ToLower(name)
	for _, ext := range []string{".zip", ".exe", ".dmg", ".deb", ".appimage", ".tar.gz", ".json", ".sig", ".sha256"} {
		if strings.HasSuffix(lower, ext) {
			return true
		}
	}
	return false
}

func (s *Server) handleDownloadFile(w http.ResponseWriter, r *http.Request) {
	name := filepath.Base(r.PathValue("filename"))
	if name == "" || name == "." || name == ".." || strings.Contains(name, "/") || strings.Contains(name, "\\") ||
		!isAllowedDownloadArtifact(name) {
		http.NotFound(w, r)
		return
	}
	full := filepath.Join(s.Cfg.BinariesDir, name)
	if st, err := os.Stat(full); err != nil || st.IsDir() {
		http.NotFound(w, r)
		return
	}
	http.ServeFile(w, r, full)
}

func (s *Server) handleAdminHTML(w http.ResponseWriter, r *http.Request) {
	if r.URL.Path != "/" && r.URL.Path != "/admin" {
		http.NotFound(w, r)
		return
	}
	w.Header().Set("Content-Type", "text/html; charset=utf-8")
	w.Header().Set("Content-Security-Policy",
		"default-src 'self'; script-src 'self' 'unsafe-inline'; style-src 'self' 'unsafe-inline'; img-src 'self' data:; connect-src 'self'; object-src 'none'; base-uri 'none'; frame-ancestors 'self'")
	_, _ = w.Write(web.AdminHTML)
}

func (s *Server) handleServerInfo(w http.ResponseWriter, r *http.Request) {
	tok, _ := s.BuildConfigToken("")
	writeJSON(w, http.StatusOK, map[string]any{
		"name":                  s.ServerName(),
		"version":               ServerVersion,
		"domain":                s.Cfg.Domain,
		"signal_host":           s.Cfg.EffectiveSignalHost(),
		"signal_port":           s.Cfg.SignalPort,
		"turn_host":             s.Cfg.TurnHost(),
		"turn_port":             s.Cfg.TurnPort,
		"https_port":            s.Cfg.PreferredPublicPort,
		"alt_https_port":        s.Cfg.AltHTTPSPort,
		"register_mode":         s.RegisterMode(),
		"relay_max_bitrate_bps": s.RelayMaxBitrateBps(),
		"server_pubkey":         s.ServerPubHex,
		"config_token":          tok,
	})
}

func (s *Server) handleConfigToken(w http.ResponseWriter, r *http.Request) {
	invite := strings.TrimSpace(r.URL.Query().Get("invite"))
	if invite != "" {
		u, err := s.extractUser(r)
		if err != nil || u.Role != "admin" {
			writeJSON(w, http.StatusForbidden, map[string]string{"error": "admin required to embed invite code"})
			return
		}
	}
	tok, err := s.BuildConfigToken(invite)
	if err != nil {
		writeJSON(w, http.StatusInternalServerError, map[string]string{"error": err.Error()})
		return
	}
	writeJSON(w, http.StatusOK, map[string]string{"config_token": tok})
}

func (s *Server) handleGPUBlacklist(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	_, _ = w.Write([]byte(s.GPUBlacklistJSON()))
}

// handleDownloadClient distributes pre-configured clients WITHOUT modifying the
// binary payload (preserving Authenticode / notarization signatures):
//   - ?format=zip (default): untouched binary + signed hagedesk.server.json sidecar
//   - ?format=raw: untouched binary named HageDesk-srv=<compact_token>.exe
func (s *Server) handleDownloadClient(w http.ResponseWriter, r *http.Request) {
	plat := filepath.Base(r.PathValue("platform"))
	allowed := map[string]string{
		"windows-x64": "HageDesk-windows-x64.exe",
		"linux-x64":   "HageDesk-linux-x64.AppImage",
		"macos-arm64": "HageDesk-macos-arm64.dmg",
		"macos-x64":   "HageDesk-macos-x64.dmg",
	}
	fileName, ok := allowed[plat]
	if !ok {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "unsupported platform"})
		return
	}
	basePath := filepath.Join(s.Cfg.BinariesDir, fileName)
	if _, err := os.Stat(basePath); err != nil {
		writeJSON(w, http.StatusNotFound, map[string]string{
			"error": fmt.Sprintf("未上传基础安装包 %s，请先将官方基础包放入服务端 %s 目录或在管理台上传", fileName, s.Cfg.BinariesDir),
		})
		return
	}
	invite := r.URL.Query().Get("invite")
	format := strings.ToLower(strings.TrimSpace(r.URL.Query().Get("format")))
	if format == "raw" || format == "exe" {
		compactTok, err := s.BuildCompactConfigToken(invite)
		if err != nil {
			writeJSON(w, http.StatusInternalServerError, map[string]string{"error": err.Error()})
			return
		}
		outName := stamper.BuildCompactFilename(fileName, compactTok)
		w.Header().Set("Content-Type", "application/octet-stream")
		w.Header().Set("Content-Disposition", fmt.Sprintf("attachment; filename=%q", outName))
		http.ServeFile(w, r, basePath)
		return
	}
	fullTok, err := s.BuildConfigToken(invite)
	if err != nil {
		writeJSON(w, http.StatusInternalServerError, map[string]string{"error": err.Error()})
		return
	}
	prof := s.buildServerProfile(invite, false)
	zipName := strings.TrimSuffix(fileName, filepath.Ext(fileName)) + "-" + sanitizeName(s.ServerName()) + ".zip"
	w.Header().Set("Content-Type", "application/zip")
	w.Header().Set("Content-Disposition", fmt.Sprintf("attachment; filename=%q", zipName))
	_ = stamper.StreamPortableZipWithSidecar(w, basePath, fileName, prof, fullTok)
}

func sanitizeName(s string) string {
	var b strings.Builder
	for _, r := range s {
		if (r >= 'a' && r <= 'z') || (r >= 'A' && r <= 'Z') || (r >= '0' && r <= '9') || r == '-' || r == '_' {
			b.WriteRune(r)
		}
	}
	if b.Len() == 0 {
		return "custom"
	}
	return b.String()
}

func (s *Server) handleRegister(w http.ResponseWriter, r *http.Request) {
	if !s.allowRate("reg:"+clientIP(r), 10, time.Minute) {
		writeJSON(w, http.StatusTooManyRequests, map[string]string{"error": "too many requests"})
		return
	}
	var req struct {
		Username   string `json:"username"`
		Password   string `json:"password"`
		InviteCode string `json:"invite_code"`
	}
	if err := readJSON(r, &req, 8192); err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "invalid json"})
		return
	}
	req.Username = strings.TrimSpace(req.Username)
	if len(req.Username) < 2 || len(req.Username) > 40 || len(req.Password) < 6 {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "用户名需 2-40 字符，密码至少 6 位"})
		return
	}

	mode := s.RegisterMode()
	if mode == "closed" {
		writeJSON(w, http.StatusForbidden, map[string]string{"error": "本服务器已关闭自主注册，请联系管理员开通账号"})
		return
	}
	if _, err := s.Store.GetUserByUsername(req.Username); err == nil {
		writeJSON(w, http.StatusConflict, map[string]string{"error": "用户名已存在"})
		return
	}
	if !s.acquireArgonSlot(r) {
		writeJSON(w, http.StatusServiceUnavailable, map[string]string{"error": "server busy, retry shortly"})
		return
	}
	hash, err := auth.HashPassword(req.Password)
	s.releaseArgonSlot()
	if err != nil {
		writeJSON(w, http.StatusInternalServerError, map[string]string{"error": "hash failed"})
		return
	}
	normalizedInvite := ""
	if mode == "invite" {
		normalizedInvite = strings.ToUpper(strings.TrimSpace(req.InviteCode))
		if err := s.Store.UseInviteCode(normalizedInvite); err != nil {
			writeJSON(w, http.StatusForbidden, map[string]string{"error": "需要有效的邀请码才能注册"})
			return
		}
	}

	u, err := s.Store.CreateUser(req.Username, hash, "user")
	if err != nil {
		if normalizedInvite != "" {
			s.Store.ReleaseInviteCode(normalizedInvite)
		}
		writeJSON(w, http.StatusConflict, map[string]string{"error": "用户名已存在"})
		return
	}
	acc, ref, err := s.issueTokens(u)
	if err != nil {
		writeJSON(w, http.StatusInternalServerError, map[string]string{"error": "token issue failed"})
		return
	}
	writeJSON(w, http.StatusCreated, map[string]any{"user": u, "access_token": acc, "refresh_token": ref})
}

func (s *Server) handleLogin(w http.ResponseWriter, r *http.Request) {
	if !s.allowRate("login:"+clientIP(r), 20, time.Minute) {
		writeJSON(w, http.StatusTooManyRequests, map[string]string{"error": "尝试过于频繁，请稍后再试"})
		return
	}
	var req struct {
		Username string `json:"username"`
		Password string `json:"password"`
	}
	if err := readJSON(r, &req, 8192); err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "invalid json"})
		return
	}
	if !s.acquireArgonSlot(r) {
		writeJSON(w, http.StatusServiceUnavailable, map[string]string{"error": "server busy, retry shortly"})
		return
	}
	u, err := s.Store.GetUserByUsername(strings.TrimSpace(req.Username))
	verified := err == nil && auth.VerifyPassword(req.Password, u.PasswordHash)
	s.releaseArgonSlot()
	if !verified {
		writeJSON(w, http.StatusUnauthorized, map[string]string{"error": "用户名或密码错误"})
		return
	}
	if u.Disabled {
		writeJSON(w, http.StatusForbidden, map[string]string{"error": "账号已被禁用"})
		return
	}
	acc, ref, err := s.issueTokens(u)
	if err != nil {
		writeJSON(w, http.StatusInternalServerError, map[string]string{"error": "token issue failed"})
		return
	}
	http.SetCookie(w, &http.Cookie{
		Name:     adminSessionCookieName,
		Value:    acc,
		Path:     "/",
		HttpOnly: true,
		Secure:   r.TLS != nil,
		SameSite: http.SameSiteStrictMode,
		MaxAge:   86400,
	})
	writeJSON(w, http.StatusOK, map[string]any{"user": u, "access_token": acc, "refresh_token": ref})
}

func (s *Server) handleRefresh(w http.ResponseWriter, r *http.Request) {
	if !s.allowRate("refresh:"+clientIP(r), 30, time.Minute) {
		writeJSON(w, http.StatusTooManyRequests, map[string]string{"error": "too many requests"})
		return
	}
	var req struct {
		RefreshToken string `json:"refresh_token"`
	}
	if err := readJSON(r, &req, 4096); err != nil || req.RefreshToken == "" {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "missing refresh_token"})
		return
	}
	uid, err := s.Store.ConsumeRefreshToken(auth.SHA256Hex(req.RefreshToken))
	if err != nil {
		writeJSON(w, http.StatusUnauthorized, map[string]string{"error": "refresh token invalid or expired"})
		return
	}
	u, err := s.Store.GetUserByID(uid)
	if err != nil || u.Disabled {
		writeJSON(w, http.StatusForbidden, map[string]string{"error": "account unavailable"})
		return
	}
	acc, ref, err := s.issueTokens(u)
	if err != nil {
		writeJSON(w, http.StatusInternalServerError, map[string]string{"error": "token issue failed"})
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"user": u, "access_token": acc, "refresh_token": ref})
}

func (s *Server) handleLogout(w http.ResponseWriter, r *http.Request) {
	var req struct {
		RefreshToken string `json:"refresh_token"`
	}
	_ = readJSON(r, &req, 4096)
	if req.RefreshToken != "" {
		_ = s.Store.DeleteRefreshToken(auth.SHA256Hex(req.RefreshToken))
	}
	if u, err := s.extractUser(r); err == nil {
		_ = s.Store.DeleteRefreshTokensByUser(u.ID)
		s.Hub.DisconnectUser(u.ID)
	}
	http.SetCookie(w, &http.Cookie{
		Name:     adminSessionCookieName,
		Value:    "",
		Path:     "/",
		HttpOnly: true,
		Secure:   r.TLS != nil,
		SameSite: http.SameSiteStrictMode,
		MaxAge:   -1,
	})
	writeJSON(w, http.StatusOK, map[string]bool{"ok": true})
}

func (s *Server) handleMe(w http.ResponseWriter, r *http.Request, u *store.User) {
	writeJSON(w, http.StatusOK, map[string]any{"user": u})
}

// --- Devices ---

func (s *Server) handleRegisterDevice(w http.ResponseWriter, r *http.Request) {
	if !s.allowRate("devreg:"+clientIP(r), 30, time.Minute) {
		writeJSON(w, http.StatusTooManyRequests, map[string]string{"error": "too many requests"})
		return
	}
	var req struct {
		DeviceID          string          `json:"device_id"`
		PubKeyEd25519     string          `json:"pubkey_ed25519"`
		MachineID         string          `json:"machine_id"`
		Alias             string          `json:"alias"`
		OSType            string          `json:"os_type"`
		OSVersion         string          `json:"os_version"`
		GPUName           string          `json:"gpu_name"`
		Monitors          json.RawMessage `json:"monitors"`
		LANIPs            json.RawMessage `json:"lan_ips"`
		MACAddrs          json.RawMessage `json:"mac_addrs"`
		QuickApps         json.RawMessage `json:"quick_apps"`
		EncryptedPassword string          `json:"encrypted_password"`
		AppVersion        string          `json:"app_version"`
		BindCode          string          `json:"bind_code"`
		Explicit          bool            `json:"explicit"`
	}
	if err := readJSON(r, &req, 64*1024); err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "invalid json"})
		return
	}
	req.PubKeyEd25519 = strings.TrimSpace(req.PubKeyEd25519)
	if req.PubKeyEd25519 == "" || len(req.PubKeyEd25519) > 128 {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "pubkey_ed25519 required"})
		return
	}
	req.MachineID = strings.TrimSpace(req.MachineID)
	if len(req.MachineID) > 128 {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "invalid machine_id"})
		return
	}
	if len(req.Alias) > 128 {
		req.Alias = req.Alias[:128]
	}
	if len(req.GPUName) > 256 {
		req.GPUName = req.GPUName[:256]
	}
	if len(req.OSType) > 32 {
		req.OSType = req.OSType[:32]
	}

	// Require authenticated user OR a valid one-time bind code (reject anonymous flooding).
	var ownerID int64
	if u, err := s.extractUser(r); err == nil {
		ownerID = u.ID
	} else if strings.TrimSpace(req.BindCode) != "" {
		if !s.allowRate("bindcode:"+clientIP(r), 10, time.Minute) {
			writeJSON(w, http.StatusTooManyRequests, map[string]string{"error": "too many bind code attempts"})
			return
		}
		bc, err := s.Store.RedeemPairAssistCode(strings.ToUpper(strings.TrimSpace(req.BindCode)), true)
		if err != nil || bc.Kind != "bind" {
			writeJSON(w, http.StatusForbidden, map[string]string{"error": "无效或已过期的设备绑定码"})
			return
		}
		ownerID = bc.CreatorUserID
	} else {
		writeJSON(w, http.StatusUnauthorized, map[string]string{"error": "authentication or bind_code required"})
		return
	}

	deviceID := strings.TrimSpace(req.DeviceID)
	if len(deviceID) > 32 {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "invalid device_id"})
		return
	}
	if deviceID == "" {
		for i := 0; i < 16; i++ {
			cand := auth.RandomDigits(9)
			if _, err := s.Store.GetDevice(cand); errors.Is(err, store.ErrNotFound) {
				deviceID = cand
				break
			}
		}
	} else {
		// Prevent hijacking an existing device owned by another account or mismatched pubkey.
		if existing, err := s.Store.GetDevice(deviceID); err == nil {
			if existing.OwnerUserID != 0 && existing.OwnerUserID != ownerID {
				writeJSON(w, http.StatusForbidden, map[string]string{"error": "device already owned by another account"})
				return
			}
			sameMachineRebind := existing.OwnerUserID == ownerID &&
				req.MachineID != "" &&
				(existing.MachineID == "" || existing.MachineID == req.MachineID)
			if !sameMachineRebind && existing.PubKeyEd25519 != "" && existing.PubKeyEd25519 != req.PubKeyEd25519 {
				writeJSON(w, http.StatusForbidden, map[string]string{"error": "device_id public key mismatch"})
				return
			}
		}
	}

	explicitOptIn := req.Explicit || strings.TrimSpace(req.BindCode) != ""
	if explicitOptIn {
		_ = s.Store.ClearExcludedDevice(ownerID, deviceID, req.MachineID)
	} else {
		if excluded, err := s.Store.IsDeviceExcluded(ownerID, deviceID, req.MachineID); err == nil && excluded {
			writeJSON(w, http.StatusOK, map[string]any{
				"device":              nil,
				"excluded":            true,
				"replaced_device_ids": []string{},
			})
			return
		}
	}

	dev := &store.Device{
		DeviceID:          deviceID,
		OwnerUserID:       ownerID,
		PubKeyEd25519:     req.PubKeyEd25519,
		MachineID:         req.MachineID,
		Alias:             req.Alias,
		OSType:            req.OSType,
		OSVersion:         req.OSVersion,
		GPUName:           req.GPUName,
		Monitors:          req.Monitors,
		LANIPs:            req.LANIPs,
		MACAddrs:          req.MACAddrs,
		QuickApps:         req.QuickApps,
		EncryptedPassword: req.EncryptedPassword,
		AppVersion:        req.AppVersion,
	}
	replacedIDs, err := s.Store.UpsertDeviceByMachine(dev)
	if err != nil {
		writeJSON(w, http.StatusInternalServerError, map[string]string{"error": err.Error()})
		return
	}
	for _, oldID := range replacedIDs {
		s.Hub.DisconnectDevice(oldID)
	}
	saved, _ := s.Store.GetDevice(deviceID)
	if saved != nil {
		saved.Online = s.Hub.IsDeviceOnline(deviceID)
	}
	writeJSON(w, http.StatusOK, map[string]any{"device": saved, "replaced_device_ids": replacedIDs})
}

func (s *Server) handleListDevices(w http.ResponseWriter, r *http.Request, u *store.User) {
	list, err := s.Store.ListDevicesByOwner(u.ID)
	if err != nil {
		writeJSON(w, http.StatusInternalServerError, map[string]string{"error": err.Error()})
		return
	}
	excludeMachineID := strings.TrimSpace(r.URL.Query().Get("exclude_machine_id"))
	excludeDeviceID := strings.TrimSpace(r.URL.Query().Get("exclude_device_id"))
	filtered := make([]store.Device, 0, len(list))
	for _, item := range list {
		if excludeMachineID != "" && item.MachineID != "" && item.MachineID == excludeMachineID {
			continue
		}
		if excludeDeviceID != "" && item.DeviceID == excludeDeviceID {
			continue
		}
		item.Online = s.Hub.IsDeviceOnline(item.DeviceID)
		if item.ThumbnailPath != "" {
			item.ThumbnailPath = "/api/v1/devices/" + item.DeviceID + "/thumbnail"
		}
		filtered = append(filtered, item)
	}
	writeJSON(w, http.StatusOK, map[string]any{"devices": filtered})
}

func (s *Server) handlePatchDevice(w http.ResponseWriter, r *http.Request, u *store.User) {
	id := r.PathValue("id")
	d, err := s.Store.GetDevice(id)
	if err != nil || (d.OwnerUserID != u.ID && u.Role != "admin") {
		writeJSON(w, http.StatusNotFound, map[string]string{"error": "device not found"})
		return
	}
	var req struct {
		Alias      *string         `json:"alias"`
		GroupName  *string         `json:"group_name"`
		IsFavorite *bool           `json:"is_favorite"`
		QuickApps  json.RawMessage `json:"quick_apps"`
	}
	if err := readJSON(r, &req, 64*1024); err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "invalid json"})
		return
	}
	if req.Alias != nil {
		trimmed := strings.TrimSpace(*req.Alias)
		if trimmed == "" {
			writeJSON(w, http.StatusBadRequest, map[string]string{"error": "alias cannot be empty"})
			return
		}
		if runes := []rune(trimmed); len(runes) > 64 {
			trimmed = string(runes[:64])
		}
		req.Alias = &trimmed
	}
	if err := s.Store.UpdateDeviceMeta(id, req.Alias, req.GroupName, req.IsFavorite, req.QuickApps); err != nil {
		writeJSON(w, http.StatusInternalServerError, map[string]string{"error": err.Error()})
		return
	}
	updated, _ := s.Store.GetDevice(id)
	writeJSON(w, http.StatusOK, map[string]any{"device": updated})
}

func (s *Server) handleDeleteDevice(w http.ResponseWriter, r *http.Request, u *store.User) {
	id := r.PathValue("id")
	d, err := s.Store.GetDevice(id)
	if err != nil || (d.OwnerUserID != u.ID && u.Role != "admin") {
		writeJSON(w, http.StatusNotFound, map[string]string{"error": "device not found"})
		return
	}
	s.Hub.DisconnectDevice(id)
	if err := s.Store.DeleteDevice(id); err != nil {
		writeJSON(w, http.StatusInternalServerError, map[string]string{"error": err.Error()})
		return
	}
	if d.OwnerUserID > 0 {
		_ = s.Store.AddExcludedDevice(d.OwnerUserID, d.DeviceID, d.MachineID)
	}
	writeJSON(w, http.StatusOK, map[string]any{"ok": true, "deleted_device_id": id})
}

func (s *Server) handleGetDeviceVault(w http.ResponseWriter, r *http.Request, u *store.User) {
	id := r.PathValue("id")
	d, err := s.Store.GetDevice(id)
	if err != nil || (d.OwnerUserID != u.ID && u.Role != "admin") {
		writeJSON(w, http.StatusNotFound, map[string]string{"error": "device not found"})
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{
		"device_id":          d.DeviceID,
		"encrypted_password": d.EncryptedPassword,
		"signal_host":        s.Cfg.EffectiveSignalHost(),
		"signal_port":        s.Cfg.SignalPort,
	})
}

func (s *Server) handlePutDeviceVault(w http.ResponseWriter, r *http.Request, u *store.User) {
	id := r.PathValue("id")
	d, err := s.Store.GetDevice(id)
	if err != nil || (d.OwnerUserID != u.ID && u.Role != "admin") {
		writeJSON(w, http.StatusNotFound, map[string]string{"error": "device not found"})
		return
	}
	var req struct {
		EncryptedPassword string `json:"encrypted_password"`
	}
	if err := readJSON(r, &req, 16*1024); err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "invalid json"})
		return
	}
	if err := s.Store.SetDeviceEncryptedPassword(id, req.EncryptedPassword); err != nil {
		writeJSON(w, http.StatusInternalServerError, map[string]string{"error": err.Error()})
		return
	}
	writeJSON(w, http.StatusOK, map[string]bool{"ok": true})
}

func (s *Server) handleUploadThumbnail(w http.ResponseWriter, r *http.Request, u *store.User) {
	id := r.PathValue("id")
	d, err := s.Store.GetDevice(id)
	if err != nil || (d.OwnerUserID != u.ID && u.Role != "admin") {
		writeJSON(w, http.StatusNotFound, map[string]string{"error": "device not found"})
		return
	}
	data, err := io.ReadAll(io.LimitReader(r.Body, 512*1024))
	if err != nil || len(data) == 0 {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "empty thumbnail"})
		return
	}
	_ = os.MkdirAll(s.Cfg.ThumbnailsDir, 0o755)
	dst := filepath.Join(s.Cfg.ThumbnailsDir, filepath.Base(id)+".img")
	if err := os.WriteFile(dst, data, 0o644); err != nil {
		writeJSON(w, http.StatusInternalServerError, map[string]string{"error": "write failed"})
		return
	}
	_ = s.Store.SetDeviceThumbnail(id, dst)
	writeJSON(w, http.StatusOK, map[string]any{"ok": true, "bytes": len(data)})
}

func (s *Server) handleGetThumbnail(w http.ResponseWriter, r *http.Request, u *store.User) {
	id := r.PathValue("id")
	d, err := s.Store.GetDevice(id)
	if err != nil || (d.OwnerUserID != u.ID && u.Role != "admin") || d.ThumbnailPath == "" {
		http.NotFound(w, r)
		return
	}
	data, err := os.ReadFile(d.ThumbnailPath)
	if err != nil {
		http.NotFound(w, r)
		return
	}
	w.Header().Set("Content-Type", http.DetectContentType(data))
	w.Header().Set("Cache-Control", "private, max-age=30")
	_, _ = w.Write(data)
}

func (s *Server) handleWOL(w http.ResponseWriter, r *http.Request, u *store.User) {
	id := r.PathValue("id")
	d, err := s.Store.GetDevice(id)
	if err != nil || (d.OwnerUserID != u.ID && u.Role != "admin") {
		writeJSON(w, http.StatusNotFound, map[string]string{"error": "device not found"})
		return
	}
	var macs []string
	_ = json.Unmarshal(d.MACAddrs, &macs)
	if len(macs) == 0 {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "该设备尚未上报网卡 MAC 地址"})
		return
	}
	relayDev, ok := s.Hub.DispatchWOL(d.OwnerUserID, d.DeviceID, macs)
	if !ok {
		writeJSON(w, http.StatusConflict, map[string]string{"error": "当前账号下没有其他在线设备可代发局域网唤醒包"})
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"ok": true, "relayed_by": relayDev, "mac_addrs": macs})
}

// --- One-Code Bind ---

func (s *Server) handleCreateBindCode(w http.ResponseWriter, r *http.Request, u *store.User) {
	if !s.allowRate("genbind:"+clientIP(r), 15, time.Minute) {
		writeJSON(w, http.StatusTooManyRequests, map[string]string{"error": "too many requests"})
		return
	}
	s.Store.CleanupExpiredRecords()
	code := auth.RandomHumanCode(6)
	exp := time.Now().Add(5 * time.Minute).Unix()
	rec := &store.PairAssistCode{
		Code:          code,
		Kind:          "bind",
		CreatorUserID: u.ID,
		ExpiresAt:     exp,
	}
	if err := s.Store.CreatePairAssistCode(rec); err != nil {
		writeJSON(w, http.StatusInternalServerError, map[string]string{"error": err.Error()})
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"bind_code": code, "expires_at": exp})
}

func (s *Server) handleTurnCreds(w http.ResponseWriter, r *http.Request, u *store.User) {
	creds := turn.Issue(s.Cfg, fmt.Sprintf("u%d", u.ID), s.RelayMaxBitrateBps())
	writeJSON(w, http.StatusOK, creds)
}

// --- Admin ---

func (s *Server) handleAdminOverview(w http.ResponseWriter, r *http.Request, _ *store.User) {
	online, sess := s.Hub.OnlineCounts()
	allDevs, _ := s.Store.ListAllDevices(1000)
	totalUsers, _ := s.Store.CountUsers()
	var ms runtime.MemStats
	runtime.ReadMemStats(&ms)
	tok, _ := s.BuildConfigToken("")
	tlsMode := "selfsigned"
	if s.TLS != nil && s.TLS.UsingExternalCert {
		tlsMode = "files"
	} else if s.TLS != nil && s.TLS.UsingACME {
		tlsMode = "acme"
	}
	writeJSON(w, http.StatusOK, map[string]any{
		"server_name":           s.ServerName(),
		"version":               ServerVersion,
		"tls_mode":              tlsMode,
		"online_devices":        online,
		"total_devices":         len(allDevs),
		"active_sessions":       sess,
		"total_users":           totalUsers,
		"relay_max_bitrate_bps": s.RelayMaxBitrateBps(),
		"mem_alloc_mb":          float64(ms.Alloc) / (1024 * 1024),
		"uptime_seconds":        int64(time.Since(s.StartedAt).Seconds()),
		"config_token":          tok,
	})
}

func (s *Server) handleAdminUsers(w http.ResponseWriter, r *http.Request, _ *store.User) {
	usrs, err := s.Store.ListUsers()
	if err != nil {
		writeJSON(w, http.StatusInternalServerError, map[string]string{"error": err.Error()})
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"users": usrs})
}

func (s *Server) handleAdminCreateUser(w http.ResponseWriter, r *http.Request, _ *store.User) {
	var req struct {
		Username string `json:"username"`
		Password string `json:"password"`
		Role     string `json:"role"`
	}
	if err := readJSON(r, &req, 4096); err != nil || len(strings.TrimSpace(req.Username)) < 2 || len(req.Password) < 6 {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "用户名至少2位，密码至少6位"})
		return
	}
	if req.Role != "admin" {
		req.Role = "user"
	}
	hash, err := auth.HashPassword(req.Password)
	if err != nil {
		writeJSON(w, http.StatusInternalServerError, map[string]string{"error": err.Error()})
		return
	}
	u, err := s.Store.CreateUser(strings.TrimSpace(req.Username), hash, req.Role)
	if err != nil {
		writeJSON(w, http.StatusConflict, map[string]string{"error": "用户名已存在"})
		return
	}
	writeJSON(w, http.StatusCreated, map[string]any{"user": u})
}

func (s *Server) handleAdminPatchUser(w http.ResponseWriter, r *http.Request, admin *store.User) {
	id, err := strconv.ParseInt(r.PathValue("id"), 10, 64)
	if err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "invalid id"})
		return
	}
	var req struct {
		Disabled bool `json:"disabled"`
	}
	if err := readJSON(r, &req, 2048); err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "invalid json"})
		return
	}
	if id == admin.ID && req.Disabled {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "cannot disable your own admin account"})
		return
	}
	_ = s.Store.SetUserDisabled(id, req.Disabled)
	if req.Disabled {
		_ = s.Store.DeleteRefreshTokensByUser(id)
		s.Hub.DisconnectUser(id)
	}
	writeJSON(w, http.StatusOK, map[string]bool{"ok": true})
}

func (s *Server) handleAdminListInvites(w http.ResponseWriter, r *http.Request, _ *store.User) {
	list, _ := s.Store.ListInviteCodes()
	writeJSON(w, http.StatusOK, map[string]any{"invites": list})
}

func (s *Server) handleAdminCreateInvite(w http.ResponseWriter, r *http.Request, u *store.User) {
	var req struct {
		MaxUses  int `json:"max_uses"`
		TTLHours int `json:"ttl_hours"`
	}
	_ = readJSON(r, &req, 2048)
	if req.MaxUses <= 0 {
		req.MaxUses = 1
	}
	var exp int64
	if req.TTLHours > 0 {
		exp = time.Now().Add(time.Duration(req.TTLHours) * time.Hour).Unix()
	}
	inv, err := s.Store.CreateInviteCode("HD-"+auth.RandomHumanCode(8), u.ID, req.MaxUses, exp)
	if err != nil {
		writeJSON(w, http.StatusInternalServerError, map[string]string{"error": err.Error()})
		return
	}
	writeJSON(w, http.StatusCreated, map[string]any{"invite": inv})
}

func (s *Server) handleAdminDevices(w http.ResponseWriter, r *http.Request, _ *store.User) {
	devs, _ := s.Store.ListAllDevices(500)
	for i := range devs {
		devs[i].Online = s.Hub.IsDeviceOnline(devs[i].DeviceID)
	}
	writeJSON(w, http.StatusOK, map[string]any{"devices": devs})
}

func (s *Server) handleAdminKickDevice(w http.ResponseWriter, r *http.Request, _ *store.User) {
	ok := s.Hub.DisconnectDevice(r.PathValue("id"))
	writeJSON(w, http.StatusOK, map[string]bool{"kicked": ok})
}

func (s *Server) handleAdminSessions(w http.ResponseWriter, r *http.Request, _ *store.User) {
	logs, _ := s.Store.ListSessionLogs(50)
	writeJSON(w, http.StatusOK, map[string]any{"sessions": logs})
}

func (s *Server) handleAdminGetSettings(w http.ResponseWriter, r *http.Request, _ *store.User) {
	writeJSON(w, http.StatusOK, map[string]any{
		"server_name":           s.ServerName(),
		"register_mode":         s.RegisterMode(),
		"relay_max_bitrate_bps": s.RelayMaxBitrateBps(),
		"gpu_blacklist_json":    s.GPUBlacklistJSON(),
	})
}

func (s *Server) handleAdminPutSettings(w http.ResponseWriter, r *http.Request, _ *store.User) {
	var req struct {
		ServerName         string `json:"server_name"`
		RegisterMode       string `json:"register_mode"`
		RelayMaxBitrateBps int64  `json:"relay_max_bitrate_bps"`
		GPUBlacklistJSON   string `json:"gpu_blacklist_json"`
	}
	if err := readJSON(r, &req, 128*1024); err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "invalid json"})
		return
	}
	if req.ServerName != "" {
		_ = s.Store.SetSetting("server_name", req.ServerName)
	}
	if req.RegisterMode == "open" || req.RegisterMode == "invite" || req.RegisterMode == "closed" {
		_ = s.Store.SetSetting("register_mode", req.RegisterMode)
	}
	if req.RelayMaxBitrateBps >= 200000 && req.RelayMaxBitrateBps <= 200000000 {
		_ = s.Store.SetSetting("relay_max_bitrate_bps", strconv.FormatInt(req.RelayMaxBitrateBps, 10))
	}
	if req.GPUBlacklistJSON != "" {
		var tmp any
		if err := json.Unmarshal([]byte(req.GPUBlacklistJSON), &tmp); err != nil {
			writeJSON(w, http.StatusBadRequest, map[string]string{"error": "gpu_blacklist_json 格式无效"})
			return
		}
		_ = s.Store.SetSetting("gpu_blacklist_json", req.GPUBlacklistJSON)
	}
	writeJSON(w, http.StatusOK, map[string]bool{"ok": true})
}

func (s *Server) handleAdminUploadBinary(w http.ResponseWriter, r *http.Request, _ *store.User) {
	plat := filepath.Base(r.PathValue("platform"))
	allowed := map[string]string{
		"windows-x64": "HageDesk-windows-x64.exe",
		"linux-x64":   "HageDesk-linux-x64.AppImage",
		"macos-arm64": "HageDesk-macos-arm64.dmg",
		"macos-x64":   "HageDesk-macos-x64.dmg",
	}
	fileName, ok := allowed[plat]
	if !ok {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "unsupported platform"})
		return
	}
	_ = os.MkdirAll(s.Cfg.BinariesDir, 0o755)
	dst := filepath.Join(s.Cfg.BinariesDir, fileName)
	tmp, err := os.CreateTemp(s.Cfg.BinariesDir, ".upload-*")
	if err != nil {
		writeJSON(w, http.StatusInternalServerError, map[string]string{"error": err.Error()})
		return
	}
	tmpPath := tmp.Name()
	const maxUploadBytes = 250 * 1024 * 1024
	n, err := io.Copy(tmp, io.LimitReader(r.Body, maxUploadBytes+1))
	closeErr := tmp.Close()
	if err != nil || closeErr != nil {
		_ = os.Remove(tmpPath)
		writeJSON(w, http.StatusInternalServerError, map[string]string{"error": "upload failed"})
		return
	}
	if n > maxUploadBytes {
		_ = os.Remove(tmpPath)
		writeJSON(w, http.StatusRequestEntityTooLarge, map[string]string{"error": "binary exceeds 250MB limit"})
		return
	}
	if err := os.Rename(tmpPath, dst); err != nil {
		_ = os.Remove(tmpPath)
		writeJSON(w, http.StatusInternalServerError, map[string]string{"error": err.Error()})
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"ok": true, "file": fileName, "bytes": n})
}
