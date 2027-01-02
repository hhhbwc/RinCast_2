package main

import (
	"context"
	"crypto/subtle"
	"encoding/json"
	"errors"
	"io"
	"log"
	"net"
	"net/http"
	"net/mail"
	"runtime"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"
	"unicode/utf8"
)

const (
	accessTokenTTL   = time.Hour
	refreshTokenTTL  = 180 * 24 * time.Hour
	deviceCodeTTL    = 10 * time.Minute
	deviceCodePollIv = 3 * time.Second
	maxBodyBytes     = 64 * 1024

	maxPCsPerUser      = 25
	maxHeadsetsPerUser = 25

	// refreshGraceDefault is how long a rotated refresh token stays redeemable
	// for an idempotent retry after its response may have been lost (P1-5).
	refreshGraceDefault = 30 * time.Second

	// heartbeatPersistInterval throttles how often a heartbeat writes LastSeenAt
	// to disk, so the hot path does not fsync under deviceMu on every beat (P1-7).
	heartbeatPersistInterval = 5 * time.Minute

	// maxConcurrentRequests bounds in-flight handlers; beyond it the server sheds
	// load with 503 instead of growing without limit (P2-11). It is set far above
	// any realistic self-hosted deployment (which parks one long-poll per online
	// PC), so published clients never reach it in normal operation.
	maxConcurrentRequests = 8192
)

type Config struct {
	PublicURL      string // e.g. https://rincast.example.com
	RendezvousHost string // host the clients use for the UDP rendezvous
	RendezvousPort int
	AllowSignups   bool
	TrustProxy     bool     // deprecated: kept so existing service files start; see TrustProxyCIDRs
	TrustProxyCIDRs []string // CIDRs of reverse proxies allowed to set X-Forwarded-For (P1-2)
	MaxUsers       int    // 0 means no cap
	PrivacyURL     string // shown on the account site when set
	ImprintURL     string
	TermsURL       string
	DownloadURL    string // where to get the apps
	Contact        string // how to reach the operator, for password resets
	AdminToken     string // when set, /health reports lockout stats to a bearer of it (P1-3)
	RefreshGrace   time.Duration // grace window for idempotent refresh-token retries (P1-5)
}

type Server struct {
	cfg     Config
	store   *Store
	hub     *Hub
	signer  *TokenSigner
	limiter *RateLimiter // sign-in, registration and password checks

	linkLimiter    *RateLimiter // entering a headset code
	pollLimiter    *RateLimiter // headsets polling for approval
	connectLimiter *RateLimiter
	pcLimiter      *RateLimiter
	approveLimiter *RateLimiter // per-account cap on device-code approvals (P1-4)
	configLimiter  *RateLimiter // bounds the unauthenticated /config and /info (P2-11, P2-14)
	loginBackoff   *LoginBackoff

	// trustedProxies are the CIDRs whose peers may set X-Forwarded-For. Always
	// includes loopback; never empty (P1-2).
	trustedProxies []*net.IPNet

	// concurrency sheds load beyond maxConcurrentRequests in-flight handlers (P2-11).
	concurrency chan struct{}

	// graceCache holds the tokenResponse minted for a just-rotated refresh hash for
	// the grace window, so a lost or duplicated refresh returns the SAME token pair
	// and the device converges instead of signing out (P1-5). In-memory only: no
	// plaintext refresh token is ever written to disk. Bounded and swept.
	graceMu    sync.Mutex
	graceCache map[string]*refreshGraceEntry
	graceGen   uint64

	// deviceMu serializes short store+hub critical sections for PC/headset
	// registration, heartbeat, deletion, connect, and long-poll preparation.
	// Lock order is strictly deviceMu -> Hub.mu; never hold across I/O,
	// password hashing, or blocking waits.
	deviceMu sync.Mutex

	// argonSem caps concurrent Argon2id runs (r33 P2-D). argon2id costs ~64 MiB
	// and a full core per hash; unbounded unauthenticated registration bursts are
	// an OOM vector. Sized clamp(GOMAXPROCS, 2, 4); when full the handler sheds
	// with 503 server_busy + Retry-After instead of queueing.
	argonSem chan struct{}

	forwardedWarning sync.Once
}

type ctxKey int

const claimsKey ctxKey = 1

// loopbackCIDRs are trusted to set X-Forwarded-For by default: a reverse proxy on
// the same host (the shipped Apache+systemd deployment) reaches us over loopback,
// and a remote attacker can never appear to come from loopback (P1-2).
var loopbackCIDRs = []string{"127.0.0.0/8", "::1/128"}

func NewServer(cfg Config, store *Store, hub *Hub, signingKey []byte) *Server {
	if cfg.RefreshGrace <= 0 {
		cfg.RefreshGrace = refreshGraceDefault
	}
	argonWorkers := runtime.GOMAXPROCS(0)
	if argonWorkers < 2 {
		argonWorkers = 2
	} else if argonWorkers > 4 {
		argonWorkers = 4
	}
	s := &Server{cfg: cfg, store: store, hub: hub, signer: &TokenSigner{key: signingKey},
		limiter:        NewRateLimiter(20, time.Minute),
		linkLimiter:    NewRateLimiter(20, time.Minute),
		pollLimiter:    NewRateLimiter(120, time.Minute), // 20/min per headset at the normal 3 s interval
		connectLimiter: NewRateLimiter(30, time.Minute),
		pcLimiter:      NewRateLimiter(240, time.Minute), // a device makes about 5/min
		approveLimiter: NewRateLimiter(10, time.Hour),    // per-account cap on approvals (P1-4)
		configLimiter:  NewRateLimiter(1200, time.Minute), // generous: /config is O(1) now (P2-14); this only blunts single-IP hammering, never a NAT booting (P2-11)
		loginBackoff:   NewLoginBackoff(),
		trustedProxies: parseTrustedProxies(cfg.TrustProxyCIDRs),
		concurrency:    make(chan struct{}, maxConcurrentRequests),
		argonSem:       make(chan struct{}, argonWorkers),
		graceCache:     map[string]*refreshGraceEntry{}}
	return s
}

// refreshGraceEntry caches one rotation's response for the grace window (P1-5).
type refreshGraceEntry struct {
	resp          *tokenResponse
	expires       time.Time
	userID        string
	sessionID     string
	deviceID      string
	successorHash string
}

// maxGraceCacheEntries bounds the in-memory grace cache; entries also expire on
// their own and are swept every SweepLimits tick.
const maxGraceCacheEntries = 10000

// graceGet returns the cached response for a rotated token hash if it is still
// inside its grace window, so a retry gets the identical token pair (P1-5).
func (s *Server) graceGet(oldHash string, now time.Time) *tokenResponse {
	s.graceMu.Lock()
	defer s.graceMu.Unlock()
	e := s.graceCache[oldHash]
	if e == nil {
		return nil
	}
	if !now.Before(e.expires) {
		delete(s.graceCache, oldHash)
		return nil
	}
	return e.resp
}

// graceGeneration snapshots the eviction counter so an in-flight refresh
// cannot re-insert a stale entry after a concurrent revocation (SEC-1).
func (s *Server) graceGeneration() uint64 {
	s.graceMu.Lock()
	defer s.graceMu.Unlock()
	return s.graceGen
}

// gracePut caches a rotation's response for the grace window (P1-5).
// If graceGen moved since the caller sampled it before RotateRefreshToken, a
// concurrent logout/revocation ran and the entry must not be re-inserted (SEC-1).
func (s *Server) gracePut(oldHash, successorHash string, tok *RefreshToken, resp *tokenResponse, expires time.Time, gen uint64) {
	s.graceMu.Lock()
	defer s.graceMu.Unlock()
	if s.graceGen != gen {
		return
	}
	if s.graceCache == nil {
		s.graceCache = map[string]*refreshGraceEntry{}
	}
	if len(s.graceCache) >= maxGraceCacheEntries {
		now := time.Now()
		for k, e := range s.graceCache {
			if !now.Before(e.expires) {
				delete(s.graceCache, k)
			}
		}
		if len(s.graceCache) >= maxGraceCacheEntries {
			// r33 P2-C: partial eviction instead of a wholesale reset — dropping the
			// whole table would sign out every device mid-grace during a refresh
			// storm. Remove the entries closest to expiry until back under the cap.
			byExpiry := make([]string, 0, len(s.graceCache))
			for k := range s.graceCache {
				byExpiry = append(byExpiry, k)
			}
			sort.Slice(byExpiry, func(i, j int) bool {
				return s.graceCache[byExpiry[i]].expires.Before(s.graceCache[byExpiry[j]].expires)
			})
			target := len(s.graceCache) - maxGraceCacheEntries + 1
			if target < 1 {
				target = 1
			}
			for _, k := range byExpiry[:target] {
				delete(s.graceCache, k)
			}
		}
	}
	s.graceCache[oldHash] = &refreshGraceEntry{
		resp:          resp,
		expires:       expires,
		userID:        tok.UserID,
		sessionID:     tok.SessionID,
		deviceID:      tok.DeviceID,
		successorHash: successorHash,
	}
}

