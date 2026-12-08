package config

import (
	"os"
	"strconv"
	"strings"
)

type Config struct {
	ServerName          string
	Domain              string   // Primary API/WSS domain, e.g. desk.hage.pw
	ExtraDomains        []string // Additional domains for SAN/ACME, e.g. hage.pw, turn.hage.pw
	TurnDomain          string   // Dedicated SNI domain for TURNS passthrough, e.g. turn.hage.pw
	SignalHost          string   // Companion crossdesk-server signaling host (defaults to PublicHost)
	SignalPort          int      // Companion crossdesk-server signaling port (default 9099)
	CrossDeskDBPath     string   // Optional read-only path to crossdesk-server SQLite DB (device_presence)
	PublicIP            string
	PrivateIP           string
	BindAddr            string
	HTTPPort            int    // ACME HTTP-01 + HTTP->HTTPS redirect (default 0 on mainland China VPS)
	HTTPSPort           int    // Primary Hub TLS port (default 9443, 0 to disable)
	AltHTTPSPort        int    // Optional secondary TLS port (default 0)
	PlainHTTPPort       int    // Optional local plain HTTP port for external reverse proxy (default 0)
	TLSMode             string // auto | files | acme | selfsigned | off
	TLSCertFile         string // External certificate path (e.g. acme.sh fullchain.pem)
	TLSKeyFile          string // External private key path (e.g. acme.sh key.pem)
	ACMEEmail           string
	TurnPort            int    // Public Coturn UDP/TCP port (default 3478)
	TurnsBackend        string // Internal Coturn TLS target for SNI splice, e.g. 127.0.0.1:5349
	TurnSecret          string // Shared HMAC-SHA1 static-auth-secret with Coturn
	TurnTTLSeconds      int
	ExtraStunServers    []string // Public STUN URLs advertised next to the hub's own (HAGEDESK_EXTRA_STUN)
	RelayMaxBitrateBps  int64  // Advertised relay cap for clients (default 1400000 for 2Mbps VPS)
	JWTSecret           string
	RegisterMode        string // invite | closed | open
	AdminUser           string
	AdminPass           string
	DataDir             string
	CertsDir            string
	BinariesDir         string
	ThumbnailsDir       string
	PreferredPublicPort int    // Advertised Hub HTTPS port in config tokens (default 9443)
}

func Load() *Config {
	dataDir := envStr("HAGEDESK_DATA_DIR", "./data")
	domain := strings.TrimSpace(envStr("HAGEDESK_DOMAIN", ""))
	turnDomain := strings.TrimSpace(envStr("HAGEDESK_TURN_DOMAIN", ""))
	extraRaw := envStr("HAGEDESK_EXTRA_DOMAINS", "")
	var extra []string
	for _, s := range strings.Split(extraRaw, ",") {
		s = strings.TrimSpace(s)
		if s != "" {
			extra = append(extra, s)
		}
	}
	httpsPort := envInt("HAGEDESK_HTTPS_PORT", 9443)
	altPort := envInt("HAGEDESK_ALT_HTTPS_PORT", 0)
	prefPort := envInt("HAGEDESK_PUBLIC_HTTPS_PORT", 0)
	if prefPort == 0 {
		if httpsPort > 0 {
			prefPort = httpsPort
		} else if altPort > 0 {
			prefPort = altPort
		} else {
			prefPort = 9443
		}
	}

	return &Config{
		ServerName:          envStr("HAGEDESK_SERVER_NAME", "HageDesk"),
		Domain:              domain,
		ExtraDomains:        extra,
		TurnDomain:          turnDomain,
		SignalHost:          strings.TrimSpace(envStr("HAGEDESK_SIGNAL_HOST", "")),
		SignalPort:          envInt("HAGEDESK_SIGNAL_PORT", 9099),
		CrossDeskDBPath:     strings.TrimSpace(envStr("HAGEDESK_CROSSDESK_DB_PATH", "")),
		PublicIP:            strings.TrimSpace(envStr("HAGEDESK_PUBLIC_IP", "")),
		PrivateIP:           strings.TrimSpace(envStr("HAGEDESK_PRIVATE_IP", "")),
		BindAddr:            envStr("HAGEDESK_BIND_ADDR", "0.0.0.0"),
		HTTPPort:            envInt("HAGEDESK_HTTP_PORT", 0),
		HTTPSPort:           httpsPort,
		AltHTTPSPort:        altPort,
		PlainHTTPPort:       envInt("HAGEDESK_PLAIN_HTTP_PORT", 0),
		TLSMode:             strings.ToLower(envStr("HAGEDESK_TLS_MODE", "auto")),
		TLSCertFile:         strings.TrimSpace(envStr("HAGEDESK_TLS_CERT_FILE", "")),
		TLSKeyFile:          strings.TrimSpace(envStr("HAGEDESK_TLS_KEY_FILE", "")),
		ACMEEmail:           strings.TrimSpace(envStr("HAGEDESK_ACME_EMAIL", "")),
		TurnPort:            envInt("HAGEDESK_TURN_PORT", 3478),
		TurnsBackend:        strings.TrimSpace(envStr("HAGEDESK_TURNS_BACKEND", "")),
		TurnSecret:          strings.TrimSpace(envStr("HAGEDESK_TURN_SECRET", "")),
		TurnTTLSeconds:      envInt("HAGEDESK_TURN_TTL_SECONDS", 3600),
		ExtraStunServers:    ParseExtraStun(envStr("HAGEDESK_EXTRA_STUN", strings.Join(DefaultExtraStun, ","))),
		RelayMaxBitrateBps:  envInt64("HAGEDESK_RELAY_MAX_BITRATE_BPS", 1400000),
		JWTSecret:           strings.TrimSpace(envStr("HAGEDESK_JWT_SECRET", "")),
		RegisterMode:        strings.ToLower(envStr("HAGEDESK_REGISTER_MODE", "invite")),
		AdminUser:           strings.TrimSpace(envStr("HAGEDESK_ADMIN_USER", "admin")),
		AdminPass:           strings.TrimSpace(envStr("HAGEDESK_ADMIN_PASS", "")),
		DataDir:             dataDir,
		CertsDir:            envStr("HAGEDESK_CERTS_DIR", dataDir+"/certs"),
		BinariesDir:         envStr("HAGEDESK_BINARIES_DIR", dataDir+"/binaries"),
		ThumbnailsDir:       envStr("HAGEDESK_THUMBNAILS_DIR", dataDir+"/thumbnails"),
		PreferredPublicPort: prefPort,
	}
}

