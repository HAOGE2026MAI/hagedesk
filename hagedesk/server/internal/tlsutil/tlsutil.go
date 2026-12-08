package tlsutil

import (
	"bufio"
	"bytes"
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/base64"
	"encoding/binary"
	"encoding/hex"
	"encoding/pem"
	"errors"
	"fmt"
	"io"
	"log"
	"math/big"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"

	"golang.org/x/crypto/acme/autocert"

	"github.com/hagedesk/hagedesk-server/internal/config"
)

type fileCertReloader struct {
	certPath string
	keyPath  string
	mu       sync.RWMutex
	cert     *tls.Certificate
	certMod  time.Time
	certSize int64
	keyMod   time.Time
	keySize  int64
	lastChk  time.Time
}

func newFileCertReloader(certPath, keyPath string) (*fileCertReloader, error) {
	r := &fileCertReloader{certPath: certPath, keyPath: keyPath}
	if err := r.reloadLocked(); err != nil {
		return nil, err
	}
	return r, nil
}

func (r *fileCertReloader) reloadLocked() error {
	cStat, err := os.Stat(r.certPath)
	if err != nil {
		return err
	}
	kStat, err := os.Stat(r.keyPath)
	if err != nil {
		return err
	}
	if r.cert != nil &&
		cStat.ModTime().Equal(r.certMod) && cStat.Size() == r.certSize &&
		kStat.ModTime().Equal(r.keyMod) && kStat.Size() == r.keySize {
		r.lastChk = time.Now()
		return nil
	}
	c, err := tls.LoadX509KeyPair(r.certPath, r.keyPath)
	if err != nil {
		return err
	}
	r.cert = &c
	r.certMod = cStat.ModTime()
	r.certSize = cStat.Size()
	r.keyMod = kStat.ModTime()
	r.keySize = kStat.Size()
	r.lastChk = time.Now()
	log.Printf("[tls] loaded external cert %s", r.certPath)
	return nil
}

func (r *fileCertReloader) GetCertificate() (*tls.Certificate, error) {
	r.mu.RLock()
	needCheck := time.Since(r.lastChk) >= 30*time.Second
	cur := r.cert
	r.mu.RUnlock()
	if !needCheck && cur != nil {
		return cur, nil
	}
	r.mu.Lock()
	defer r.mu.Unlock()
	if err := r.reloadLocked(); err != nil {
		if r.cert != nil {
			log.Printf("[tls] cert hot-reload failed (keeping previous): %v", err)
			return r.cert, nil
		}
		return nil, err
	}
	return r.cert, nil
}

type Bundle struct {
	TLSConfig         *tls.Config
	HTTPChallenge     http.Handler
	RootCAPEM         string
	RootCASPKIPin     string
	LeafSPKIPinHex    string
	UsingACME         bool
	UsingExternalCert bool
	acmeManager       *autocert.Manager
	fileReloader      *fileCertReloader
	selfCert          tls.Certificate
}