// graceEvictSession drops grace-cache entries for a logged-out token or its session family (SEC-1).
func (s *Server) graceEvictSession(userID, sessionID, tokenHash string) {
	s.graceMu.Lock()
	defer s.graceMu.Unlock()
	s.graceGen++
	for k, e := range s.graceCache {
		if k == tokenHash || (tokenHash != "" && e.successorHash == tokenHash) ||
			(sessionID != "" && e.userID == userID && e.sessionID == sessionID) {
			delete(s.graceCache, k)
		}
	}
}

// graceEvictRevoked drops grace-cache entries bound to tokens revoked during a
// reuse-after-grace theft revocation or a logout (P2-1, r33 P2-B). Entries are
// evicted when their key or successorHash matches any revoked hash (or the
// logged-out token itself), or when they belong to one of the revoked session
// families of the same user. Set lookups keep this O(G + H), not O(G × H).
// graceGen is bumped only when something was actually revoked or evicted (r33
// P2-B): a no-op logout must not invalidate every in-flight gracePut.
func (s *Server) graceEvictRevoked(userID string, sessionIDs, revokedHashes []string, tokenHash string) {
	s.graceMu.Lock()
	defer s.graceMu.Unlock()
	hashSet := make(map[string]struct{}, len(revokedHashes)+1)
	for _, h := range revokedHashes {
		if h != "" {
			hashSet[h] = struct{}{}
		}
	}
	if tokenHash != "" {
		hashSet[tokenHash] = struct{}{}
	}
	sessionSet := make(map[string]struct{}, len(sessionIDs))
	for _, sid := range sessionIDs {
		if sid != "" {
			sessionSet[sid] = struct{}{}
		}
	}
	if len(hashSet) == 0 && len(sessionSet) == 0 {
		return
	}
	evicted := false
	for k, e := range s.graceCache {
		_, hit := hashSet[k]
		if !hit && e.successorHash != "" {
			_, hit = hashSet[e.successorHash]
		}
		if !hit && e.sessionID != "" && e.userID == userID {
			_, hit = sessionSet[e.sessionID]
		}
		if hit {
			delete(s.graceCache, k)
			evicted = true
		}
	}
	if evicted || len(revokedHashes) > 0 {
		s.graceGen++
	}
}

// graceEvictUser drops grace-cache entries for a user (optionally keeping one session) (SEC-1).
func (s *Server) graceEvictUser(userID, keepSessionID string) {
	s.graceMu.Lock()
	defer s.graceMu.Unlock()
	s.graceGen++
	for k, e := range s.graceCache {
		if e.userID == userID && (keepSessionID == "" || e.sessionID != keepSessionID) {
			delete(s.graceCache, k)
		}
	}
}

// graceEvictDevice drops grace-cache entries bound to a deleted PC or headset (SEC-1).
func (s *Server) graceEvictDevice(userID, deviceID string) {
	s.graceMu.Lock()
	defer s.graceMu.Unlock()
	s.graceGen++
	for k, e := range s.graceCache {
		if e.userID == userID && e.deviceID == deviceID {
			delete(s.graceCache, k)
		}
	}
}

// sweepGrace drops expired grace-cache entries. Called from SweepLimits.
func (s *Server) sweepGrace() {
	s.graceMu.Lock()
	defer s.graceMu.Unlock()
	now := time.Now()
	for k, e := range s.graceCache {
		if !now.Before(e.expires) {
			delete(s.graceCache, k)
		}
	}
}

// parseTrustedProxies turns the configured CIDRs into networks, always including
// loopback and dropping anything unparseable. The result is never empty, so a
// single boolean can no longer make the server trust a forged X-Forwarded-For
// from the whole internet (P1-2).
func parseTrustedProxies(cidrs []string) []*net.IPNet {
	nets := make([]*net.IPNet, 0, len(cidrs)+len(loopbackCIDRs))
	add := func(s string) {
		_, n, err := net.ParseCIDR(strings.TrimSpace(s))
		if err == nil && n != nil {
			nets = append(nets, n)
		}
	}
	for _, c := range loopbackCIDRs {
		add(c)
	}
	for _, c := range cidrs {
		for _, part := range strings.Split(c, ",") {
			if strings.TrimSpace(part) != "" {
				add(part)
			}
		}
	}
	return nets
}

// peerIsTrustedProxy reports whether the direct TCP peer is a reverse proxy we
// trust to set X-Forwarded-For (P1-2).
func (s *Server) peerIsTrustedProxy(remoteAddr string) bool {
	host, _, err := net.SplitHostPort(remoteAddr)
	if err != nil {
		host = remoteAddr
	}
	ip := net.ParseIP(host)
	if ip == nil {
		return false
	}
	for _, n := range s.trustedProxies {
		if n.Contains(ip) {
			return true
		}
	}
	return false
}

// SweepLimits forgets rate limit state that has gone idle. Call periodically.
func (s *Server) SweepLimits() {
	for _, l := range []*RateLimiter{s.limiter, s.linkLimiter, s.pollLimiter, s.connectLimiter, s.pcLimiter, s.approveLimiter, s.configLimiter} {
		l.Sweep()
	}
	s.loginBackoff.Sweep()
	s.sweepGrace()
}

func (s *Server) Routes() http.Handler {
	mux := http.NewServeMux()
	mux.HandleFunc("GET /api/v1/health", s.handleHealth)
	// /config and /info are cheap for the server but were entirely unbounded; put
	// them on a generous limiter so an operator-set -max-users (which makes
	// signupsOpen read the account count) can't be walked without limit (P2-11, P2-14).
	mux.HandleFunc("GET /api/v1/config", s.limitedBy(s.configLimiter, s.handleConfig))
	mux.HandleFunc("GET /api/v1/info", s.limitedBy(s.configLimiter, s.handleInfo))
	mux.HandleFunc("POST /api/v1/auth/register", s.limited(s.handleRegister))
	mux.HandleFunc("POST /api/v1/auth/login", s.limited(s.handleLogin))
	mux.HandleFunc("POST /api/v1/auth/refresh", s.limited(s.handleRefresh))
	mux.HandleFunc("POST /api/v1/auth/logout", s.limited(s.handleLogout))
	mux.HandleFunc("GET /api/v1/me", s.authed(s.handleMe))
	mux.HandleFunc("PATCH /api/v1/me", s.limited(s.authed(s.requireKinds(s.handleUpdateMe, "web"))))
	mux.HandleFunc("DELETE /api/v1/me", s.limited(s.authed(s.requireKinds(s.handleDeleteMe, "web"))))
	mux.HandleFunc("GET /api/v1/me/export", s.limited(s.authed(s.requireKinds(s.handleExportMe, "web"))))

	mux.HandleFunc("POST /api/v1/device/code", s.limited(s.handleDeviceCode))
	mux.HandleFunc("POST /api/v1/device/token", s.limitedBy(s.pollLimiter, s.handleDeviceToken))
	// device/lookup and device/approve intentionally allow both "web" and "pc"
	// tokens: a signed-in PC streamer may link a headset to its own account. That
	// means a compromised PC credential can link a headset (see the P1-4 chain), so
	// every approval is logged with the token kind that made it (P2-12) and capped
	// per account by approveLimiter (P1-4).
	mux.HandleFunc("GET /api/v1/device/lookup", s.limitedBy(s.linkLimiter, s.authed(s.requireKinds(s.handleDeviceLookup, "web", "pc"))))
	mux.HandleFunc("POST /api/v1/device/approve", s.limitedBy(s.linkLimiter, s.authed(s.requireKinds(s.handleDeviceApprove, "web", "pc"))))

	mux.HandleFunc("GET /api/v1/pcs", s.limitedBy(s.pcLimiter, s.authed(s.handleListPCs)))
	mux.HandleFunc("POST /api/v1/pcs", s.limitedBy(s.pcLimiter, s.authed(s.requireKinds(s.handleRegisterPC, "pc", "web"))))
	mux.HandleFunc("DELETE /api/v1/pcs/{id}", s.limitedBy(s.pcLimiter, s.authed(s.requireKinds(s.handleDeletePC, "web"))))
	mux.HandleFunc("POST /api/v1/pcs/{id}/heartbeat", s.limitedBy(s.pcLimiter, s.authed(s.requireKinds(s.handleHeartbeat, "pc", "web"))))
	mux.HandleFunc("GET /api/v1/pcs/{id}/events", s.limitedBy(s.pcLimiter, s.authed(s.requireKinds(s.handleEvents, "pc", "web"))))

	mux.HandleFunc("GET /api/v1/headsets", s.limitedBy(s.pcLimiter, s.authed(s.handleListHeadsets)))
	mux.HandleFunc("DELETE /api/v1/headsets/{id}", s.limitedBy(s.pcLimiter, s.authed(s.requireKinds(s.handleDeleteHeadset, "web"))))

	mux.HandleFunc("POST /api/v1/connect", s.limitedBy(s.connectLimiter, s.authed(s.requireKinds(s.handleConnect, "headset", "web"))))

	mux.Handle("/", webHandler())
	return s.limitConcurrency(s.securityHeaders(mux))
}

