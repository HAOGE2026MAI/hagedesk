package stamper

import (
	"archive/zip"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"

	"github.com/hagedesk/hagedesk-server/internal/auth"
)

const TokenPrefix = "hagedesk://srv/"

// ServerProfile is signed by the server's Ed25519 key and carried via
// `hagedesk://srv/<token>`, filename config (`HageDesk-srv=<token>.exe`), or
// portable ZIP sidecar (`hagedesk.server.json`) — never by mutating signed EXEs.
type ServerProfile struct {
	Version            int    `json:"v"`
	Name               string `json:"name"`
	SignalHost         string `json:"signal_host"`
	SignalPort         int    `json:"signal_port"`
	HubURL             string `json:"hub_url"`
	HubWSURL           string `json:"hub_ws_url"`
	TurnHost           string `json:"turn_host,omitempty"`
	TurnPort           int    `json:"turn_port,omitempty"`
	RelayMaxBitrateBps int64  `json:"relay_max_bitrate_bps"`
	ServerPubKey       string `json:"server_pubkey"`
	LeafSPKIPinHex     string `json:"leaf_spki_pin_hex,omitempty"`
	CAPEM              string `json:"ca_pem,omitempty"`
	InviteCode         string `json:"invite_code,omitempty"`
}

type SignedEnvelope struct {
	PayloadB64 string `json:"p"`
	SigB64     string `json:"s"`
}

func EncodeToken(profile ServerProfile, serverPrivHex string) (string, error) {
	if profile.Version == 0 {
		profile.Version = 2
	}
	raw, err := json.Marshal(profile)
	if err != nil {
		return "", err
	}
	sig, err := auth.SignServerPayload(serverPrivHex, raw)
	if err != nil {
		return "", err
	}
	env := SignedEnvelope{
		PayloadB64: base64.RawURLEncoding.EncodeToString(raw),
		SigB64:     sig,
	}
	envBytes, err := json.Marshal(env)
	if err != nil {
		return "", err
	}
	return TokenPrefix + base64.RawURLEncoding.EncodeToString(envBytes), nil
}

func DecodeAndVerifyToken(token string) (*ServerProfile, error) {
	token = strings.TrimSpace(token)
	if !strings.HasPrefix(token, TokenPrefix) {
		return nil, errors.New("invalid hagedesk config token prefix")
	}
	envBytes, err := base64.RawURLEncoding.DecodeString(strings.TrimPrefix(token, TokenPrefix))
	if err != nil {
		return nil, fmt.Errorf("decode envelope: %w", err)
	}
	var env SignedEnvelope
	if err := json.Unmarshal(envBytes, &env); err != nil {
		return nil, fmt.Errorf("parse envelope: %w", err)
	}
	raw, err := base64.RawURLEncoding.DecodeString(env.PayloadB64)
	if err != nil {
		return nil, fmt.Errorf("decode payload: %w", err)
	}
	var p ServerProfile
	if err := json.Unmarshal(raw, &p); err != nil {
		return nil, fmt.Errorf("parse profile: %w", err)
	}
	if !auth.VerifyServerPayload(p.ServerPubKey, raw, env.SigB64) {
		return nil, errors.New("invalid ed25519 signature on server profile")
	}
	return &p, nil
}

// BuildCompactFilename returns a signature-preserving filename carrying a compact
// base64url profile token (without embedded PEM) so Windows Authenticode remains intact.
func BuildCompactFilename(baseFileName string, compactToken string) string {
	ext := filepath.Ext(baseFileName)
	stem := strings.TrimSuffix(baseFileName, ext)
	bare := strings.TrimPrefix(compactToken, TokenPrefix)
	if len(bare) > 180 {
		// Windows MAX_PATH safe fallback when token is long: caller should use portable ZIP sidecar.
		return stem + ext
	}
	return fmt.Sprintf("%s-srv=%s%s", stem, bare, ext)
}

// StreamPortableZipWithSidecar packages an untouched base binary together with
// a signed `hagedesk.server.json` sidecar file so Authenticode / notarization
// signatures on the executable are never broken.
func StreamPortableZipWithSidecar(w io.Writer, baseBinaryPath, entryName string, profile ServerProfile, configToken string) error {
	zw := zip.NewWriter(w)
	defer zw.Close()

	// 1. Add untouched base binary
	src, err := os.Open(baseBinaryPath)
	if err != nil {
		return err
	}
	defer src.Close()
	info, err := src.Stat()
	if err != nil {
		return err
	}
	hdr, err := zip.FileInfoHeader(info)
	if err != nil {
		return err
	}
	hdr.Name = entryName
	hdr.Method = zip.Store // Fast streaming without double-compressing installers/binaries
	bw, err := zw.CreateHeader(hdr)
	if err != nil {
		return err
	}
	if _, err := io.Copy(bw, src); err != nil {
		return err
	}

	// 2. Add signed hagedesk.server.json sidecar with explicit trusted_pubkey anchor
	sidecar := map[string]any{
		"trusted_pubkey": profile.ServerPubKey,
		"config_token":   configToken,
		"profile":        profile,
	}
	sidecarBytes, err := json.MarshalIndent(sidecar, "", "  ")
	if err != nil {
		return err
	}
	sw, err := zw.Create("hagedesk.server.json")
	if err != nil {
		return err
	}
	_, err = sw.Write(sidecarBytes)
	return err
}