func Setup(cfg *config.Config) (*Bundle, error) {
	if err := os.MkdirAll(cfg.CertsDir, 0o755); err != nil {
		return nil, err
	}

	caPEM, caPin, leafPinHex, selfCert, err := ensureSelfSigned(cfg)
	if err != nil {
		return nil, fmt.Errorf("self-signed tls setup: %w", err)
	}

	b := &Bundle{
		RootCAPEM:      caPEM,
		RootCASPKIPin:  caPin,
		LeafSPKIPinHex: leafPinHex,
		selfCert:       selfCert,
	}

	// Prefer hot-reloading external ACME/DNS-01 certificate files when configured and present.
	if cfg.TLSCertFile != "" && cfg.TLSKeyFile != "" && (cfg.TLSMode == "files" || cfg.TLSMode == "auto") {
		if rel, err := newFileCertReloader(cfg.TLSCertFile, cfg.TLSKeyFile); err == nil {
			b.fileReloader = rel
			b.UsingExternalCert = true
		} else if cfg.TLSMode == "files" {
			return nil, fmt.Errorf("load external TLS files (%s, %s): %w", cfg.TLSCertFile, cfg.TLSKeyFile, err)
		} else {
			log.Printf("[tls] external cert files not ready yet (%v); falling back to self-signed until issued", err)
		}
	}

	hosts := cfg.AllTLSHosts()
	wantACME := !b.UsingExternalCert && (cfg.TLSMode == "acme" || (cfg.TLSMode == "auto" && cfg.HTTPPort > 0)) && len(hosts) > 0
	if wantACME {
		acmeDir := filepath.Join(cfg.CertsDir, "acme")
		_ = os.MkdirAll(acmeDir, 0o700)
		m := &autocert.Manager{
			Prompt:     autocert.AcceptTOS,
			Cache:      autocert.DirCache(acmeDir),
			HostPolicy: autocert.HostWhitelist(hosts...),
			Email:      cfg.ACMEEmail,
		}
		b.acmeManager = m
		b.UsingACME = true
		b.HTTPChallenge = m.HTTPHandler(nil)
	}

	b.TLSConfig = &tls.Config{
		MinVersion: tls.VersionTLS12,
		NextProtos: []string{"h2", "http/1.1", "acme-tls/1"},
		GetCertificate: func(hello *tls.ClientHelloInfo) (*tls.Certificate, error) {
			if b.fileReloader != nil {
				if cert, err := b.fileReloader.GetCertificate(); err == nil && cert != nil {
					return cert, nil
				}
			}
			if b.acmeManager != nil && hello.ServerName != "" && net.ParseIP(hello.ServerName) == nil {
				cert, err := b.acmeManager.GetCertificate(hello)
				if err == nil && cert != nil {
					go exportCertForCoturn(cfg.CertsDir, hello.ServerName, cert)
					return cert, nil
				}
				if cfg.TLSMode == "acme" {
					return nil, err
				}
				log.Printf("[tls] acme fallback to self-signed for %q: %v", hello.ServerName, err)
			}
			return &b.selfCert, nil
		},
	}

	return b, nil
}

var exportMu sync.Mutex

func exportCertForCoturn(certsDir, serverName string, cert *tls.Certificate) {
	if len(cert.Certificate) == 0 || cert.PrivateKey == nil {
		return
	}
	exportMu.Lock()
	defer exportMu.Unlock()

	var certBuf bytes.Buffer
	for _, der := range cert.Certificate {
		_ = pem.Encode(&certBuf, &pem.Block{Type: "CERTIFICATE", Bytes: der})
	}
	keyDER, err := x509.MarshalPKCS8PrivateKey(cert.PrivateKey)
	if err != nil {
		return
	}
	keyPEM := pem.EncodeToMemory(&pem.Block{Type: "PRIVATE KEY", Bytes: keyDER})

	// Export live cert/key so Coturn can reload valid Let's Encrypt certs too.
	_ = os.WriteFile(filepath.Join(certsDir, "live.crt"), certBuf.Bytes(), 0o644)
	_ = os.WriteFile(filepath.Join(certsDir, "live.key"), keyPEM, 0o600)
	if strings.HasPrefix(strings.ToLower(serverName), "turn.") {
		_ = os.WriteFile(filepath.Join(certsDir, "turn.crt"), certBuf.Bytes(), 0o644)
		_ = os.WriteFile(filepath.Join(certsDir, "turn.key"), keyPEM, 0o600)
	}
}

