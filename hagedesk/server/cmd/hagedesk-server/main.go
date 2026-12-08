package main

import (
	"context"
	"crypto/tls"
	"fmt"
	"log"
	"net"
	"net/http"
	"os"
	"os/signal"
	"path/filepath"
	"syscall"
	"time"

	"github.com/hagedesk/hagedesk-server/internal/api"
	"github.com/hagedesk/hagedesk-server/internal/auth"
	"github.com/hagedesk/hagedesk-server/internal/config"
	"github.com/hagedesk/hagedesk-server/internal/store"
	"github.com/hagedesk/hagedesk-server/internal/tlsutil"
)

func main() {
	log.SetFlags(log.LstdFlags | log.Lshortfile)
	cfg := config.Load()

	for _, dir := range []string{cfg.DataDir, cfg.CertsDir, cfg.BinariesDir, cfg.ThumbnailsDir} {
		if err := os.MkdirAll(dir, 0o755); err != nil {
			log.Fatalf("mkdir %s: %v", dir, err)
		}
	}

	st, err := store.Open(filepath.Join(cfg.DataDir, "hagedesk.db"))
	if err != nil {
		log.Fatalf("open sqlite: %v", err)
	}
	defer st.Close()

	// Ensure persistent JWT secret
	jwtSecret := cfg.JWTSecret
	if jwtSecret == "" {
		if v, ok, _ := st.GetSetting("jwt_secret"); ok && v != "" {
			jwtSecret = v
		} else {
			jwtSecret = auth.RandomHex(32)
			_ = st.SetSetting("jwt_secret", jwtSecret)
		}
	}

	// Ensure persistent Ed25519 Server Identity Keypair (signs config tokens & stamped binaries)
	pubHex, okPub, _ := st.GetSetting("server_ed25519_pub")
	privHex, okPriv, _ := st.GetSetting("server_ed25519_priv")
	if !okPub || !okPriv || pubHex == "" || privHex == "" {
		pubHex, privHex, err = auth.GenerateEd25519KeyPair()
		if err != nil {
			log.Fatalf("generate ed25519 key: %v", err)
		}
		_ = st.SetSetting("server_ed25519_pub", pubHex)
		_ = st.SetSetting("server_ed25519_priv", privHex)
	}

	// Ensure initial admin account exists
	if n, _ := st.CountUsers(); n == 0 {
		adminPass := cfg.AdminPass
		generated := false
		if adminPass == "" {
			adminPass = auth.RandomHumanCode(12)
			generated = true
		}
		hash, err := auth.HashPassword(adminPass)
		if err != nil {
			log.Fatalf("hash admin password: %v", err)
		}
		if _, err := st.CreateUser(cfg.AdminUser, hash, "admin"); err != nil {
			log.Fatalf("create initial admin: %v", err)
		}
		if generated {
			log.Printf("================================================================")
			log.Printf(" INITIAL ADMIN ACCOUNT CREATED (save this password!):")
			log.Printf("   Username: %s", cfg.AdminUser)
			log.Printf("   Password: %s", adminPass)
			log.Printf("================================================================")
		} else {
			log.Printf("[init] created admin account %q from HAGEDESK_ADMIN_PASS", cfg.AdminUser)
		}
	}

	// Setup TLS + ACME + persistent Root CA
	var tlsBundle *tlsutil.Bundle
	if cfg.TLSMode != "off" {
		tlsBundle, err = tlsutil.Setup(cfg)
		if err != nil {
			log.Fatalf("tls setup: %v", err)
		}
		log.Printf("[tls] mode=%s external_files=%v acme=%v leaf_spki_pin_hex=%s", cfg.TLSMode, tlsBundle.UsingExternalCert, tlsBundle.UsingACME, tlsBundle.LeafSPKIPinHex)
	}

	srv := api.New(cfg, st, tlsBundle, []byte(jwtSecret), pubHex, privHex)
	handler := srv.Handler()

	if tok, err := srv.BuildConfigToken(""); err == nil {
		log.Printf("================================================================")
		log.Printf(" HageDesk Hub %s ready (%s:%d | signal %s:%d)", api.ServerVersion, cfg.PublicHost(), cfg.PreferredPublicPort, cfg.EffectiveSignalHost(), cfg.SignalPort)
		log.Printf(" One-click Client Config Token (paste into any HageDesk client):")
		log.Printf("   %s", tok)
		log.Printf("================================================================")
	}

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()

	httpServer := &http.Server{
		Handler:           handler,
		ReadHeaderTimeout: 10 * time.Second,
		IdleTimeout:       90 * time.Second,
	}

	// 1. Optional plain HTTP listener (for external reverse proxy or dev)
	if cfg.PlainHTTPPort > 0 {
		addr := fmt.Sprintf("%s:%d", cfg.BindAddr, cfg.PlainHTTPPort)
		go func() {
			log.Printf("[http-plain] listening on %s", addr)
			plainSrv := &http.Server{Addr: addr, Handler: handler, ReadHeaderTimeout: 10 * time.Second}
			go func() {
				<-ctx.Done()
				_ = plainSrv.Shutdown(context.Background())
			}()
			if err := plainSrv.ListenAndServe(); err != nil && err != http.ErrServerClosed {
				log.Printf("[http-plain] stopped: %v", err)
			}
		}()
	}

	// 2. Port 80 HTTP-01 ACME challenge + HTTPS redirect
	if cfg.TLSMode != "off" && cfg.HTTPPort > 0 {
		addr80 := fmt.Sprintf("%s:%d", cfg.BindAddr, cfg.HTTPPort)
		redirect := http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			if r.URL.Path == "/health" {
				handler.ServeHTTP(w, r)
				return
			}
			target := "https://" + r.Host + r.URL.RequestURI()
			http.Redirect(w, r, target, http.StatusMovedPermanently)
		})
		var h80 http.Handler = redirect
		if tlsBundle != nil && tlsBundle.HTTPChallenge != nil {
			h80 = tlsBundle.HTTPChallenge
		}
		go func() {
			log.Printf("[http-80] listening on %s (ACME HTTP-01 + redirect)", addr80)
			s80 := &http.Server{Addr: addr80, Handler: h80, ReadHeaderTimeout: 10 * time.Second}
			go func() {
				<-ctx.Done()
				_ = s80.Shutdown(context.Background())
			}()
			if err := s80.ListenAndServe(); err != nil && err != http.ErrServerClosed {
				log.Printf("[http-80] stopped: %v", err)
			}
		}()
	}

	// 3. TLS listeners (9443 by default; SNI splice only when TURNS backend is configured)
	if cfg.TLSMode != "off" && tlsBundle != nil {
		for _, port := range []int{cfg.HTTPSPort, cfg.AltHTTPSPort} {
			if port <= 0 {
				continue
			}
			p := port
			go func() {
				addr := fmt.Sprintf("%s:%d", cfg.BindAddr, p)
				ln, err := net.Listen("tcp", addr)
				if err != nil {
					log.Fatalf("[tls-%d] listen %s failed: %v", p, addr, err)
				}
				if cfg.TurnDomain != "" && cfg.TurnsBackend != "" {
					log.Printf("[tls-%d] listening on %s (HTTPS/WSS + SNI TURNS -> %s for %s)", p, addr, cfg.TurnsBackend, cfg.TurnDomain)
					if err := tlsutil.ServeSNI(ctx, ln, tlsBundle.TLSConfig, httpServer, cfg.TurnDomain, cfg.TurnsBackend); err != nil {
						log.Printf("[tls-%d] stopped: %v", p, err)
					}
					return
				}
				log.Printf("[tls-%d] listening on %s (HageDesk Hub HTTPS/WSS)", p, addr)
				tlsLn := tls.NewListener(ln, tlsBundle.TLSConfig)
				go func() {
					<-ctx.Done()
					_ = tlsLn.Close()
				}()
				if err := httpServer.Serve(tlsLn); err != nil && err != http.ErrServerClosed {
					log.Printf("[tls-%d] stopped: %v", p, err)
				}
			}()
		}
	}

	<-ctx.Done()
	log.Printf("[shutdown] gracefully stopping...")
	shutCtx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	_ = httpServer.Shutdown(shutCtx)
}