// limitConcurrency sheds load with 503 once maxConcurrentRequests handlers are
// in flight, so a flood (including parked long-polls) cannot grow the process
// without bound (P2-11). The cap is far above anything a healthy deployment
// reaches, so normal clients never see it.
func (s *Server) limitConcurrency(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		select {
		case s.concurrency <- struct{}{}:
			defer func() { <-s.concurrency }()
			next.ServeHTTP(w, r)
		default:
			w.Header().Set("Retry-After", "5")
			writeErr(w, 503, "server_busy", "The server is busy, please try again shortly")
		}
	})
}

// handleHealth is unauthenticated and always answers the same minimal shape the
// shipped clients and monitors expect. Only a holder of the operator's admin
// token additionally sees how many accounts are under a distributed-attack lock,
// which is a count and never an address or email (P1-3).
func (s *Server) handleHealth(w http.ResponseWriter, r *http.Request) {
	out := map[string]any{"ok": true, "time": time.Now().UTC()}
	if s.cfg.AdminToken != "" {
		auth := r.Header.Get("Authorization")
		// r33 P3: CutPrefix makes "no Bearer scheme" explicit instead of a silent TrimPrefix.
		if token, ok := strings.CutPrefix(auth, "Bearer "); ok &&
			subtle.ConstantTimeCompare([]byte(token), []byte(s.cfg.AdminToken)) == 1 {
			out["lockedEmails"] = s.loginBackoff.LockedEmails()
		}
	}
	writeJSON(w, 200, out)
}

// --- middleware & helpers ---------------------------------------------------

// siteCSP suits server/web: same-origin scripts, styles, images and fetches, and
// nothing inline. Exports download through a blob: link, which CSP doesn't restrict.
const siteCSP = "default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self'; font-src 'self'; connect-src 'self'; " +
	"base-uri 'none'; form-action 'self'; frame-ancestors 'none'"

func (s *Server) securityHeaders(next http.Handler) http.Handler {
	https := strings.HasPrefix(strings.ToLower(s.cfg.PublicURL), "https://")
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.Header.Get("X-Forwarded-For") != "" && !s.peerIsTrustedProxy(r.RemoteAddr) {
			s.forwardedWarning.Do(func() {
				log.Printf("warning: a request carried X-Forwarded-For but its peer is not a trusted proxy, so the header was ignored and rate limits key on the peer address. If a reverse proxy you control sits in front of this server, allow its address range with -trust-proxy-cidr.")
			})
		}
		h := w.Header()
		if https {
			h.Set("Strict-Transport-Security", "max-age=31536000")
		}
		h.Set("X-Content-Type-Options", "nosniff")
		h.Set("X-Frame-Options", "DENY")
		h.Set("Referrer-Policy", "same-origin")
		if !strings.HasPrefix(r.URL.Path, "/api/") {
			h.Set("Content-Security-Policy", siteCSP)
		}
		next.ServeHTTP(w, r)
	})
}

type apiError struct {
	Error   string `json:"error"`
	Message string `json:"message,omitempty"`
}

func writeJSON(w http.ResponseWriter, status int, v any) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.Header().Set("Cache-Control", "no-store")
	w.WriteHeader(status)
	_ = json.NewEncoder(w).Encode(v)
}

func writeErr(w http.ResponseWriter, status int, code, message string) {
	writeJSON(w, status, apiError{Error: code, Message: message})
}

func readJSON(w http.ResponseWriter, r *http.Request, v any) bool {
	if r.Body == nil {
		writeErr(w, 400, "bad_request", "Malformed JSON body")
		return false
	}
	// The 64 KB body cap is applied before decoding. Nesting depth is bounded by
	// encoding/json's own 10 000-level cap, and every decode target here is a
	// concrete struct with no any/map[string]any field, so a hostile body cannot
	// build an unbounded structure (P2-22a) — a stdlib guarantee worth keeping in
	// mind if a future target ever adds an open-ended field.
	r.Body = http.MaxBytesReader(w, r.Body, maxBodyBytes)
	dec := json.NewDecoder(r.Body)
	if err := dec.Decode(v); err != nil {
		var maxErr *http.MaxBytesError
		if errors.As(err, &maxErr) {
			writeErr(w, http.StatusRequestEntityTooLarge, "payload_too_large", "Request body is too large")
			return false
		}
		writeErr(w, 400, "bad_request", "Malformed JSON body")
		return false
	}
	if err := dec.Decode(&struct{}{}); err != io.EOF {
		var maxErr *http.MaxBytesError
		if errors.As(err, &maxErr) {
			writeErr(w, http.StatusRequestEntityTooLarge, "payload_too_large", "Request body is too large")
			return false
		}
		writeErr(w, 400, "bad_request", "Malformed JSON body")
		return false
	}
	return true
}

func (s *Server) clientIP(r *http.Request) string {
	if s.peerIsTrustedProxy(r.RemoteAddr) {
		// The proxy in front of us appends the address it saw; earlier entries come
		// from the client and can be forged, so only the last one is trustworthy.
		if fwd := r.Header.Values("X-Forwarded-For"); len(fwd) > 0 {
			for i := len(fwd) - 1; i >= 0; i-- {
				parts := strings.Split(fwd[i], ",")
				for j := len(parts) - 1; j >= 0; j-- {
					last := strings.TrimSpace(parts[j])
					if last == "" {
						continue
					}
					if ip := net.ParseIP(last); ip != nil {
						return ip.String()
					}
					// Stop at the first non-empty entry even if malformed so we never
					// fall back to an earlier client-forged entry.
					i = -1
					break
				}
			}
		}
	}
	host, _, err := net.SplitHostPort(r.RemoteAddr)
	if err != nil {
		return r.RemoteAddr
	}
	if ip := net.ParseIP(host); ip != nil {
		return ip.String()
	}
	return host
}

func (s *Server) limited(h http.HandlerFunc) http.HandlerFunc { return s.limitedBy(s.limiter, h) }

func (s *Server) limitedBy(l *RateLimiter, h http.HandlerFunc) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		if !l.Allow(limitKey(s.clientIP(r))) {
			w.Header().Set("Retry-After", "30")
			writeErr(w, 429, "rate_limited", "Too many requests, slow down")
			return
		}
		h(w, r)
	}
}

func (s *Server) authed(h http.HandlerFunc) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		auth := r.Header.Get("Authorization")
		if !strings.HasPrefix(auth, "Bearer ") {
			writeErr(w, 401, "unauthorized", "Missing bearer token")
			return
		}
		claims, err := s.signer.Verify(strings.TrimPrefix(auth, "Bearer "), time.Now())
		if err != nil {
			writeErr(w, 401, "unauthorized", err.Error())
			return
		}
		// Access tokens are stateless, so check they haven't outlived the account
		// or a password change. Clients answer this 401 by refreshing.
		u, err := s.store.UserByID(claims.Subject)
		if errors.Is(err, errNotFound) || (err == nil && (claims.IssuedAt < u.TokensValidAfter || claims.TokenVersion != u.TokenVersion)) {
			writeErr(w, 401, "unauthorized", "Session expired, please sign in again")
			return
		}
		if err != nil {
			writeErr(w, 500, "internal", "Could not check your session")
			return
		}
		if claims.DeviceID != "" {
			switch claims.DeviceKind {
			case "pc":
				pc, err := s.store.PCByID(claims.DeviceID)
				if errors.Is(err, errNotFound) || (err == nil && pc.UserID != claims.Subject) {
					writeErr(w, 401, "unauthorized", "Device unlinked, please sign in again")
					return
				}
				if err != nil {
					writeErr(w, 500, "internal", "Could not verify device")
					return
				}
			case "headset":
				hs, err := s.store.HeadsetByID(claims.DeviceID)
				if errors.Is(err, errNotFound) || (err == nil && hs.UserID != claims.Subject) {
					writeErr(w, 401, "unauthorized", "Device unlinked, please sign in again")
					return
				}
				if err != nil {
					writeErr(w, 500, "internal", "Could not verify device")
					return
				}
			}
		}
		h(w, r.WithContext(context.WithValue(r.Context(), claimsKey, claims)))
	}
}

func claimsFrom(r *http.Request) *Claims { return r.Context().Value(claimsKey).(*Claims) }

func (s *Server) requireKinds(h http.HandlerFunc, allowed ...string) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		kind := claimsFrom(r).DeviceKind
		for _, a := range allowed {
			if kind != "" && kind == a {
				h(w, r)
				return
			}
		}
		writeErr(w, 403, "forbidden_scope", "This device token is not permitted for this action")
	}
}

type tokenResponse struct {
	AccessToken  string         `json:"accessToken"`
	RefreshToken string         `json:"refreshToken"`
	ExpiresIn    int            `json:"expiresIn"`
	User         map[string]any `json:"user"`
}