func ensureSelfSigned(cfg *config.Config) (caPEMStr string, spkiPin string, leafPinHex string, leaf tls.Certificate, err error) {
	caCertPath := filepath.Join(cfg.CertsDir, "ca.crt")
	caKeyPath := filepath.Join(cfg.CertsDir, "ca.key")
	leafCertPath := filepath.Join(cfg.CertsDir, "server.crt")
	leafKeyPath := filepath.Join(cfg.CertsDir, "server.key")

	var caCert *x509.Certificate
	var caKey *ecdsa.PrivateKey
	var caPEMBytes []byte

	if bCert, err1 := os.ReadFile(caCertPath); err1 == nil {
		if bKey, err2 := os.ReadFile(caKeyPath); err2 == nil {
			blockC, _ := pem.Decode(bCert)
			blockK, _ := pem.Decode(bKey)
			if blockC != nil && blockK != nil {
				if parsedC, e1 := x509.ParseCertificate(blockC.Bytes); e1 == nil {
					if parsedK, e2 := x509.ParseECPrivateKey(blockK.Bytes); e2 == nil {
						caCert = parsedC
						caKey = parsedK
						caPEMBytes = bCert
					}
				}
			}
		}
	}

	if caCert == nil {
		caKey, err = ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
		if err != nil {
			return "", "", "", tls.Certificate{}, err
		}
		serial, _ := rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 128))
		tmpl := &x509.Certificate{
			SerialNumber:          serial,
			Subject:               pkix.Name{CommonName: cfg.ServerName + " Root CA", Organization: []string{"HageDesk Self-Hosted"}},
			NotBefore:             time.Now().Add(-5 * time.Minute),
			NotAfter:              time.Now().Add(10 * 365 * 24 * time.Hour),
			KeyUsage:              x509.KeyUsageCertSign | x509.KeyUsageCRLSign | x509.KeyUsageDigitalSignature,
			BasicConstraintsValid: true,
			IsCA:                  true,
			MaxPathLen:            1,
		}
		caDER, err := x509.CreateCertificate(rand.Reader, tmpl, tmpl, &caKey.PublicKey, caKey)
		if err != nil {
			return "", "", "", tls.Certificate{}, err
		}
		caCert, err = x509.ParseCertificate(caDER)
		if err != nil {
			return "", "", "", tls.Certificate{}, err
		}
		caPEMBytes = pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: caDER})
		caKeyDER, err := x509.MarshalECPrivateKey(caKey)
		if err != nil {
			return "", "", "", tls.Certificate{}, err
		}
		caKeyPEM := pem.EncodeToMemory(&pem.Block{Type: "EC PRIVATE KEY", Bytes: caKeyDER})
		_ = os.WriteFile(caCertPath, caPEMBytes, 0o644)
		_ = os.WriteFile(caKeyPath, caKeyPEM, 0o600)
	}

	spkiSum := sha256.Sum256(caCert.RawSubjectPublicKeyInfo)
	spkiPin = "sha256/" + base64.StdEncoding.EncodeToString(spkiSum[:])

	// Always ensure leaf cert covers current hosts & IPs and is valid for >30 days.
	if existing, err := tls.LoadX509KeyPair(leafCertPath, leafKeyPath); err == nil && len(existing.Certificate) > 0 {
		if parsed, e := x509.ParseCertificate(existing.Certificate[0]); e == nil {
			if time.Until(parsed.NotAfter) > 30*24*time.Hour && leafCoversConfig(parsed, cfg) {
				ensureCoturnFallbackCerts(cfg.CertsDir, leafCertPath, leafKeyPath)
				leafSum := sha256.Sum256(parsed.RawSubjectPublicKeyInfo)
				return string(caPEMBytes), spkiPin, hex.EncodeToString(leafSum[:]), existing, nil
			}
		}
	}

	leafKey, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		return "", "", "", tls.Certificate{}, err
	}
	serial, _ := rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 128))
	dnsNames := append([]string{"localhost"}, cfg.AllTLSHosts()...)
	ips := []net.IP{net.ParseIP("127.0.0.1"), net.ParseIP("::1")}
	for _, s := range []string{cfg.PublicIP, cfg.PrivateIP} {
		if ip := net.ParseIP(s); ip != nil {
			ips = append(ips, ip)
		}
	}
	leafTmpl := &x509.Certificate{
		SerialNumber: serial,
		Subject:      pkix.Name{CommonName: cfg.PublicHost(), Organization: []string{"HageDesk"}},
		NotBefore:    time.Now().Add(-5 * time.Minute),
		NotAfter:     time.Now().Add(820 * 24 * time.Hour),
		KeyUsage:     x509.KeyUsageDigitalSignature | x509.KeyUsageKeyEncipherment,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
		DNSNames:     dnsNames,
		IPAddresses:  ips,
	}
	leafDER, err := x509.CreateCertificate(rand.Reader, leafTmpl, caCert, &leafKey.PublicKey, caKey)
	if err != nil {
		return "", "", "", tls.Certificate{}, err
	}
	parsedLeaf, err := x509.ParseCertificate(leafDER)
	if err != nil {
		return "", "", "", tls.Certificate{}, err
	}
	leafSum := sha256.Sum256(parsedLeaf.RawSubjectPublicKeyInfo)
	leafPinHex = hex.EncodeToString(leafSum[:])

	var chain bytes.Buffer
	_ = pem.Encode(&chain, &pem.Block{Type: "CERTIFICATE", Bytes: leafDER})
	chain.Write(caPEMBytes)

	leafKeyDER, err := x509.MarshalECPrivateKey(leafKey)
	if err != nil {
		return "", "", "", tls.Certificate{}, err
	}
	leafKeyPEM := pem.EncodeToMemory(&pem.Block{Type: "EC PRIVATE KEY", Bytes: leafKeyDER})
	_ = os.WriteFile(leafCertPath, chain.Bytes(), 0o644)
	_ = os.WriteFile(leafKeyPath, leafKeyPEM, 0o600)
	ensureCoturnFallbackCerts(cfg.CertsDir, leafCertPath, leafKeyPath)

	leaf, err = tls.X509KeyPair(chain.Bytes(), leafKeyPEM)
	return string(caPEMBytes), spkiPin, leafPinHex, leaf, err
}

