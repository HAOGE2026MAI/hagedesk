package signal

import (
	"encoding/json"
	"net/http"
	"strings"
	"sync"
	"time"

	"github.com/gorilla/websocket"

	"github.com/hagedesk/hagedesk-server/internal/auth"
	"github.com/hagedesk/hagedesk-server/internal/config"
	"github.com/hagedesk/hagedesk-server/internal/store"
)

const (
	pingInterval = 30 * time.Second
	pongWait     = 45 * time.Second
	writeWait    = 10 * time.Second
	maxMsgSize   = 128 * 1024
)

var upgrader = websocket.Upgrader{
	ReadBufferSize:  4096,
	WriteBufferSize: 4096,
	CheckOrigin:     func(r *http.Request) bool { return true },
}

// Envelope is the lightweight JSON frame exchanged over /ws/hub for live
// presence deltas, WOL relay, quick-launch apps, and device metadata sync.
// WebRTC ICE/SDP signaling itself stays on the companion crossdesk-server:9099.
type Envelope struct {
	Type        string          `json:"type"`
	RequestID   string          `json:"request_id,omitempty"`
	DeviceID    string          `json:"device_id,omitempty"`
	TargetID    string          `json:"target_id,omitempty"`
	FromID      string          `json:"from_id,omitempty"`
	AccessToken string          `json:"access_token,omitempty"`
	PubKey      string          `json:"pubkey,omitempty"`
	Nonce       string          `json:"nonce,omitempty"`
	Signature   string          `json:"signature,omitempty"`
	Payload     json.RawMessage `json:"payload,omitempty"`
	Error       string          `json:"error,omitempty"`
}

type Client struct {
	hub        *Hub
	conn       *websocket.Conn
	send       chan []byte
	sendMu     sync.Mutex
	closed     bool
	remoteIP   string
	nonce      string
	deviceID   string
	userID     int64
	isDevice   bool
	hasUserJWT bool
	lanIPs     []string
	connected  time.Time
}

type Hub struct {
	cfg       *config.Config
	store     *store.Store
	jwtSecret []byte
	getRelay  func() int64

	mu          sync.RWMutex
	devices     map[string]*Client
	accountSubs map[int64]map[*Client]struct{}
}

func NewHub(cfg *config.Config, st *store.Store, jwtSecret []byte, getRelayBitrate func() int64) *Hub {
	return &Hub{
		cfg:         cfg,
		store:       st,
		jwtSecret:   jwtSecret,
		getRelay:    getRelayBitrate,
		devices:     make(map[string]*Client),
		accountSubs: make(map[int64]map[*Client]struct{}),
	}
}

// IsDeviceOnline checks live /ws/hub sockets first and falls back to reading
// companion crossdesk-server's SQLite device_presence table when configured.
func (h *Hub) IsDeviceOnline(deviceID string) bool {
	h.mu.RLock()
	_, ok := h.devices[deviceID]
	h.mu.RUnlock()
	if ok {
		return true
	}
	if h.cfg != nil && h.cfg.CrossDeskDBPath != "" {
		return store.QueryCrossDeskPresence(h.cfg.CrossDeskDBPath, deviceID)
	}
	return false
}

func (h *Hub) OnlineCounts() (onlineDevices int, activeWatchers int) {
	h.mu.RLock()
	defer h.mu.RUnlock()
	watchers := 0
	for _, subs := range h.accountSubs {
		watchers += len(subs)
	}
	return len(h.devices), watchers
}

func (h *Hub) DisconnectDevice(deviceID string) bool {
	h.mu.Lock()
	c, ok := h.devices[deviceID]
	h.mu.Unlock()
	if !ok {
		return false
	}
	c.close()
	return true
}

// DisconnectUser closes all active WebSocket sessions belonging to userID.
func (h *Hub) DisconnectUser(userID int64) {
	if userID <= 0 {
		return
	}
	h.mu.RLock()
	subs := h.accountSubs[userID]
	targets := make([]*Client, 0, len(subs))
	for c := range subs {
		targets = append(targets, c)
	}
	h.mu.RUnlock()
	for _, c := range targets {
		c.close()
	}
}