func (s *Server) issueTokens(u *User, kind, deviceID, deviceName string) (*tokenResponse, error) {
	return s.issueSession(u, randomID(), kind, deviceID, deviceName)
}

func (s *Server) issueSession(u *User, sessionID, kind, deviceID, deviceName string) (*tokenResponse, error) {
	now := time.Now()
	refresh := randomToken(32)
	err := s.store.PutRefreshToken(sha256Hex(refresh), &RefreshToken{
		UserID: u.ID, SessionID: sessionID, DeviceKind: kind, DeviceID: deviceID, DeviceName: deviceName,
		CreatedAt: now, ExpiresAt: now.Add(refreshTokenTTL), LastUsedAt: now,
	})
	if err != nil {
		return nil, err
	}
	access := s.signer.Sign(Claims{Subject: u.ID, DeviceKind: kind, DeviceID: deviceID, SessionID: sessionID,
		TokenVersion: u.TokenVersion, IssuedAt: now.Unix(), ExpiresAt: now.Add(accessTokenTTL).Unix()})
	return &tokenResponse{AccessToken: access, RefreshToken: refresh, ExpiresIn: int(accessTokenTTL.Seconds()), User: u.Public()}, nil
}

func validDeviceKind(kind string) string {
	switch kind {
	case "pc", "headset", "web":
		return kind
	}
	return "web"
}

// normalizeDeviceID is the single length/trim measure for client-supplied device
// identifiers (r33 P3): every entry point clips to 64 runes after trimming.
func normalizeDeviceID(raw string) string {
	return strings.TrimSpace(clip(raw, 64))
}

// deviceIDCharsOK rejects client device ids outside a conservative charset (r33 P3):
// ids become bbolt keys and appear in logs, so no control characters, quotes,
// separators or non-ASCII surprises. Empty is allowed (means "no device").
func deviceIDCharsOK(id string) bool {
	for _, c := range id {
		switch {
		case c >= 'a' && c <= 'z', c >= 'A' && c <= 'Z', c >= '0' && c <= '9',
			c == '-', c == '_', c == '.', c == ':':
		default:
			return false
		}
	}
	return true
}

// acquireArgonSlot takes one of the bounded Argon2id worker slots (r33 P2-D).
// It never queues: when full the caller sheds with 503 server_busy + Retry-After,
// because each hash costs ~64 MiB and a full core and registration is unauthenticated.
func (s *Server) acquireArgonSlot(w http.ResponseWriter) bool {
	select {
	case s.argonSem <- struct{}{}:
		return true
	default:
		w.Header().Set("Retry-After", "5")
		writeErr(w, 503, "server_busy", "The server is busy verifying passwords, please try again in a few seconds")
		return false
	}
}

func (s *Server) releaseArgon() { <-s.argonSem }

// clip trims to n runes. Note it counts runes, not bytes, so an n-rune value can
// occupy up to 4n bytes of UTF-8; combined with the 64 KB body cap the stored size
// stays bounded, but the byte cost of a "64-character" name can be ~256 bytes
// (P2-22b).
func clip(s string, n int) string {
	s = strings.TrimSpace(s)
	if utf8.RuneCountInString(s) <= n {
		return s
	}
	return string([]rune(s)[:n])
}

// --- handlers: auth ------------------------------------------------------------

func (s *Server) serverInfo() map[string]any {
	return map[string]any{
		"publicUrl":     s.cfg.PublicURL,
		"linkUrl":       strings.TrimRight(s.cfg.PublicURL, "/") + "/link",
		"rendezvous":    map[string]any{"host": s.cfg.RendezvousHost, "port": s.cfg.RendezvousPort},
		"allowSignups":  s.signupsOpen(),
		"minAppVersion": "1.0.0",
	}
}

func (s *Server) signupsOpen() bool {
	if !s.cfg.AllowSignups {
		return false
	}
	if s.cfg.MaxUsers > 0 {
		if n, err := s.store.UserCount(); err == nil && n >= s.cfg.MaxUsers {
			return false
		}
	}
	return true
}

func (s *Server) handleConfig(w http.ResponseWriter, r *http.Request) {
	writeJSON(w, 200, s.serverInfo())
}

func (s *Server) handleInfo(w http.ResponseWriter, r *http.Request) {
	info := s.serverInfo()
	if s.cfg.PrivacyURL != "" {
		info["privacyUrl"] = s.cfg.PrivacyURL
	}
	if s.cfg.ImprintURL != "" {
		info["imprintUrl"] = s.cfg.ImprintURL
	}
	if s.cfg.TermsURL != "" {
		info["termsUrl"] = s.cfg.TermsURL
	}
	if s.cfg.DownloadURL != "" {
		info["downloadUrl"] = s.cfg.DownloadURL
	}
	if s.cfg.Contact != "" {
		info["contact"] = s.cfg.Contact
	}
	writeJSON(w, 200, info)
}

// validEmail requires a bare address: mail.ParseAddress alone also accepts
// "Name <a@b>", which would then be stored as the account's email. Expects a
// normalized email. The domain must contain a dot, so a domain-less "a@b" (which
// mail.ParseAddress accepts) is rejected; the server lowercases the whole address
// and does no IDNA, so non-ASCII is documented as unsupported rather than silently
// mangled (P2-13).
func validEmail(email string) bool {
	if len(email) > 254 {
		return false
	}
	addr, err := mail.ParseAddress(email)
	if err != nil || addr.Name != "" || addr.Address != email {
		return false
	}
	at := strings.LastIndex(email, "@")
	if at < 0 || !strings.Contains(email[at+1:], ".") {
		return false
	}
	return true
}

func validPassword(password string) bool { return len(password) >= 8 && len(password) <= 256 }

const weakPasswordMessage = "Password must be between 8 and 256 characters"

// checkPassword verifies the signed-in user's password for a sensitive change
// and writes the error if it fails. A stolen access token shouldn't allow more
// guesses than the login form does, so failures count toward the same back-off.
// The back-off is keyed on (email, source) so one address only ever locks itself
// out (P1-3).
func (s *Server) checkPassword(w http.ResponseWriter, r *http.Request, u *User, password string) bool {
	source := s.clientIP(r)
	if s.refuseLogin(w, u.Email, source) {
		return false
	}
	if !VerifyPassword(u.PasswordHash, password) {
		s.loginBackoff.Fail(u.Email, source)
		// 403, not 401: clients take a 401 to mean the session expired.
		writeErr(w, 403, "invalid_credentials", "That password is incorrect")
		return false
	}
	s.loginBackoff.Reset(u.Email, source)
	return true
}

// refuseLogin writes a 429 if this email is backing off from this source.
func (s *Server) refuseLogin(w http.ResponseWriter, email, source string) bool {
	wait := s.loginBackoff.Wait(email, source)
	if wait <= 0 {
		return false
	}
	w.Header().Set("Retry-After", strconv.Itoa(int(wait.Seconds())+1))
	writeErr(w, 429, "rate_limited", "Too many failed sign-in attempts. Wait a few minutes and try again.")
	return true
}

type credentials struct {
	Email      string `json:"email"`
	Password   string `json:"password"`
	Name       string `json:"name"`
	DeviceKind string `json:"deviceKind"`
	DeviceID   string `json:"deviceId"`
	DeviceName string `json:"deviceName"`
}