func ensureCoturnFallbackCerts(certsDir, leafCertPath, leafKeyPath string) {
	turnCrt := filepath.Join(certsDir, "turn.crt")
	turnKey := filepath.Join(certsDir, "turn.key")
	if _, err := os.Stat(turnCrt); os.IsNotExist(err) {
		if b, e := os.ReadFile(leafCertPath); e == nil {
			_ = os.WriteFile(turnCrt, b, 0o644)
		}
	}
	if _, err := os.Stat(turnKey); os.IsNotExist(err) {
		if b, e := os.ReadFile(leafKeyPath); e == nil {
			_ = os.WriteFile(turnKey, b, 0o600)
		}
	}
}

func leafCoversConfig(cert *x509.Certificate, cfg *config.Config) bool {
	if cfg.PublicIP != "" {
		if ip := net.ParseIP(cfg.PublicIP); ip != nil {
			found := false
			for _, cip := range cert.IPAddresses {
				if cip.Equal(ip) {
					found = true
					break
				}
			}
			if !found {
				return false
			}
		}
	}
	for _, h := range cfg.AllTLSHosts() {
		found := false
		for _, d := range cert.DNSNames {
			if strings.EqualFold(d, h) {
				found = true
				break
			}
		}
		if !found {
			return false
		}
	}
	return true
}

// --- Built-in Layer-4 SNI Multiplexer ---

type prefixConn struct {
	net.Conn
	r io.Reader
}

func (p *prefixConn) Read(b []byte) (int, error) {
	return p.r.Read(b)
}

type chanListener struct {
	ch   chan net.Conn
	addr net.Addr
	once sync.Once
	done chan struct{}
}

func newChanListener(addr net.Addr) *chanListener {
	return &chanListener{ch: make(chan net.Conn, 128), addr: addr, done: make(chan struct{})}
}

func (l *chanListener) Accept() (net.Conn, error) {
	select {
	case c, ok := <-l.ch:
		if !ok {
			return nil, net.ErrClosed
		}
		return c, nil
	case <-l.done:
		return nil, net.ErrClosed
	}
}

func (l *chanListener) Close() error {
	l.once.Do(func() {
		close(l.done)
	})
	return nil
}

func (l *chanListener) Addr() net.Addr { return l.addr }

// ServeSNI accepts TLS connections on ln, splices connections whose SNI matches turnDomain
// directly to turnsBackend (Coturn TLS), and serves all other TLS connections via srv.
func ServeSNI(ctx context.Context, ln net.Listener, tlsCfg *tls.Config, srv *http.Server, turnDomain, turnsBackend string) error {
	httpLn := newChanListener(ln.Addr())
	tlsLn := tls.NewListener(httpLn, tlsCfg)

	errCh := make(chan error, 1)
	go func() {
		errCh <- srv.Serve(tlsLn)
	}()

	go func() {
		<-ctx.Done()
		_ = ln.Close()
		_ = httpLn.Close()
	}()

	for {
		rawConn, err := ln.Accept()
		if err != nil {
			select {
			case <-ctx.Done():
				return nil
			default:
				return err
			}
		}
		go func(c net.Conn) {
			_ = c.SetReadDeadline(time.Now().Add(5 * time.Second))
			sni, peeked, err := PeekClientHelloSNI(c)
			_ = c.SetReadDeadline(time.Time{})
			if err != nil {
				_ = c.Close()
				return
			}
			wrapped := &prefixConn{
				Conn: c,
				r:    io.MultiReader(bytes.NewReader(peeked), c),
			}
			if turnDomain != "" && turnsBackend != "" && strings.EqualFold(sni, turnDomain) {
				spliceTCP(wrapped, turnsBackend)
				return
			}
			select {
			case httpLn.ch <- wrapped:
			case <-httpLn.done:
				_ = wrapped.Close()
			}
		}(rawConn)
	}
}