// NotifyAccountPresence pushes a presence update to all dashboard/client sockets of a user.
func (h *Hub) NotifyAccountPresence(userID int64, deviceID string, online bool) {
	if userID <= 0 {
		return
	}
	payload, _ := json.Marshal(map[string]any{
		"device_id":    deviceID,
		"online":       online,
		"last_seen_at": time.Now().Unix(),
	})
	msg, _ := json.Marshal(Envelope{
		Type:     "presence_delta",
		DeviceID: deviceID,
		Payload:  payload,
	})
	h.mu.RLock()
	subs := h.accountSubs[userID]
	targets := make([]*Client, 0, len(subs))
	for sub := range subs {
		targets = append(targets, sub)
	}
	h.mu.RUnlock()
	for _, sub := range targets {
		sub.enqueue(msg)
	}
}

// DispatchWOL finds an online peer owned by userID (other than targetDeviceID) and asks it to broadcast WOL.
func (h *Hub) DispatchWOL(userID int64, targetDeviceID string, macs []string) (relayDeviceID string, ok bool) {
	h.mu.RLock()
	var relay *Client
	for did, c := range h.devices {
		if c.userID == userID && did != targetDeviceID {
			relay = c
			break
		}
	}
	h.mu.RUnlock()
	if relay == nil {
		return "", false
	}
	p, _ := json.Marshal(map[string]any{
		"target_device_id": targetDeviceID,
		"mac_addrs":        macs,
	})
	msg, _ := json.Marshal(Envelope{
		Type:     "wol_wake",
		TargetID: targetDeviceID,
		Payload:  p,
	})
	relay.enqueue(msg)
	return relay.deviceID, true
}

// DispatchToOwnedDevice forwards a quick_launch or power_action command to a
// target device only when owned by userID.
func (h *Hub) DispatchToOwnedDevice(userID int64, targetDeviceID, msgType string, payload json.RawMessage) bool {
	h.mu.RLock()
	target, ok := h.devices[targetDeviceID]
	h.mu.RUnlock()
	if !ok || (userID > 0 && target.userID != userID) {
		return false
	}
	target.sendEnvelope(Envelope{
		Type:     msgType,
		TargetID: targetDeviceID,
		Payload:  payload,
	})
	return true
}

func (h *Hub) ServeWS(w http.ResponseWriter, r *http.Request) {
	conn, err := upgrader.Upgrade(w, r, nil)
	if err != nil {
		return
	}
	c := &Client{
		hub:       h,
		conn:      conn,
		send:      make(chan []byte, 64),
		remoteIP:  extractClientIP(r),
		nonce:     auth.RandomHex(16),
		connected: time.Now(),
	}

	challenge, _ := json.Marshal(Envelope{
		Type:  "auth_challenge",
		Nonce: c.nonce,
	})
	c.enqueue(challenge)

	go c.writeLoop()
	c.readLoop()
}

func (c *Client) enqueue(data []byte) {
	c.sendMu.Lock()
	if c.closed {
		c.sendMu.Unlock()
		return
	}
	full := false
	select {
	case c.send <- data:
	default:
		full = true
	}
	c.sendMu.Unlock()
	if full {
		c.close()
	}
}

func (c *Client) sendEnvelope(e Envelope) {
	b, err := json.Marshal(e)
	if err == nil {
		c.enqueue(b)
	}
}

func (c *Client) close() {
	c.sendMu.Lock()
	if c.closed {
		c.sendMu.Unlock()
		return
	}
	c.closed = true
	close(c.send)
	c.sendMu.Unlock()
	_ = c.conn.Close()
}

func (c *Client) writeLoop() {
	ticker := time.NewTicker(pingInterval)
	defer func() {
		ticker.Stop()
		_ = c.conn.Close()
	}()
	for {
		select {
		case msg, ok := <-c.send:
			_ = c.conn.SetWriteDeadline(time.Now().Add(writeWait))
			if !ok {
				_ = c.conn.WriteMessage(websocket.CloseMessage, []byte{})
				return
			}
			if err := c.conn.WriteMessage(websocket.TextMessage, msg); err != nil {
				return
			}
		case <-ticker.C:
			_ = c.conn.SetWriteDeadline(time.Now().Add(writeWait))
			if err := c.conn.WriteMessage(websocket.PingMessage, nil); err != nil {
				return
			}
		}
	}
}

func (c *Client) readLoop() {
	defer func() {
		c.hub.unregister(c)
		c.close()
	}()
	c.conn.SetReadLimit(maxMsgSize)
	_ = c.conn.SetReadDeadline(time.Now().Add(pongWait))
	c.conn.SetPongHandler(func(string) error {
		_ = c.conn.SetReadDeadline(time.Now().Add(pongWait))
		return nil
	})

	for {
		_, data, err := c.conn.ReadMessage()
		if err != nil {
			return
		}
		_ = c.conn.SetReadDeadline(time.Now().Add(pongWait))
		var env Envelope
		if err := json.Unmarshal(data, &env); err != nil {
			c.sendEnvelope(Envelope{Type: "error", Error: "invalid json"})
			continue
		}
		c.hub.handleMessage(c, &env)
	}
}