func (s *Server) handleRegister(w http.ResponseWriter, r *http.Request) {
	if !s.cfg.AllowSignups {
		writeErr(w, 403, "signups_disabled", "Registration is disabled on this server")
		return
	}
	var c credentials
	if !readJSON(w, r, &c) {
		return
	}
	email := normalizeEmail(c.Email)
	if !validEmail(email) {
		writeErr(w, 400, "invalid_email", "Please enter a valid email address")
		return
	}
	if !validPassword(c.Password) {
		writeErr(w, 400, "weak_password", weakPasswordMessage)
		return
	}
	name := clip(c.Name, 64)
	if name == "" {
		name = clip(strings.Split(email, "@")[0], 64)
	}
	// r33 P2-D: every cheap rejection runs BEFORE any Argon2id work, and the hash
	// itself is bounded by the argonSem slots. A duplicate email or a full server
	// must not burn a core × 64 MiB per attacker request.
	deviceKind := validDeviceKind(c.DeviceKind)
	deviceID := normalizeDeviceID(c.DeviceID)
	if !deviceIDCharsOK(deviceID) {
		writeErr(w, 400, "invalid_device_id", "Device identifier must use letters, digits, '-', '_', '.' or ':' only")
		return
	}
	deviceName := clip(c.DeviceName, 64)
	if _, err := s.store.UserByEmail(email); err == nil {
		writeErr(w, 409, "email_taken", "An account with this email already exists")
		return
	} else if !errors.Is(err, errNotFound) {
		writeErr(w, 500, "internal", "Could not check the account")
		return
	}
	if !s.signupsOpen() {
		writeErr(w, 403, "signups_full", "This server isn't accepting new accounts right now")
		return
	}
	if deviceKind == "pc" && deviceID != "" {
		if _, err := s.store.PCByID(deviceID); err == nil {
			writeErr(w, 409, "pc_claimed", "This PC is linked to another account")
			return
		} else if !errors.Is(err, errNotFound) {
			writeErr(w, 500, "internal", "Could not verify PC")
			return
		}
	}
	if !s.acquireArgonSlot(w) {
		return
	}
	defer s.releaseArgon()
	hash, err := HashPassword(c.Password)
	if err != nil {
		writeErr(w, 500, "internal", "Could not hash password")
		return
	}
	u := &User{ID: randomID(), Email: email, Name: name, PasswordHash: hash, CreatedAt: time.Now().UTC()}
	if err := s.store.CreateUser(u, s.cfg.MaxUsers); err != nil {
		if errors.Is(err, errExists) {
			writeErr(w, 409, "email_taken", "An account with this email already exists")
			return
		}
		if errors.Is(err, errLimit) {
			writeErr(w, 403, "signups_full", "This server isn't accepting new accounts right now")
			return
		}
		writeErr(w, 500, "internal", "Could not create account")
		return
	}
	ok, claimedID := s.ensurePCForAuth(w, u, deviceKind, deviceID, deviceName)
	if !ok {
		// ensurePCForAuth already wrote the error. The account was committed before
		// this point, and the pre-check above runs outside deviceMu, so a concurrent
		// registration of the same device id loses here (TOCTOU). Roll the just-created
		// account back or it becomes a permanent orphan: it consumes a -max-users slot
		// forever and blocks the email from ever registering again (P1-1). Nothing else
		// can reference u.ID yet, so DeleteUser is safe.
		if _, derr := s.store.DeleteUser(u); derr != nil {
			log.Printf("register: could not roll back orphan account %s: %v", u.ID, derr)
		}
		return
	}
	resp, err := s.issueTokens(u, deviceKind, claimedID, deviceName)
	if err != nil {
		// Same reasoning: don't leave an account that could not get its first token.
		if _, derr := s.store.DeleteUser(u); derr != nil {
			log.Printf("register: could not roll back account %s after token failure: %v", u.ID, derr)
		}
		writeErr(w, 500, "internal", "Could not issue tokens")
		return
	}
	log.Printf("account created: %s", u.ID)
	writeJSON(w, 201, resp)
}

func (s *Server) ensurePCForAuth(w http.ResponseWriter, u *User, deviceKind, rawDeviceID, deviceName string) (bool, string) {
	deviceID := normalizeDeviceID(rawDeviceID)
	if deviceKind != "pc" || deviceID == "" {
		return true, deviceID
	}
	s.deviceMu.Lock()
	existing, err := s.store.PCByID(deviceID)
	if err == nil {
		s.deviceMu.Unlock()
		if existing.UserID != u.ID {
			writeErr(w, 409, "pc_claimed", "This PC is linked to another account")
			return false, ""
		}
		return true, deviceID
	}
	if !errors.Is(err, errNotFound) {
		s.deviceMu.Unlock()
		writeErr(w, 500, "internal", "Could not verify PC")
		return false, ""
	}
	now := time.Now().UTC()
	pc := &PC{ID: deviceID, UserID: u.ID, Name: deviceName, CreatedAt: now, LastSeenAt: now}
	err = s.store.RegisterPC(pc, maxPCsPerUser)
	s.deviceMu.Unlock()
	if err != nil {
		if errors.Is(err, errExists) {
			writeErr(w, 409, "pc_claimed", "This PC is linked to another account")
			return false, ""
		}
		if errors.Is(err, errLimit) {
			writeErr(w, 409, "too_many_pcs", "You've linked the most PCs this server allows. Remove one first.")
			return false, ""
		}
		if errors.Is(err, errNotFound) {
			writeErr(w, 401, "unauthorized", "Session expired, please sign in again")
			return false, ""
		}
		writeErr(w, 500, "internal", "Could not register PC")
		return false, ""
	}
	return true, deviceID
}

func (s *Server) handleLogin(w http.ResponseWriter, r *http.Request) {
	var c credentials
	if !readJSON(w, r, &c) {
		return
	}
	email := normalizeEmail(c.Email)
	source := s.clientIP(r)
	if s.refuseLogin(w, email, source) {
		return
	}
	u, err := s.store.UserByEmail(email)
	if err != nil && !errors.Is(err, errNotFound) {
		writeErr(w, 500, "internal", "Could not sign in")
		return
	}
	if err != nil || !VerifyPassword(u.PasswordHash, c.Password) {
		s.loginBackoff.Fail(email, source)
		if err != nil {
			// Burn comparable CPU so timing doesn't reveal which emails exist.
			VerifyPassword("argon2id$2$65536$2$AAAAAAAAAAAAAAAAAAAAAA$AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", c.Password)
		}
		writeErr(w, 401, "invalid_credentials", "Email or password is incorrect")
		return
	}
	s.loginBackoff.Reset(email, source)
	deviceKind := validDeviceKind(c.DeviceKind)
	deviceName := clip(c.DeviceName, 64)
	ok, deviceID := s.ensurePCForAuth(w, u, deviceKind, c.DeviceID, deviceName)
	if !ok {
		return
	}
	resp, err := s.issueTokens(u, deviceKind, deviceID, deviceName)
	if err != nil {
		writeErr(w, 500, "internal", "Could not issue tokens")
		return
	}
	writeJSON(w, 200, resp)
}

func (s *Server) handleRefresh(w http.ResponseWriter, r *http.Request) {
	var body struct {
		RefreshToken string `json:"refreshToken"`
	}
	if !readJSON(w, r, &body) {
		return
	}
	if body.RefreshToken == "" {
		writeErr(w, 401, "invalid_refresh_token", "Session expired, please sign in again")
		return
	}
	now := time.Now()
	oldHash := sha256Hex(body.RefreshToken)
	// Idempotent retry inside the grace window: hand back the exact token pair we
	// minted the first time, so a lost response or a duplicate in-flight refresh
	// converges instead of permanently signing the device out (P1-5). The cache is
	// in-memory only; no plaintext refresh token is written to disk.
	if resp := s.graceGet(oldHash, now); resp != nil {
		writeJSON(w, 200, resp)
		return
	}
	newRefresh := randomToken(32)
	newHash := sha256Hex(newRefresh)
	gen := s.graceGeneration()
	u, newTok, reusedUserID, reusedSessionIDs, revokedHashes, graceExpires, err := s.store.rotateRefreshToken(oldHash, newHash, now, refreshTokenTTL, s.cfg.RefreshGrace)
	if err != nil {
		switch {
		case errors.Is(err, errTokenReused):
			// The store already revoked the session family (or the whole legacy
			// successor chain) and logged the event; evict matching grace-cache entries.
			s.graceEvictRevoked(reusedUserID, reusedSessionIDs, revokedHashes, "")
			writeErr(w, 401, "invalid_refresh_token", "Session expired, please sign in again")
		case errors.Is(err, errNotFound):
			writeErr(w, 401, "invalid_refresh_token", "Session expired, please sign in again")
		default:
			// A genuine store failure must not be reported as an expired session, or
			// the client wipes a perfectly good credential and signs itself out (P1-5).
			log.Printf("refresh: store error: %v", err)
			writeErr(w, 500, "internal", "Could not refresh the session")
		}
		return
	}
	access := s.signer.Sign(Claims{Subject: u.ID, DeviceKind: newTok.DeviceKind, DeviceID: newTok.DeviceID,
		SessionID: newTok.SessionID, TokenVersion: u.TokenVersion,
		IssuedAt: now.Unix(), ExpiresAt: now.Add(accessTokenTTL).Unix()})
	resp := &tokenResponse{AccessToken: access, RefreshToken: newRefresh,
		ExpiresIn: int(accessTokenTTL.Seconds()), User: u.Public()}
	// r33 P2-C: cache the pair only until the ORIGINAL grace deadline anchored to
	// the first rotation's ConsumedAt, so repeated replays can never stretch the
	// window; the store keeps ConsumedAt from the first rotation.
	if graceExpires.IsZero() {
		graceExpires = now.Add(s.cfg.RefreshGrace)
	}
	s.gracePut(oldHash, newHash, newTok, resp, graceExpires, gen)
	writeJSON(w, 200, resp)
}

func (s *Server) handleLogout(w http.ResponseWriter, r *http.Request) {
	var body struct {
		RefreshToken string `json:"refreshToken"`
	}
	if !readJSON(w, r, &body) {
		return
	}
	if body.RefreshToken != "" {
		tokHash := sha256Hex(body.RefreshToken)
		userID, sessionIDs, revokedHashes, err := s.store.RevokeRefreshTokenFamily(tokHash)
		if err != nil {
			// A failed revocation must not be reported as success: the client would
			// discard its local copy and believe the server did too, leaving a live
			// 180-day token in the bucket (P2-10).
			log.Printf("logout: could not revoke refresh token: %v", err)
			writeErr(w, 500, "internal", "Could not sign out")
			return
		}
		// r33 P2-B: one eviction path for both branches of the family revoke; the
		// logged-out hash is included so its own grace entry always goes.
		s.graceEvictRevoked(userID, sessionIDs, revokedHashes, tokHash)
	}
	writeJSON(w, 200, map[string]any{"ok": true})
}

