package stamper

import (
	"archive/zip"
	"bytes"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/hagedesk/hagedesk-server/internal/auth"
)

func TestTokenSignVerifyAndSidecarZip(t *testing.T) {
	pub, priv, err := auth.GenerateEd25519KeyPair()
	if err != nil {
		t.Fatalf("keygen: %v", err)
	}
	prof := ServerProfile{
		Version:            2,
		Name:               "HageDesk-Test",
		SignalHost:         "desk.hage.pw",
		SignalPort:         9099,
		HubURL:             "https://desk.hage.pw:9443",
		HubWSURL:           "wss://desk.hage.pw:9443/ws/hub",
		TurnHost:           "turn.hage.pw",
		TurnPort:           3478,
		RelayMaxBitrateBps: 1400000,
		ServerPubKey:       pub,
		LeafSPKIPinHex:     strings.Repeat("ab", 32),
	}
	tok, err := EncodeToken(prof, priv)
	if err != nil {
		t.Fatalf("encode: %v", err)
	}
	if !strings.HasPrefix(tok, TokenPrefix) {
		t.Fatalf("unexpected prefix: %s", tok)
	}
	decoded, err := DecodeAndVerifyToken(tok)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if decoded.SignalHost != "desk.hage.pw" || decoded.SignalPort != 9099 || decoded.HubURL != prof.HubURL {
		t.Fatalf("mismatch decoded profile: %+v", decoded)
	}

	// Verify tamper detection
	tampered := tok[:len(tok)-2] + "ZZ"
	if _, err := DecodeAndVerifyToken(tampered); err == nil {
		t.Fatalf("expected signature verification failure on tampered token")
	}

	// Verify signature-preserving portable ZIP sidecar
	tmpDir := t.TempDir()
	fakeExe := filepath.Join(tmpDir, "HageDesk-windows-x64.exe")
	origBytes := []byte("MZ_FAKE_SIGNED_BINARY_PAYLOAD_DO_NOT_MUTATE")
	if err := os.WriteFile(fakeExe, origBytes, 0o644); err != nil {
		t.Fatal(err)
	}
	var zipBuf bytes.Buffer
	if err := StreamPortableZipWithSidecar(&zipBuf, fakeExe, "HageDesk.exe", prof, tok); err != nil {
		t.Fatalf("zip stream: %v", err)
	}
	zr, err := zip.NewReader(bytes.NewReader(zipBuf.Bytes()), int64(zipBuf.Len()))
	if err != nil {
		t.Fatalf("zip read: %v", err)
	}
	seenBin, seenSidecar := false, false
	for _, f := range zr.File {
		rc, err := f.Open()
		if err != nil {
			t.Fatal(err)
		}
		var b bytes.Buffer
		_, _ = b.ReadFrom(rc)
		_ = rc.Close()
		switch f.Name {
		case "HageDesk.exe":
			seenBin = true
			if !bytes.Equal(b.Bytes(), origBytes) {
				t.Fatalf("binary payload was mutated!")
			}
		case "hagedesk.server.json":
			seenSidecar = true
			if !strings.Contains(b.String(), tok) {
				t.Fatalf("sidecar missing config token")
			}
		}
	}
	if !seenBin || !seenSidecar {
		t.Fatalf("missing expected entries: bin=%v sidecar=%v", seenBin, seenSidecar)
	}
}