func (h *Hub) unregister(c *Client) {
	var notifyUser int64
	var notifyDevice string

	h.mu.Lock()
	if c.isDevice && c.deviceID != "" {
		if cur, ok := h.devices[c.deviceID]; ok && cur == c {
			delete(h.devices, c.deviceID)
			notifyUser = c.userID
			notifyDevice = c.deviceID
		}
	}
	if c.userID > 0 {
		if subs, ok := h.accountSubs[c.userID]; ok {
			delete(subs, c)
			if len(subs) == 0 {
				delete(h.accountSubs, c.userID)
			}
		}
	}
	h.mu.Unlock()

	if notifyDevice != "" {
		_ = h.store.TouchDeviceSeen(notifyDevice)
		if notifyUser > 0 {
			h.NotifyAccountPresence(notifyUser, notifyDevice, false)
		}
	}
}

func (h *Hub) handleMessage(c *Client, env *Envelope) {
	switch env.Type {
	case "ping":
		c.sendEnvelope(Envelope{Type: "pong", RequestID: env.RequestID})
		return
	case "auth":
		h.handleAuth(c, env)
		return
	}

	if !c.isDevice && c.userID == 0 {
		c.sendEnvelope(Envelope{Type: "error", RequestID: env.RequestID, Error: "unauthenticated"})
		return
	}

	switch env.Type {
	case "device_meta":
		if c.deviceID == "" {
			return
		}
		var meta struct {
			Alias             string          `json:"alias"`
			OSType            string          `json:"os_type"`
			OSVersion         string          `json:"os_version"`
			GPUName           string          `json:"gpu_name"`
			Monitors          json.RawMessage `json:"monitors"`
			LANIPs            []string        `json:"lan_ips"`
			MACAddrs          json.RawMessage `json:"mac_addrs"`
			QuickApps         json.RawMessage `json:"quick_apps"`
			EncryptedPassword string          `json:"encrypted_password"`
			Version           string          `json:"app_version"`
		}
		if err := json.Unmarshal(env.Payload, &meta); err == nil {
			lanRaw, _ := json.Marshal(meta.LANIPs)
			_ = h.store.UpsertDevice(&store.Device{
				DeviceID:          c.deviceID,
				Alias:             meta.Alias,
				OSType:            meta.OSType,
				OSVersion:         meta.OSVersion,
				GPUName:           meta.GPUName,
				Monitors:          meta.Monitors,
				LANIPs:            lanRaw,
				MACAddrs:          meta.MACAddrs,
				QuickApps:         meta.QuickApps,
				EncryptedPassword: meta.EncryptedPassword,
				AppVersion:        meta.Version,
			})
			h.mu.Lock()
			c.lanIPs = meta.LANIPs
			h.mu.Unlock()
		}

	case "quick_launch", "power_action":
		// Require an explicit user JWT (never allow a device-pubkey-only socket to
		// laterally issue commands to sibling devices on the same account).
		if env.TargetID == "" || !c.hasUserJWT || c.userID == 0 {
			c.sendEnvelope(Envelope{Type: "error", RequestID: env.RequestID, Error: "missing target_id or user jwt auth"})
			return
		}
		if !h.DispatchToOwnedDevice(c.userID, env.TargetID, env.Type, env.Payload) {
			c.sendEnvelope(Envelope{Type: "peer_offline", RequestID: env.RequestID, TargetID: env.TargetID})
		}

	default:
		c.sendEnvelope(Envelope{Type: "error", RequestID: env.RequestID, Error: "unsupported hub message type"})
	}
}