func (s *Server) handleMe(w http.ResponseWriter, r *http.Request) {
	u, err := s.store.UserByID(claimsFrom(r).Subject)
	if err != nil {
		writeErr(w, 404, "not_found", "Account not found")
		return
	}
	writeJSON(w, 200, u.Public())
}

func (s *Server) handleUpdateMe(w http.ResponseWriter, r *http.Request) {
	var body struct {
		Name            *string `json:"name"`
		CurrentPassword string  `json:"currentPassword"`
		NewPassword     *string `json:"newPassword"`
	}
	if !readJSON(w, r, &body) {
		return
	}
	u, err := s.store.UserByID(claimsFrom(r).Subject)
	if err != nil {
		writeErr(w, 404, "not_found", "Account not found")
		return
	}
	newName := ""
	if body.Name != nil {
		newName = clip(*body.Name, 64)
	}
	if body.NewPassword != nil {
		if !s.checkPassword(w, r, u, body.CurrentPassword) {
			return
		}
		if !validPassword(*body.NewPassword) {
			writeErr(w, 400, "weak_password", weakPasswordMessage)
			return
		}
		// ChangePassword keeps the refresh token whose SessionID equals keepSession
		// and revokes the rest. A token minted before Claims.SessionID existed has an
		// empty one, and keepSession=="" means "revoke everything" — which would sign
		// this very session out, contradicting the comment below (P2-16). Ask the
		// client to refresh first: rotation mints a session id, so the retry keeps it.
		// The web app already answers a 401 by refreshing and replaying the request.
		if claimsFrom(r).SessionID == "" {
			writeErr(w, 401, "unauthorized", "Session expired, please sign in again")
			return
		}
		newHash, hashErr := HashPassword(*body.NewPassword)
		if hashErr != nil {
			writeErr(w, 500, "internal", "Could not hash password")
			return
		}
		// Everyone else is signed out. This session's access token goes too, but
		// its refresh token stays, so it renews without asking again.
		//
		// TokenVersion (incremented inside ChangePassword) is the authoritative
		// invalidation: every older access token carries a stale version and is
		// rejected by authed. TokensValidAfter is a coarse second-granularity
		// backstop only; it intentionally is NOT set to now+1, which would also
		// reject this session's legitimate same-second refresh renewal (P2-15).
		u, err = s.store.ChangePassword(u.ID, u.PasswordHash, newHash, newName, time.Now().Unix(), claimsFrom(r).SessionID)
		if err == nil {
			s.graceEvictUser(u.ID, claimsFrom(r).SessionID)
			s.hub.DropSessions(u.ID)
		}
	} else {
		u, err = s.store.UpdateUserName(u.ID, newName)
	}
	if errors.Is(err, errPasswordMismatch) {
		writeErr(w, 409, "conflict", "Password was changed concurrently; please try again")
		return
	}
	if err != nil {
		writeErr(w, 500, "internal", "Could not update account")
		return
	}
	writeJSON(w, 200, u.Public())
}

func (s *Server) handleDeleteMe(w http.ResponseWriter, r *http.Request) {
	var body struct {
		Password string `json:"password"`
	}
	if !readJSON(w, r, &body) {
		return
	}
	u, err := s.store.UserByID(claimsFrom(r).Subject)
	if err != nil {
		writeErr(w, 404, "not_found", "Account not found")
		return
	}
	if !s.checkPassword(w, r, u, body.Password) {
		return
	}
	s.deviceMu.Lock()
	pcIDs, err := s.store.DeleteUser(u)
	if err == nil {
		s.graceEvictUser(u.ID, "")
		s.hub.DropSessions(u.ID)
		for _, id := range pcIDs {
			s.hub.PushAndDrop(id, PCEvent{Type: "unlinked", Data: map[string]any{}})
		}
	}
	s.deviceMu.Unlock()
	if err != nil {
		writeErr(w, 500, "internal", "Could not delete the account")
		return
	}
	log.Printf("account deleted: %s", u.ID)
	writeJSON(w, 200, map[string]any{"ok": true})
}

// handleExportMe returns what the server holds about the user. Password and
// token hashes are left out, and so are the ids tying tokens to sessions.
//
// Keep the scope narrow (P2-21): this route is "web"-only and returns the
// caller's own data, which is why including each PC's live LAN addresses and
// every session's device id/name is acceptable. Never widen requireKinds on this
// route, and never add PasswordHash or the refresh-token hash keys to pcExport or
// sessionExport — doing so would turn a self-service export into a credential leak.
func (s *Server) handleExportMe(w http.ResponseWriter, r *http.Request) {
	id := claimsFrom(r).Subject
	u, err := s.store.UserByID(id)
	if err != nil {
		writeErr(w, 404, "not_found", "Account not found")
		return
	}
	pcs, err1 := s.store.PCsForUser(id)
	headsets, err2 := s.store.HeadsetsForUser(id)
	tokens, err3 := s.store.RefreshTokensForUser(id)
	if err := errors.Join(err1, err2, err3); err != nil {
		writeErr(w, 500, "internal", "Could not export your data")
		return
	}
	type pcExport struct {
		*PC
		LocalAddrs []string `json:"localAddrs"` // current addresses, while online
	}
	type sessionExport struct {
		DeviceKind string    `json:"deviceKind"`
		DeviceID   string    `json:"deviceId"`
		DeviceName string    `json:"deviceName"`
		CreatedAt  time.Time `json:"createdAt"`
		ExpiresAt  time.Time `json:"expiresAt"`
		LastUsedAt time.Time `json:"lastUsedAt"`
	}
	outPCs := make([]pcExport, 0, len(pcs))
	for _, pc := range pcs {
		outPCs = append(outPCs, pcExport{PC: pc, LocalAddrs: s.hub.LocalAddrs(pc.ID)})
	}
	sessions := make([]sessionExport, 0, len(tokens))
	for _, t := range tokens {
		sessions = append(sessions, sessionExport{t.DeviceKind, t.DeviceID, t.DeviceName, t.CreatedAt, t.ExpiresAt, t.LastUsedAt})
	}
	if headsets == nil {
		headsets = []*Headset{}
	}
	writeJSON(w, 200, map[string]any{
		"exportedAt": time.Now().UTC(),
		"user":       u.Public(),
		"pcs":        outPCs,
		"headsets":   headsets,
		"sessions":   sessions,
	})
}

// --- handlers: device code flow (headset sign-in) ---------------------------

func (s *Server) handleDeviceCode(w http.ResponseWriter, r *http.Request) {
	var body struct {
		DeviceID   string `json:"deviceId"`
		DeviceName string `json:"deviceName"`
		Model      string `json:"model"`
	}
	if !readJSON(w, r, &body) {
		return
	}
	deviceID := clip(body.DeviceID, 64)
	if deviceID == "" {
		writeErr(w, 400, "bad_request", "deviceId is required")
		return
	}
	// Key the per-source device-code cap on the same limit key the rate limiters
	// use, so an IPv6 /64 counts as one source (P2-3).
	dc := s.hub.NewDeviceCode(deviceID, clip(body.DeviceName, 64), clip(body.Model, 64), limitKey(s.clientIP(r)), deviceCodeTTL)
	if dc == nil {
		// User-code space exhausted: fail closed rather than evicting a live code.
		writeErr(w, 503, "try_again", "The server is busy; please request a new code in a moment")
		return
	}
	base := strings.TrimRight(s.cfg.PublicURL, "/")
	writeJSON(w, 200, map[string]any{
		"deviceCode":              dc.DeviceCode,
		"userCode":                dc.UserCode,
		"verificationUri":         base + "/link",
		"verificationUriComplete": base + "/link?code=" + dc.UserCode,
		"interval":                int(deviceCodePollIv.Seconds()),
		"expiresIn":               int(deviceCodeTTL.Seconds()),
	})
}

