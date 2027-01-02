// RinCast cloud server.
//
// Provides accounts, headset sign-in via short codes, PC presence, and the
// rendezvous service that lets a headset reach its owner's PCs from any
// network. Local (same-LAN) streaming never touches this server.
package main

import (
	"context"
	"crypto/rand"
	"errors"
	"flag"
	"fmt"
	"io"
	"io/fs"
	"log"
	"net"
	"net/http"
	"os"
	"os/signal"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"
)

// maxConnections caps simultaneous TCP connections the HTTP listener will hold;
// Accept blocks beyond it, shedding connection floods before they exhaust file
// descriptors (P2-11). Set far above any realistic self-hosted deployment (one
// keep-alive connection per online device), so published clients never hit it.
const maxConnections = 8192

func envOr(key, fallback string) string {
	if v := os.Getenv(key); v != "" {
		return v
	}
	return fallback
}

func envInt(key string, fallback int) int {
	if v, err := strconv.Atoi(os.Getenv(key)); err == nil {
		return v
	}
	return fallback
}

func envDuration(key string, fallback time.Duration) time.Duration {
	if v := os.Getenv(key); v != "" {
		if d, err := time.ParseDuration(v); err == nil {
			return d
		}
	}
	return fallback
}

// cidrList is a repeatable, comma-separated flag value for -trust-proxy-cidr.
type cidrList []string

func (c *cidrList) String() string { return strings.Join(*c, ",") }

func (c *cidrList) Set(v string) error {
	for _, part := range strings.Split(v, ",") {
		if part = strings.TrimSpace(part); part != "" {
			*c = append(*c, part)
		}
	}
	return nil
}

// loadOrCreateKey reads the JWT signing key, creating it only when the file does
// not exist. A transient read failure (EACCES, read-only mount) or a truncated
// file must never be mistaken for "no key yet": silently regenerating would sign
// every user out at once and the old key would be unrecoverable (P2-4).
func loadOrCreateKey(path string) ([]byte, error) {
	data, err := os.ReadFile(path)
	if err == nil {
		if len(data) < 32 {
			return nil, fmt.Errorf("signing key at %s is %d bytes; expected at least 32 (file looks truncated or corrupted), refusing to start", path, len(data))
		}
		return data, nil
	}
	if !errors.Is(err, fs.ErrNotExist) {
		return nil, fmt.Errorf("could not read signing key at %s: %w", path, err)
	}
	key := make([]byte, 64)
	if _, err := rand.Read(key); err != nil {
		return nil, err
	}
	if err := os.WriteFile(path, key, 0o600); err != nil {
		return nil, err
	}
	// WriteFile's perm only applies at creation and is masked by umask; make the
	// mode explicit so the key is never group/world readable.
	if err := os.Chmod(path, 0o600); err != nil {
		return nil, err
	}
	log.Printf("generated a new signing key at %s; any access tokens issued by a previous key are now invalid", path)
	return key, nil
}

// resetPassword gives an account a new random password and signs out all its
// devices. It opens the database directly, so the server must not be running.
// The new password is written to out; callers must point out at a 0600 file, not
// stdout, so it never lands in the journal or shell history (P2-5).
func resetPassword(dataDir, email string, out io.Writer) error {
	path := filepath.Join(dataDir, "rincast.db")
	if _, err := os.Stat(path); err != nil {
		return fmt.Errorf("no database at %s; pass -data if it is elsewhere", path)
	}
	store, err := OpenStore(path)
	if err != nil {
		return fmt.Errorf("could not open %s (stop the server first, it keeps the database locked): %w", path, err)
	}
	defer store.Close()
	u, err := store.UserByEmail(email)
	if err != nil {
		return fmt.Errorf("no account with the email %q", email)
	}
	password := randomToken(18)
	newHash, err := HashPassword(password)
	if err != nil {
		return err
	}
	if _, err := store.ChangePassword(u.ID, "", newHash, "", time.Now().Unix(), ""); err != nil {
		return err
	}
	fmt.Fprintf(out, "New password for %s: %s\nAll of this account's devices are signed out. Give it to the user and ask them to change it in their account settings; it isn't shown again.\n", u.Email, password)
	return nil
}

