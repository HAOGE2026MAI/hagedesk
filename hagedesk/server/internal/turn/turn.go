package turn

import (
	"crypto/hmac"
	"crypto/sha1"
	"encoding/base64"
	"fmt"
	"strings"
	"time"

	"github.com/hagedesk/hagedesk-server/internal/auth"
	"github.com/hagedesk/hagedesk-server/internal/config"
)

type ICEServer struct {
	URLs       []string `json:"urls"`
	Username   string   `json:"username,omitempty"`
	Credential string   `json:"credential,omitempty"`
}

type CredentialsResponse struct {
	TTLSeconds            int         `json:"ttl_seconds"`
	ExpiresAt             int64       `json:"expires_at"`
	ICEServers            []ICEServer `json:"ice_servers"`
	RelayMaxBitrateBps    int64       `json:"relay_max_bitrate_bps"`
	DirectStartBitrateBps int64       `json:"direct_start_bitrate_bps"`
	RelayHoldbackMs       int         `json:"relay_holdback_ms"`
}

func Issue(cfg *config.Config, subject string, relayMaxBitrateBps int64) CredentialsResponse {
	ttl := cfg.TurnTTLSeconds
	if ttl <= 0 {
		ttl = 3600
	}
	expiresAt := time.Now().Unix() + int64(ttl)
	host := cfg.TurnHost()
	port := cfg.TurnPort
	if port <= 0 {
		port = 3478
	}

	// The hub's own STUN server is advertised by IP as well as by name: a
	// proxy TUN in fake-ip mode resolves every public name to a bogus address,
	// which left such clients without a usable public candidate. The extra
	// servers give a second public IP, without which clients cannot classify
	// their NAT and never start port prediction.
	stunURLs := []string{}
	if ip := strings.TrimSpace(cfg.PublicIP); ip != "" && ip != host {
		if strings.Contains(ip, ":") {
			ip = "[" + ip + "]"
		}
		stunURLs = append(stunURLs, fmt.Sprintf("stun:%s:%d", ip, port))
	}
	stunURLs = append(stunURLs, fmt.Sprintf("stun:%s:%d", host, port))
	stunURLs = append(stunURLs, cfg.ExtraStunServers...)

	servers := []ICEServer{{URLs: stunURLs}}

	if cfg.TurnSecret != "" {
		username := fmt.Sprintf("%d:%s:%s", expiresAt, subject, auth.RandomHex(4))
		mac := hmac.New(sha1.New, []byte(cfg.TurnSecret))
		mac.Write([]byte(username))
		credential := base64.StdEncoding.EncodeToString(mac.Sum(nil))

		turnURLs := []string{
			fmt.Sprintf("turn:%s:%d?transport=udp", host, port),
			fmt.Sprintf("turn:%s:%d?transport=tcp", host, port),
		}
		// Expose TURNS over SNI-multiplexed 443 and/or 8443 when TURN domain + backend configured.
		if cfg.TurnDomain != "" && cfg.TurnsBackend != "" {
			if cfg.HTTPSPort > 0 {
				turnURLs = append(turnURLs, fmt.Sprintf("turns:%s:%d?transport=tcp", cfg.TurnDomain, cfg.HTTPSPort))
			}
			if cfg.AltHTTPSPort > 0 {
				turnURLs = append(turnURLs, fmt.Sprintf("turns:%s:%d?transport=tcp", cfg.TurnDomain, cfg.AltHTTPSPort))
			}
		}

		servers = append(servers, ICEServer{
			URLs:       turnURLs,
			Username:   username,
			Credential: credential,
		})
	}

	if relayMaxBitrateBps <= 0 {
		relayMaxBitrateBps = cfg.RelayMaxBitrateBps
	}
	if relayMaxBitrateBps <= 0 {
		relayMaxBitrateBps = 1400000
	}

	return CredentialsResponse{
		TTLSeconds:            ttl,
		ExpiresAt:             expiresAt,
		ICEServers:            servers,
		RelayMaxBitrateBps:    relayMaxBitrateBps,
		DirectStartBitrateBps: 4000000,
		RelayHoldbackMs:       2500, // RustDesk-style P2P priority race window
	}
}