func (s *Server) handleDeviceToken(w http.ResponseWriter, r *http.Request) {
	var body struct {
		DeviceCode string `json:"deviceCode"`
	}
	if !readJSON(w, r, &body) {
		return
	}
	if body.DeviceCode == "" {
		writeErr(w, 400, "expired_token", "The code expired, request a new one")
		return
	}
	dc, tooFast := s.hub.PollDeviceCode(body.DeviceCode, deviceCodePollIv-500*time.Millisecond)
	if dc == nil {
		writeErr(w, 400, "expired_token", "The code expired, request a new one")
		return
	}
	if dc.ApprovedUserID == "" {
		if tooFast {
			writeErr(w, 400, "slow_down", "Polling too fast")
			return
		}
		writeErr(w, 400, "authorization_pending", "Waiting for approval")
		return
	}
	u, err := s.store.UserByID(dc.ApprovedUserID)
	if err != nil {
		writeErr(w, 400, "access_denied", "Account not found")
		return
	}
	now := time.Now().UTC()
	s.deviceMu.Lock()
	err = s.store.AddHeadset(&Headset{ID: dc.DeviceID, UserID: u.ID, Name: dc.DeviceName, Model: dc.Model,
		CreatedAt: now, LastSeenAt: now}, maxHeadsetsPerUser)
	s.deviceMu.Unlock()
	if err != nil {
		if errors.Is(err, errNotFound) {
			writeErr(w, 400, "access_denied", "Account not found")
			return
		}
		if errors.Is(err, errExists) {
			writeErr(w, 409, "headset_claimed", "This headset is linked to another account")
			return
		}
		writeErr(w, 400, "access_denied", "This account can't link more headsets")
		return
	}
	resp, err := s.issueTokens(u, "headset", dc.DeviceID, dc.DeviceName)
	if err != nil {
		writeErr(w, 500, "internal", "Could not issue tokens")
		return
	}
	// Second audit-trail line at the moment the headset actually receives a token
	// bound to the approving user's account (P1-4).
	log.Printf("headset linked: user=%s device=%s name=%q model=%q at=%s",
		u.ID, dc.DeviceID, dc.DeviceName, dc.Model, time.Now().UTC().Format(time.RFC3339))
	writeJSON(w, 200, resp)
}

func (s *Server) handleDeviceLookup(w http.ResponseWriter, r *http.Request) {
	dc := s.hub.DeviceCodeByUserCode(r.URL.Query().Get("code"))
	if dc == nil {
		writeErr(w, 404, "invalid_code", "This code is invalid or expired")
		return
	}
	writeJSON(w, 200, map[string]any{"deviceName": dc.DeviceName, "model": dc.Model, "userCode": dc.UserCode})
}

func (s *Server) handleDeviceApprove(w http.ResponseWriter, r *http.Request) {
	var body struct {
		UserCode string `json:"userCode"`
	}
	if !readJSON(w, r, &body) {
		return
	}
	userID := claimsFrom(r).Subject
	if pending := s.hub.DeviceCodeByUserCode(body.UserCode); pending != nil {
		if hs, err := s.store.HeadsetsForUser(userID); err == nil && len(hs) >= maxHeadsetsPerUser && !hasHeadset(hs, pending.DeviceID) {
			writeErr(w, 409, "too_many_headsets", "You've linked the most headsets this server allows. Remove one first.")
			return
		}
	}
	// Per-account cap on approvals. The IP-based linkLimiter charges whoever types
	// the code, but a phishing victim approves from their own IP, so also bound how
	// many devices one account can link in an hour (P1-4). Checked after the
	// too-many-headsets guard so a rejected attempt doesn't spend the budget.
	if !s.approveLimiter.Allow(userID) {
		w.Header().Set("Retry-After", "600")
		writeErr(w, 429, "rate_limited", "Too many devices linked recently. Try again later.")
		return
	}
	dc := s.hub.ApproveDeviceCode(body.UserCode, userID)
	if dc == nil {
		writeErr(w, 404, "invalid_code", "This code is invalid or expired")
		return
	}
	// Audit trail (P1-4): who bound which device, claiming what name/model, from
	// which token kind, and when. The device name/model are attacker-chosen, so an
	// operator can spot a surprise link in the journal.
	log.Printf("device approved: user=%s device=%s name=%q model=%q tokenKind=%s at=%s",
		userID, dc.DeviceID, dc.DeviceName, dc.Model, claimsFrom(r).DeviceKind, time.Now().UTC().Format(time.RFC3339))
	writeJSON(w, 200, map[string]any{"ok": true, "deviceName": dc.DeviceName})
}

func hasHeadset(hs []*Headset, id string) bool {
	for _, h := range hs {
		if h.ID == id {
			return true
		}
	}
	return false
}

// --- handlers: PCs ---------------------------------------------------------------

type pcView struct {
	ID         string    `json:"id"`
	Name       string    `json:"name"`
	GPU        string    `json:"gpu"`
	OS         string    `json:"os"`
	Version    string    `json:"version"`
	Online     bool      `json:"online"`
	Busy       bool      `json:"busy"`
	LastSeenAt time.Time `json:"lastSeenAt"`
}

func (s *Server) handleListPCs(w http.ResponseWriter, r *http.Request) {
	pcs, err := s.store.PCsForUser(claimsFrom(r).Subject)
	if err != nil {
		writeErr(w, 500, "internal", "Could not list PCs")
		return
	}
	out := make([]pcView, 0, len(pcs))
	for _, pc := range pcs {
		online, busy, seen := s.hub.Online(pc.ID)
		if seen.IsZero() {
			seen = pc.LastSeenAt
		}
		out = append(out, pcView{ID: pc.ID, Name: pc.Name, GPU: pc.GPU, OS: pc.OS, Version: pc.Version,
			Online: online, Busy: busy, LastSeenAt: seen})
	}
	sort.Slice(out, func(i, j int) bool {
		if out[i].Online != out[j].Online {
			return out[i].Online
		}
		return out[i].Name < out[j].Name
	})
	writeJSON(w, 200, map[string]any{"pcs": out})
}

func (s *Server) handleRegisterPC(w http.ResponseWriter, r *http.Request) {
	c := claimsFrom(r)
	var body struct {
		ID         string   `json:"id"`
		Name       string   `json:"name"`
		GPU        string   `json:"gpu"`
		OS         string   `json:"os"`
		Version    string   `json:"version"`
		LocalAddrs []string `json:"localAddrs"`
	}
	if !readJSON(w, r, &body) {
		return
	}
	// A PC id is a storage key; it must arrive within bounds intact, never be
	// silently clipped to a different identity (unlike the cosmetic register-time
	// deviceId, which normalizeDeviceID clips).
	rawPCID := strings.TrimSpace(body.ID)
	if len(rawPCID) > 64 {
		writeErr(w, 400, "bad_request", "PC id is limited to 64 characters")
		return
	}
	pcID := normalizeDeviceID(rawPCID)
	if pcID == "" || !deviceIDCharsOK(pcID) {
		writeErr(w, 400, "bad_request", "A PC id using letters, digits, '-', '_', '.' or ':' is required")
		return
	}
	if c.DeviceKind == "pc" && c.DeviceID != pcID {
		writeErr(w, 403, "forbidden_device", "This PC token is not permitted for another PC")
		return
	}
	addrs := sanitizeAddrs(body.LocalAddrs)
	now := time.Now().UTC()
	pc := &PC{ID: pcID, UserID: c.Subject, Name: clip(body.Name, 64), GPU: clip(body.GPU, 128),
		OS: clip(body.OS, 64), Version: clip(body.Version, 32), LastSeenAt: now}

	s.deviceMu.Lock()
	if existing, err := s.store.PCByID(pcID); err == nil && existing.UserID == c.Subject {
		pc.CreatedAt = existing.CreatedAt
	} else {
		pc.CreatedAt = now
	}
	err := s.store.RegisterPC(pc, maxPCsPerUser)
	if err == nil {
		s.hub.Touch(pc.ID, nil)
		s.hub.SetLocalAddrs(pc.ID, addrs)
	}
	s.deviceMu.Unlock()

	if err != nil {
		if errors.Is(err, errNotFound) {
			writeErr(w, 401, "unauthorized", "Session expired, please sign in again")
			return
		}
		if errors.Is(err, errExists) {
			writeErr(w, 409, "pc_claimed", "This PC is linked to another account")
			return
		}
		if errors.Is(err, errLimit) {
			writeErr(w, 409, "too_many_pcs", "You've linked the most PCs this server allows. Remove one first.")
			return
		}
		writeErr(w, 500, "internal", "Could not register PC")
		return
	}
	writeJSON(w, 200, map[string]any{"ok": true, "id": pc.ID})
}

func (s *Server) ownedPC(w http.ResponseWriter, r *http.Request) *PC {
	c := claimsFrom(r)
	pcID := r.PathValue("id")
	if c.DeviceKind == "pc" && c.DeviceID != pcID {
		writeErr(w, 403, "forbidden_device", "This PC token is not permitted for another PC")
		return nil
	}
	pc, err := s.store.PCByID(pcID)
	if err != nil || pc.UserID != c.Subject {
		writeErr(w, 404, "not_found", "PC not found")
		return nil
	}
	return pc
}

func (s *Server) handleDeletePC(w http.ResponseWriter, r *http.Request) {
	pc := s.ownedPC(w, r)
	if pc == nil {
		return
	}
	s.deviceMu.Lock()
	err := s.store.DeletePCAndTokens(pc.UserID, pc.ID)
	if err == nil {
		s.graceEvictDevice(pc.UserID, pc.ID)
		// The PC has to hear that it was unlinked. Without this event it reads the
		// next 404 as "re-register" and puts itself back into the account.
		s.hub.DropSessionsForPC(pc.ID)
		s.hub.PushAndDrop(pc.ID, PCEvent{Type: "unlinked", Data: map[string]any{}})
	}
	s.deviceMu.Unlock()
	if errors.Is(err, errNotFound) {
		writeErr(w, 404, "not_found", "PC not found")
		return
	}
	if err != nil {
		log.Printf("delete pc %q: %v", pc.ID, err)
		writeErr(w, 500, "internal", "Could not delete PC")
		return
	}
	writeJSON(w, 200, map[string]any{"ok": true})
}