func spliceTCP(client net.Conn, backendAddr string) {
	defer client.Close()
	up, err := net.DialTimeout("tcp", backendAddr, 5*time.Second)
	if err != nil {
		log.Printf("[sni] turn backend dial failed (%s): %v", backendAddr, err)
		return
	}
	defer up.Close()

	var wg sync.WaitGroup
	wg.Add(2)
	go func() {
		defer wg.Done()
		_, _ = io.Copy(up, client)
		if tc, ok := up.(*net.TCPConn); ok {
			_ = tc.CloseWrite()
		}
	}()
	go func() {
		defer wg.Done()
		_, _ = io.Copy(client, up)
		if tc, ok := client.(*net.TCPConn); ok {
			_ = tc.CloseWrite()
		}
	}()
	wg.Wait()
}

// PeekClientHelloSNI reads the initial TLS record without consuming it for the caller,
// returning the extracted SNI server_name (or "" if absent/non-TLS) and all bytes read.
func PeekClientHelloSNI(r io.Reader) (string, []byte, error) {
	br := bufio.NewReader(r)
	hdr := make([]byte, 5)
	if _, err := io.ReadFull(br, hdr); err != nil {
		return "", nil, err
	}
	// TLS Handshake record type = 0x16
	if hdr[0] != 0x16 {
		return "", hdr, nil
	}
	recLen := int(binary.BigEndian.Uint16(hdr[3:5]))
	if recLen <= 0 || recLen > 16384 {
		return "", hdr, errors.New("invalid tls record length")
	}
	body := make([]byte, recLen)
	if _, err := io.ReadFull(br, body); err != nil {
		return "", nil, err
	}
	full := append(hdr, body...)
	return parseSNI(body), full, nil
}

func parseSNI(hs []byte) string {
	// Handshake type 0x01 = ClientHello; 4 bytes header (1 type + 3 len)
	if len(hs) < 42 || hs[0] != 0x01 {
		return ""
	}
	pos := 4 + 2 + 32 // skip hs hdr + legacy_version + random
	if pos >= len(hs) {
		return ""
	}
	// Session ID
	sidLen := int(hs[pos])
	pos += 1 + sidLen
	if pos+2 > len(hs) {
		return ""
	}
	// Cipher suites
	csLen := int(binary.BigEndian.Uint16(hs[pos : pos+2]))
	pos += 2 + csLen
	if pos+1 > len(hs) {
		return ""
	}
	// Compression methods
	compLen := int(hs[pos])
	pos += 1 + compLen
	if pos+2 > len(hs) {
		return ""
	}
	// Extensions
	extTotal := int(binary.BigEndian.Uint16(hs[pos : pos+2]))
	pos += 2
	end := pos + extTotal
	if end > len(hs) {
		end = len(hs)
	}
	for pos+4 <= end {
		extType := binary.BigEndian.Uint16(hs[pos : pos+2])
		extLen := int(binary.BigEndian.Uint16(hs[pos+2 : pos+4]))
		pos += 4
		if pos+extLen > end {
			break
		}
		if extType == 0x0000 && extLen >= 5 { // server_name
			listLen := int(binary.BigEndian.Uint16(hs[pos : pos+2]))
			p := pos + 2
			listEnd := p + listLen
			if listEnd > pos+extLen {
				listEnd = pos + extLen
			}
			for p+3 <= listEnd {
				nameType := hs[p]
				nameLen := int(binary.BigEndian.Uint16(hs[p+1 : p+3]))
				p += 3
				if p+nameLen > listEnd {
					break
				}
				if nameType == 0x00 {
					return string(hs[p : p+nameLen])
				}
				p += nameLen
			}
		}
		pos += extLen
	}
	return ""
}