// resetPasswordToFile resets a password into a 0600 file instead of stdout (P2-5).
func resetPasswordToFile(dataDir, email, outFile string) error {
	if outFile == "" {
		outFile = filepath.Join(dataDir, "reset-password.txt")
	}
	f, err := os.OpenFile(outFile, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0o600)
	if err != nil {
		return fmt.Errorf("could not create %s: %w", outFile, err)
	}
	if err := resetPassword(dataDir, email, f); err != nil {
		f.Close()
		os.Remove(outFile)
		return err
	}
	if err := f.Chmod(0o600); err != nil {
		f.Close()
		return err
	}
	return f.Close()
}

// healthCheck probes this host's own /api/v1/health and returns a process exit
// code, so a distroless container (no shell, no curl) can still have a Docker
// HEALTHCHECK (P2-9). The URL is fixed to the loopback form of the configured
// listen address — never user input — so this is not an SSRF sink.
func healthCheck(httpAddr string) int {
	host := httpAddr
	if h, p, err := net.SplitHostPort(httpAddr); err == nil {
		if h == "" || h == "0.0.0.0" || h == "::" || h == "[::]" {
			h = "127.0.0.1"
		}
		host = net.JoinHostPort(h, p)
	}
	client := &http.Client{Timeout: 3 * time.Second}
	resp, err := client.Get("http://" + host + "/api/v1/health")
	if err != nil {
		return 1
	}
	defer resp.Body.Close()
	if resp.StatusCode != 200 {
		return 1
	}
	return 0
}

// limitedListener caps concurrent connections (P2-11). Accept blocks until a slot
// frees or the listener is closed, so a connection flood can't grow unbounded and
// shutdown still unblocks a parked Accept.
type limitedListener struct {
	net.Listener
	sem  chan struct{}
	done chan struct{}
	once sync.Once
}

func limitConnections(l net.Listener, n int) net.Listener {
	return &limitedListener{Listener: l, sem: make(chan struct{}, n), done: make(chan struct{})}
}

func (l *limitedListener) Accept() (net.Conn, error) {
	select {
	case l.sem <- struct{}{}:
	case <-l.done:
		return nil, errors.New("listener closed")
	}
	c, err := l.Listener.Accept()
	if err != nil {
		<-l.sem
		return nil, err
	}
	return &limitedConn{Conn: c, sem: l.sem}, nil
}

func (l *limitedListener) Close() error {
	l.once.Do(func() { close(l.done) })
	return l.Listener.Close()
}

type limitedConn struct {
	net.Conn
	sem  chan struct{}
	once sync.Once
}

func (c *limitedConn) Close() error {
	err := c.Conn.Close()
	c.once.Do(func() { <-c.sem })
	return err
}

func main() { os.Exit(run()) }