func (c *Config) PublicHost() string {
	if c.Domain != "" {
		return c.Domain
	}
	if c.PublicIP != "" {
		return c.PublicIP
	}
	return "127.0.0.1"
}

func (c *Config) TurnHost() string {
	if c.TurnDomain != "" {
		return c.TurnDomain
	}
	return c.PublicHost()
}

func (c *Config) EffectiveSignalHost() string {
	if c.SignalHost != "" {
		return c.SignalHost
	}
	return c.PublicHost()
}

func (c *Config) AllTLSHosts() []string {
	seen := map[string]bool{}
	var out []string
	add := func(h string) {
		h = strings.ToLower(strings.TrimSpace(h))
		if h != "" && !seen[h] {
			seen[h] = true
			out = append(out, h)
		}
	}
	add(c.Domain)
	add(c.TurnDomain)
	for _, h := range c.ExtraDomains {
		add(h)
	}
	return out
}

// Advertised when HAGEDESK_EXTRA_STUN is not set. Clients need a STUN answer
// from a second public IP to classify their NAT and to time port prediction;
// the hub has one address, so domestic public servers supply the others.
// Measured 2026-12-08 from a China Unicom line: both answered every probe in
// 25-30 ms, while stun.miwifi.com answered about half and stun.qq.com none.
// (The STUN host is stun.hitv.com; the bare hitv.com has no address record.)
var DefaultExtraStun = []string{"stun:stun.chat.bilibili.com:3478", "stun:stun.hitv.com:3478"}

const maxExtraStunServers = 4

// Parses the comma separated HAGEDESK_EXTRA_STUN list. Entries that are not
// plain STUN URLs are dropped; an empty or "none" list advertises none.
func ParseExtraStun(raw string) []string {
	var out []string
	seen := map[string]bool{}
	for _, s := range strings.Split(raw, ",") {
		s = strings.TrimSpace(s)
		if s == "" || s == "none" || len(s) > 128 || seen[s] {
			continue
		}
		rest, ok := strings.CutPrefix(s, "stun:")
		if !ok || rest == "" || strings.ContainsAny(rest, "?#@, ") {
			continue
		}
		seen[s] = true
		out = append(out, s)
		if len(out) == maxExtraStunServers {
			break
		}
	}
	return out
}

func envStr(k, def string) string {
	if v, ok := os.LookupEnv(k); ok {
		return v
	}
	return def
}

func envInt(k string, def int) int {
	if v := strings.TrimSpace(os.Getenv(k)); v != "" {
		if n, err := strconv.Atoi(v); err == nil {
			return n
		}
	}
	return def
}

func envInt64(k string, def int64) int64 {
	if v := strings.TrimSpace(os.Getenv(k)); v != "" {
		if n, err := strconv.ParseInt(v, 10, 64); err == nil {
			return n
		}
	}
	return def
}