func (h *Hub) handleAuth(c *Client, env *Envelope) {
	// Reject re-authentication on an already authenticated socket to prevent
	// zombie entries in h.devices / h.accountSubs.
	if c.isDevice || c.userID != 0 {
		c.sendEnvelope(Envelope{Type: "auth_error", RequestID: env.RequestID, Error: "already authenticated"})
		return
	}

	var userID int64
	hasUserJWT := false
	if env.AccessToken != "" {
		claims, err := auth.VerifyJWT(h.jwtSecret, env.AccessToken)
		if err != nil {
			c.sendEnvelope(Envelope{Type: "auth_error", RequestID: env.RequestID, Error: "invalid access token"})
			return
		}
		u, err := h.store.GetUserByID(claims.Sub)
		if err != nil || u.Disabled {
			c.sendEnvelope(Envelope{Type: "auth_error", RequestID: env.RequestID, Error: "account disabled"})
			return
		}
		userID = u.ID
		hasUserJWT = true
	}

	deviceID := strings.TrimSpace(env.DeviceID)
	if deviceID != "" {
		dev, err := h.store.GetDevice(deviceID)
		if err != nil {
			if env.PubKey == "" {
				c.sendEnvelope(Envelope{Type: "auth_error", RequestID: env.RequestID, Error: "unknown device; pubkey required"})
				return
			}
			if !auth.VerifyDeviceChallenge(deviceID, env.PubKey, c.nonce, env.Signature) {
				c.sendEnvelope(Envelope{Type: "auth_error", RequestID: env.RequestID, Error: "invalid ed25519 challenge signature"})
				return
			}
			dev = &store.Device{
				DeviceID:      deviceID,
				OwnerUserID:   userID,
				PubKeyEd25519: env.PubKey,
			}
			if err := h.store.UpsertDevice(dev); err != nil {
				c.sendEnvelope(Envelope{Type: "auth_error", RequestID: env.RequestID, Error: "device persist failed"})
				return
			}
		} else {
			if !auth.VerifyDeviceChallenge(deviceID, dev.PubKeyEd25519, c.nonce, env.Signature) {
				c.sendEnvelope(Envelope{Type: "auth_error", RequestID: env.RequestID, Error: "device signature mismatch"})
				return
			}
			if userID > 0 && dev.OwnerUserID == 0 {
				_ = h.store.BindDeviceOwner(deviceID, userID)
				dev.OwnerUserID = userID
			}
			if userID == 0 {
				userID = dev.OwnerUserID
			}
			_ = h.store.TouchDeviceSeen(deviceID)
		}

		c.deviceID = deviceID
		c.isDevice = true
		c.userID = userID
		c.hasUserJWT = hasUserJWT
		var lanIPs []string
		_ = json.Unmarshal(dev.LANIPs, &lanIPs)
		c.lanIPs = lanIPs

		h.mu.Lock()
		if old, exists := h.devices[deviceID]; exists && old != c {
			go old.close()
		}
		h.devices[deviceID] = c
		if userID > 0 {
			if h.accountSubs[userID] == nil {
				h.accountSubs[userID] = make(map[*Client]struct{})
			}
			h.accountSubs[userID][c] = struct{}{}
		}
		h.mu.Unlock()

		if userID > 0 {
			h.NotifyAccountPresence(userID, deviceID, true)
		}
	} else if userID > 0 {
		c.userID = userID
		c.hasUserJWT = hasUserJWT
		c.deviceID = "acct-" + auth.RandomDigits(9)
		h.mu.Lock()
		if h.accountSubs[userID] == nil {
			h.accountSubs[userID] = make(map[*Client]struct{})
		}
		h.accountSubs[userID][c] = struct{}{}
		h.mu.Unlock()
	} else {
		c.sendEnvelope(Envelope{Type: "auth_error", RequestID: env.RequestID, Error: "device_id or access_token required"})
		return
	}

	var presence []map[string]any
	if c.userID > 0 {
		if list, err := h.store.ListDevicesByOwner(c.userID); err == nil {
			for _, d := range list {
				presence = append(presence, map[string]any{
					"device_id":    d.DeviceID,
					"online":       h.IsDeviceOnline(d.DeviceID),
					"last_seen_at": d.LastSeenAt,
				})
			}
		}
	}
	payload, _ := json.Marshal(map[string]any{
		"device_id":             c.deviceID,
		"user_id":               c.userID,
		"signal_host":           h.cfg.EffectiveSignalHost(),
		"signal_port":           h.cfg.SignalPort,
		"relay_max_bitrate_bps": h.getRelay(),
		"presence":              presence,
	})
	c.sendEnvelope(Envelope{
		Type:      "auth_ok",
		RequestID: env.RequestID,
		DeviceID:  c.deviceID,
		Payload:   payload,
	})
}

func extractClientIP(r *http.Request) string {
	if xff := strings.TrimSpace(r.Header.Get("X-Forwarded-For")); xff != "" {
		return strings.TrimSpace(strings.Split(xff, ",")[0])
	}
	if xri := strings.TrimSpace(r.Header.Get("X-Real-IP")); xri != "" {
		return xri
	}
	host := r.RemoteAddr
	if i := strings.LastIndex(host, ":"); i > 0 {
		host = host[:i]
	}
	return strings.Trim(host, "[]")
}