// run holds the server lifecycle so every exit path runs the same deferred cleanup
// and returns a real exit code, instead of a log.Fatalf in the listener goroutine
// skipping the defers (P2-7).
func run() int {
	httpAddr := flag.String("http", envOr("RINCAST_HTTP", ":8080"), "HTTP listen address")
	udpAddr := flag.String("udp", envOr("RINCAST_UDP", ":38720"), "UDP rendezvous listen address")
	dataDir := flag.String("data", envOr("RINCAST_DATA", "./data"), "data directory")
	publicURL := flag.String("public-url", envOr("RINCAST_PUBLIC_URL", "http://localhost:8080"), "public base URL")
	rvHost := flag.String("rendezvous-host", envOr("RINCAST_RENDEZVOUS_HOST", "localhost"), "host clients use for UDP rendezvous")
	allowSignups := flag.Bool("allow-signups", envOr("RINCAST_ALLOW_SIGNUPS", "true") == "true", "allow account registration")
	trustProxy := flag.Bool("trust-proxy", envOr("RINCAST_TRUST_PROXY", "false") == "true", "deprecated: no longer trusts all X-Forwarded-For; use -trust-proxy-cidr")
	var trustProxyCIDRs cidrList
	flag.Var(&trustProxyCIDRs, "trust-proxy-cidr", "CIDR of a reverse proxy allowed to set X-Forwarded-For; repeatable or comma-separated (loopback is always trusted). Env: RINCAST_TRUST_PROXY_CIDR")
	if v := os.Getenv("RINCAST_TRUST_PROXY_CIDR"); v != "" {
		_ = trustProxyCIDRs.Set(v)
	}
	maxUsers := flag.Int("max-users", envInt("RINCAST_MAX_USERS", 0), "maximum number of accounts (0 = no limit)")
	privacyURL := flag.String("privacy-url", envOr("RINCAST_PRIVACY_URL", ""), "link to the privacy policy, shown on the account site")
	imprintURL := flag.String("imprint-url", envOr("RINCAST_IMPRINT_URL", ""), "link to the legal notice, shown on the account site")
	termsURL := flag.String("terms-url", envOr("RINCAST_TERMS_URL", ""), "link to the terms of service, shown on the account site")
	downloadURL := flag.String("download-url", envOr("RINCAST_DOWNLOAD_URL", ""), "where to get the apps, shown on the account site")
	contact := flag.String("contact", envOr("RINCAST_CONTACT", ""), "how to reach the operator, shown next to the password help")
	adminToken := flag.String("admin-token", envOr("RINCAST_ADMIN_TOKEN", ""), "operator token; a bearer of it sees lockout stats on /health (empty disables)")
	refreshGrace := flag.Duration("refresh-grace", envDuration("RINCAST_REFRESH_GRACE", refreshGraceDefault), "grace window during which a rotated refresh token still converges (P1-5)")
	resetEmail := flag.String("reset-password", "", "set a new random password for this account's email, write it to a 0600 file and exit (stop the server first)")
	resetFile := flag.String("reset-password-file", "", "where -reset-password writes the new password (default <data>/reset-password.txt)")
	healthcheck := flag.Bool("healthcheck", false, "probe the local /api/v1/health and exit 0 (healthy) or 1 (not); for a container HEALTHCHECK (P2-9)")
	// Kept so existing service files keep starting; the server no longer relays traffic.
	relayMB := flag.Int("relay-max-mb", 0, "deprecated, ignored (traffic is never relayed)")
	logFile := flag.String("log-file", envOr("RINCAST_LOG_FILE", ""), "write logs to this file with size-based rotation instead of stderr only (empty keeps default stderr)")
	logMaxMB := flag.Int("log-max-mb", envInt("RINCAST_LOG_MAX_MB", 16), "MiB per log file before rotating (only with -log-file)")
	logKeep := flag.Int("log-keep", envInt("RINCAST_LOG_KEEP", 3), "rotated log backups to keep (only with -log-file; 0 rotates in place)")
	flag.Parse()

	if *healthcheck {
		return healthCheck(*httpAddr)
	}

	// Optional built-in log rotation (RI-06). Default stays stderr so Windows service
	// redirection (install.ps1 *>> service.log) and container log drivers behave as before.
	if *logFile != "" {
		rw, err := newRotateWriter(*logFile, int64(*logMaxMB)<<20, *logKeep)
		if err != nil {
			log.Printf("open log file %s: %v; falling back to stderr", *logFile, err)
		} else {
			log.SetOutput(rw)
			defer func() {
				log.SetOutput(os.Stderr)
				_ = rw.close()
			}()
		}
	}

	if *resetEmail != "" {
		if err := resetPasswordToFile(*dataDir, *resetEmail, *resetFile); err != nil {
			log.Printf("reset password: %v", err)
			return 1
		}
		outFile := *resetFile
		if outFile == "" {
			outFile = filepath.Join(*dataDir, "reset-password.txt")
		}
		// The password itself is never printed here (P2-5); only where to find it.
		fmt.Fprintf(os.Stdout, "New password for %s written to %s (mode 0600). It is not shown here and not logged. Give it to the user, ask them to change it in their account settings, then delete the file.\n", *resetEmail, outFile)
		return 0
	}

	if err := os.MkdirAll(*dataDir, 0o700); err != nil {
		log.Printf("data dir: %v", err)
		return 1
	}

	// P1-2: -trust-proxy alone no longer trusts every X-Forwarded-For. If it is set
	// without an explicit CIDR allowlist, say loudly that only loopback is trusted.
	if *trustProxy && len(trustProxyCIDRs) == 0 {
		log.Printf("WARNING: -trust-proxy / RINCAST_TRUST_PROXY is set but no -trust-proxy-cidr was given; only loopback proxies (127.0.0.0/8, ::1/128) are trusted to set X-Forwarded-For. If your reverse proxy is not on loopback, add its address range with -trust-proxy-cidr so rate limits see real client addresses.")
	}

	// Load the signing key before opening the store, so a key problem can't leave
	// the database handle open on the way out.
	key, err := loadOrCreateKey(filepath.Join(*dataDir, "signing.key"))
	if err != nil {
		log.Printf("signing key: %v", err)
		return 1
	}
	store, err := OpenStore(filepath.Join(*dataDir, "rincast.db"))
	if err != nil {
		log.Printf("open store: %v", err)
		return 1
	}
	defer store.Close()

	hub := NewHub()
	if *relayMB != 0 {
		log.Printf("note: -relay-max-mb is ignored; the server only introduces peers and never relays traffic")
	}
	rv, err := NewRendezvous(*udpAddr, hub)
	if err != nil {
		log.Printf("rendezvous: %v", err)
		return 1
	}
	go rv.Serve()

	rvPort := rv.LocalAddr().Port
	if p, err := strconv.Atoi(os.Getenv("RINCAST_RENDEZVOUS_PORT")); err == nil {
		rvPort = p // externally mapped port, e.g. behind a container NAT
	}
	srv := NewServer(Config{
		PublicURL:       *publicURL,
		RendezvousHost:  *rvHost,
		RendezvousPort:  rvPort,
		AllowSignups:    *allowSignups,
		TrustProxy:      *trustProxy,
		TrustProxyCIDRs: trustProxyCIDRs,
		MaxUsers:        *maxUsers,
		PrivacyURL:      orLegalPage(*privacyURL, "privacy"),
		ImprintURL:      orLegalPage(*imprintURL, "imprint"),
		TermsURL:        orLegalPage(*termsURL, "terms"),
		DownloadURL:     *downloadURL,
		Contact:         *contact,
		AdminToken:      *adminToken,
		RefreshGrace:    *refreshGrace,
	}, store, hub, key)
	log.Printf("trusted proxy CIDRs for X-Forwarded-For: %v", srv.trustedProxies)

	httpServer := &http.Server{
		Addr:              *httpAddr,
		Handler:           srv.Routes(),
		ReadHeaderTimeout: 10 * time.Second,
		ReadTimeout:       30 * time.Second,
		WriteTimeout:      70 * time.Second, // long-poll + margin
		IdleTimeout:       120 * time.Second,
		MaxHeaderBytes:    64 << 10, // P2-11: bound request headers (was the 1 MB default)
	}

	go func() {
		t := time.NewTicker(30 * time.Second)
		defer t.Stop()
		for now := range t.C {
			hub.Sweep(now)
			srv.SweepLimits()
			rv.limiter.Sweep()
		}
	}()
	go func() {
		t := time.NewTicker(6 * time.Hour)
		defer t.Stop()
		for now := range t.C {
			if n, err := store.PurgeExpiredTokens(now); err != nil {
				log.Printf("purge of expired refresh tokens failed: %v", err)
			} else if n > 0 {
				log.Printf("purged %d expired refresh tokens", n)
			}
		}
	}()
	// r33 P3: one purge pass at boot (the periodic ticker only fires after its first
	// interval, so tokens expired while the server was down lingered for hours), and
	// a real error is no longer swallowed.
	if n, err := store.PurgeExpiredTokens(time.Now()); err != nil {
		log.Printf("startup purge of expired refresh tokens failed: %v", err)
	} else if n > 0 {
		log.Printf("purged %d expired refresh tokens at startup", n)
	}

	ln, err := net.Listen("tcp", *httpAddr)
	if err != nil {
		log.Printf("http listen: %v", err)
		return 1
	}
	ln = limitConnections(ln, maxConnections)

	httpErr := make(chan error, 1)
	go func() {
		log.Printf("RinCast server: http %s, udp %s, public %s", *httpAddr, rv.LocalAddr(), *publicURL)
		if err := httpServer.Serve(ln); err != nil && !errors.Is(err, http.ErrServerClosed) {
			httpErr <- err
		}
	}()

	sig := make(chan os.Signal, 1)
	signal.Notify(sig, os.Interrupt, syscall.SIGTERM)
	exitCode := 0
	select {
	case err := <-httpErr:
		// No log.Fatalf here: that would os.Exit and skip the deferred cleanup,
		// making this exit path different from every other one (P2-7).
		log.Printf("http server failed: %v", err)
		exitCode = 1
	case <-sig:
		log.Printf("shutting down")
	}

	// P2-6: wake every parked long-poller before draining, so shutdown doesn't
	// stall for up to a full long-poll deadline and then hard-cut the connections.
	hub.Close()
	shutdownCtx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	if err := httpServer.Shutdown(shutdownCtx); err != nil {
		log.Printf("http shutdown: %v", err)
	}
	_ = rv.Close()
	// store.Close() and cancel() run via defer before run() returns; main() then
	// exits with exitCode.
	return exitCode
}