func (s *Server) handleHeartbeat(w http.ResponseWriter, r *http.Request) {
	if s.ownedPC(w, r) == nil {
		return
	}
	var body struct {
		Busy       *bool    `json:"busy"`
		LocalAddrs []string `json:"localAddrs"`
	}
	if !readJSON(w, r, &body) {
		return
	}
	var addrs []string
	if body.LocalAddrs != nil {
		addrs = sanitizeAddrs(body.LocalAddrs)
	}
	// Re-verify ownership under deviceMu so a concurrent delete cannot be
	// overwritten by PutPC or left with a recreated ghost Presence.
	c := claimsFrom(r)
	pcID := r.PathValue("id")
	if c.DeviceKind == "pc" && c.DeviceID != pcID {
		writeErr(w, 403, "forbidden_device", "This PC token is not permitted for another PC")
		return
	}
	now := time.Now().UTC()
	s.deviceMu.Lock()
	pc, err := s.store.PCByID(pcID)
	if err != nil || pc.UserID != c.Subject {
		s.deviceMu.Unlock()
		writeErr(w, 404, "not_found", "PC not found")
		return
	}
	s.hub.Touch(pc.ID, body.Busy)
	persist := false
	if body.LocalAddrs != nil {
		s.hub.SetLocalAddrs(pc.ID, addrs)
		// Throttle the disk write (P1-7). LastSeenAt on disk is only a fallback for
		// when the hub has no live presence, and the hub already tracks it with a
		// 70 s TTL, so persisting on every beat just fsyncs under deviceMu on the
		// hottest path in the server. Write at most once per interval, and do it
		// after releasing the lock.
		persist = s.hub.ShouldPersistLastSeen(pc.ID, now, heartbeatPersistInterval)
		if persist {
			pc.LastSeenAt = now
		}
	}
	s.deviceMu.Unlock()
	if persist {
		// PutPC re-checks ownership and refuses to recreate a deleted PC, so this is
		// safe outside deviceMu. Log failures instead of swallowing them (P2-10): a
		// silent failure would freeze the on-disk "last seen" with no diagnostic.
		if perr := s.store.PutPC(pc); perr != nil && !errors.Is(perr, errNotFound) && !errors.Is(perr, errExists) {
			log.Printf("heartbeat persist %q: %v", pcID, perr)
		}
	}
	writeJSON(w, 200, map[string]any{"ok": true})
}

func (s *Server) handleEvents(w http.ResponseWriter, r *http.Request) {
	wait := 25 * time.Second
	if v, err := strconv.Atoi(r.URL.Query().Get("wait")); err == nil && v >= 0 && v <= 55 {
		wait = time.Duration(v) * time.Second
	}
	// Extend or bound the per-request write deadline so long-polls are neither
	// cut short by a tighter server WriteTimeout nor allowed to hang indefinitely.
	rc := http.NewResponseController(w)
	_ = rc.SetWriteDeadline(time.Now().Add(wait + 10*time.Second))

	c := claimsFrom(r)
	pcID := r.PathValue("id")
	if c.DeviceKind == "pc" && c.DeviceID != pcID {
		writeErr(w, 403, "forbidden_device", "This PC token is not permitted for another PC")
		return
	}
	s.deviceMu.Lock()
	pc, err := s.store.PCByID(pcID)
	if err != nil || pc.UserID != c.Subject {
		s.deviceMu.Unlock()
		writeErr(w, 404, "not_found", "PC not found")
		return
	}
	waiter := s.hub.PrepareWait(pc.ID)
	s.deviceMu.Unlock()

	events := s.hub.AwaitEvents(waiter, wait, r.Context().Done())
	if r.Context().Err() != nil {
		return
	}
	// Defense-in-depth: if the PC was deleted while parked and another waiter
	// already drained the "unlinked" event, synthesize one so this client does
	// not treat the next 404 as "re-register".
	s.deviceMu.Lock()
	cur, curErr := s.store.PCByID(pc.ID)
	if errors.Is(curErr, errNotFound) && !hasUnlinked(events) {
		s.hub.DropPresence(pc.ID)
		events = append(events, PCEvent{Type: "unlinked", Data: map[string]any{}})
	} else if curErr == nil && cur.UserID != c.Subject && !hasUnlinked(events) {
		// The PC was re-claimed by another user: notify this old connection only, never drop the
		// new owner's presence.
		events = append(events, PCEvent{Type: "unlinked", Data: map[string]any{}})
	}
	s.deviceMu.Unlock()
	writeJSON(w, 200, map[string]any{"events": events})
}

func hasUnlinked(events []PCEvent) bool {
	for _, ev := range events {
		if ev.Type == "unlinked" {
			return true
		}
	}
	return false
}

func (s *Server) handleListHeadsets(w http.ResponseWriter, r *http.Request) {
	hs, err := s.store.HeadsetsForUser(claimsFrom(r).Subject)
	if err != nil {
		writeErr(w, 500, "internal", "Could not list headsets")
		return
	}
	if hs == nil {
		hs = []*Headset{}
	}
	writeJSON(w, 200, map[string]any{"headsets": hs})
}

func (s *Server) handleDeleteHeadset(w http.ResponseWriter, r *http.Request) {
	c := claimsFrom(r)
	hID := r.PathValue("id")
	s.deviceMu.Lock()
	err := s.store.DeleteHeadsetAndTokens(c.Subject, hID)
	if err == nil {
		s.graceEvictDevice(c.Subject, hID)
		s.hub.DropSessionsForHeadset(hID)
	}
	s.deviceMu.Unlock()
	if errors.Is(err, errNotFound) {
		writeErr(w, 404, "not_found", "Headset not found")
		return
	}
	if err != nil {
		log.Printf("delete headset %q: %v", hID, err)
		writeErr(w, 500, "internal", "Could not delete headset")
		return
	}
	writeJSON(w, 200, map[string]any{"ok": true})
}

// --- handlers: connect ------------------------------------------------------------

func (s *Server) handleConnect(w http.ResponseWriter, r *http.Request) {
	c := claimsFrom(r)
	var body struct {
		PCID string `json:"pcId"`
	}
	if !readJSON(w, r, &body) {
		return
	}
	rv := map[string]any{"host": s.cfg.RendezvousHost, "port": s.cfg.RendezvousPort}

	s.deviceMu.Lock()
	pc, err := s.store.PCByID(body.PCID)
	if err != nil || pc.UserID != c.Subject {
		s.deviceMu.Unlock()
		writeErr(w, 404, "not_found", "PC not found")
		return
	}
	if online, _, _ := s.hub.Online(pc.ID); !online {
		s.deviceMu.Unlock()
		writeErr(w, 409, "pc_offline", "This PC is offline. Make sure the RinCast Streamer is running.")
		return
	}
	headsetName := "Headset"
	if c.DeviceKind == "headset" {
		h, err := s.store.HeadsetByID(c.DeviceID)
		// Defense-in-depth under deviceMu: authed already returns 401 for unlinked
		// headsets, but this catches a concurrent unlink or empty DeviceID claim.
		if err != nil || h.UserID != c.Subject {
			s.deviceMu.Unlock()
			writeErr(w, 403, "device_unlinked", "Headset is no longer linked to this account")
			return
		}
		headsetName = h.Name
		h.LastSeenAt = time.Now().UTC()
		if err := s.store.PutHeadset(h); err != nil {
			log.Printf("connect: could not update headset %q last-seen: %v", h.ID, err)
		}
	} else if c.DeviceID != "" {
		if h, err := s.store.HeadsetByID(c.DeviceID); err == nil && h.UserID == c.Subject {
			headsetName = h.Name
			h.LastSeenAt = time.Now().UTC()
			if perr := s.store.PutHeadset(h); perr != nil {
				log.Printf("connect: could not update headset %q last-seen: %v", h.ID, perr)
			}
		}
	}
	sess := s.hub.NewSession(c.Subject, pc.ID, c.DeviceID, headsetName)
	s.hub.PushEvent(pc.ID, PCEvent{Type: "connect", Data: map[string]any{
		"sessionId":     sess.ID,
		"connectSecret": sess.Secret,
		"relayToken":    s.hub.SessionToken(sess.ID, rolePC),
		"headsetId":     c.DeviceID,
		"headsetName":   headsetName,
		"rendezvous":    rv,
	}})
	localAddrs := s.hub.LocalAddrs(pc.ID)
	pcName := pc.Name
	s.deviceMu.Unlock()

	writeJSON(w, 200, map[string]any{
		"sessionId":     sess.ID,
		"connectSecret": sess.Secret,
		"relayToken":    s.hub.SessionToken(sess.ID, roleHeadset),
		"rendezvous":    rv,
		"pcLocalAddrs":  localAddrs,
		"pcName":        pcName,
	})
}

