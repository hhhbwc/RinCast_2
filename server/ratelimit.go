package main

import (
	"log"
	"net"
	"slices"
	"strings"
	"sync"
	"time"
)

// RateLimiter is a per-key token bucket. Good enough to blunt credential
// stuffing against the auth endpoints of a self-hosted server.
type RateLimiter struct {
	mu      sync.Mutex
	burst   float64
	refill  float64 // tokens per second
	buckets map[string]*bucket
}

type bucket struct {
	tokens float64
	last   time.Time
}

func NewRateLimiter(perWindow int, window time.Duration) *RateLimiter {
	return &RateLimiter{
		burst:   float64(perWindow),
		refill:  float64(perWindow) / window.Seconds(),
		buckets: map[string]*bucket{},
	}
}

func (l *RateLimiter) Allow(key string) bool {
	l.mu.Lock()
	defer l.mu.Unlock()
	now := time.Now()
	b := l.buckets[key]
	if b == nil {
		if len(l.buckets) >= maxTrackedKeys {
			l.evictLocked(now)
		}
		b = &bucket{tokens: l.burst, last: now}
		l.buckets[key] = b
	}
	b.tokens += now.Sub(b.last).Seconds() * l.refill
	if b.tokens > l.burst {
		b.tokens = l.burst
	}
	b.last = now
	if b.tokens < 1 {
		return false
	}
	b.tokens--
	return true
}

func (l *RateLimiter) Sweep() {
	l.mu.Lock()
	defer l.mu.Unlock()
	l.sweepLocked(time.Now())
}

func (l *RateLimiter) sweepLocked(now time.Time) {
	for k, b := range l.buckets {
		if now.Sub(b.last) > 10*time.Minute {
			delete(l.buckets, k)
		}
	}
}

// evictLocked keeps memory bounded when keys can be spoofed (UDP sources).
func (l *RateLimiter) evictLocked(now time.Time) {
	l.sweepLocked(now)
	if len(l.buckets) < maxTrackedKeys {
		return
	}
	type entry struct {
		key  string
		last time.Time
	}
	entries := make([]entry, 0, len(l.buckets))
	for k, b := range l.buckets {
		entries = append(entries, entry{key: k, last: b.last})
	}
	evictCount := len(entries) / 10
	if evictCount < 1 {
		evictCount = 1
	}
	slices.SortFunc(entries, func(a, b entry) int {
		return a.last.Compare(b.last)
	})
	for _, e := range entries[:evictCount] {
		delete(l.buckets, e.key)
	}
}

// maxTrackedKeys bounds each limiter's memory to a few tens of megabytes.
const maxTrackedKeys = 100_000

// limitKey is the rate limit key for an address. One IPv6 customer usually holds
// a whole /64, so that is what counts as one source.
func limitKey(addr string) string {
	ip := net.ParseIP(addr)
	if ip == nil {
		return addr
	}
	if v4 := ip.To4(); v4 != nil {
		return v4.String()
	}
	return ip.Mask(net.CIDRMask(64, 128)).String()
}

// LoginBackoff slows password guessing against one account. Since round 15 the
// escalation is keyed on (email, source-address) rather than the email alone
// (P1-3): one address can therefore only ever lock *itself* out of an account,
// so a remote attacker can no longer deny sign-in to the real owner by burning
// a handful of attempts from a single IP. A separate, much higher bar (many
// failures from many distinct sources within a short window) engages a global
// per-email lock, which is the only thing that slows a distributed guess and it
// costs the attacker a botnet rather than one request.
//
// It counts failures per email whether or not the account exists, so being
// throttled says nothing about which emails are registered.
type LoginBackoff struct {
	mu     sync.Mutex
	fails  map[string]*loginFailures // key: loginBackoffKey(email, source)
	global map[string]*globalLock    // key: backoffKey(email)
}

type loginFailures struct {
	count int
	until time.Time
	last  time.Time
}

// globalLock tracks a rolling window of failures across every source for one
// email and engages a per-email lock only under a distributed attack.
type globalLock struct {
	windowStart time.Time
	total       int
	sources     map[string]struct{}
	until       time.Time
	last        time.Time
}

const (
	loginFreeAttempts = 5
	loginBaseDelay    = 30 * time.Second
	loginMaxDelay     = 15 * time.Minute

	// A global per-email lock needs both a high failure count and several
	// distinct sources inside the window, so a single attacker cannot trip it.
	globalLockThreshold = 50
	globalLockSources   = 5
	globalLockWindow    = 10 * time.Minute
)

func NewLoginBackoff() *LoginBackoff {
	return &LoginBackoff{fails: map[string]*loginFailures{}, global: map[string]*globalLock{}}
}

// Keys are hashed so the map holds no addresses in clear for the email part and
// has a fixed entry size. The source is reduced to its rate-limit key.
func backoffKey(email string) string { return sha256Hex(normalizeEmail(email)) }

func loginBackoffKey(email, source string) string {
	return backoffKey(email) + "|" + limitKey(source)
}

// loginDelay escalates 30 s, 60 s, 120 s, 240 s, 480 s and then pins at the max.
func loginDelay(count int) time.Duration {
	if shift := count - loginFreeAttempts; shift < 5 {
		return loginBaseDelay << shift
	}
	return loginMaxDelay
}

// Wait returns how long sign-in for this email stays blocked from this source,
// or 0. It is the longer of the per-source and the global per-email lock.
func (b *LoginBackoff) Wait(email, source string) time.Duration {
	b.mu.Lock()
	defer b.mu.Unlock()
	var longest time.Duration
	if f := b.fails[loginBackoffKey(email, source)]; f != nil {
		if d := time.Until(f.until); d > longest {
			longest = d
		}
	}
	if g := b.global[backoffKey(email)]; g != nil {
		if d := time.Until(g.until); d > longest {
			longest = d
		}
	}
	return longest
}

// LockedEmails reports how many emails currently carry a global lock. Used by
// the operator-visible health endpoint; never exposes the emails themselves.
func (b *LoginBackoff) LockedEmails() int {
	b.mu.Lock()
	defer b.mu.Unlock()
	n := 0
	now := time.Now()
	for _, g := range b.global {
		if g.until.After(now) {
			n++
		}
	}
	return n
}

func (b *LoginBackoff) Fail(email, source string) {
	b.mu.Lock()
	defer b.mu.Unlock()
	now := time.Now()

	key := loginBackoffKey(email, source)
	f := b.fails[key]
	if f == nil {
		if len(b.fails) >= maxTrackedKeys {
			b.evictFailsLocked(now)
		}
		f = &loginFailures{}
		b.fails[key] = f
	}
	// Decay: a source that has been quiet for longer than the maximum delay
	// starts its escalation again instead of staying pinned forever (P1-3).
	if !f.last.IsZero() && now.Sub(f.last) > loginMaxDelay {
		f.count = 0
	}
	f.count++
	f.last = now
	if f.count >= loginFreeAttempts {
		delay := loginDelay(f.count)
		f.until = now.Add(delay)
		if f.count == loginFreeAttempts {
			// Hashed email, source subnet only: enough for an operator to see an
			// attack in progress without recording the address in clear.
			log.Printf("login backoff: %s from source %s locked for %s after %d failures",
				backoffKey(email), limitKey(source), delay, f.count)
		}
	}

	b.failGlobalLocked(email, source, now)
}

func (b *LoginBackoff) failGlobalLocked(email, source string, now time.Time) {
	gk := backoffKey(email)
	g := b.global[gk]
	if g == nil {
		if len(b.global) >= maxTrackedKeys {
			b.evictGlobalLocked(now)
		}
		g = &globalLock{sources: map[string]struct{}{}}
		b.global[gk] = g
	}
	if g.windowStart.IsZero() || now.Sub(g.windowStart) > globalLockWindow {
		g.windowStart = now
		g.total = 0
		g.sources = map[string]struct{}{}
	}
	g.total++
	g.last = now
	// Cap the tracked sources: we only need to know whether there are at least
	// globalLockSources of them, so the per-email set stays tiny.
	sk := limitKey(source)
	if _, seen := g.sources[sk]; !seen && len(g.sources) < globalLockSources {
		g.sources[sk] = struct{}{}
	}
	if g.total >= globalLockThreshold && len(g.sources) >= globalLockSources {
		g.until = now.Add(loginMaxDelay)
		log.Printf("login backoff: GLOBAL lock on %s for %s after %d failures from %d distinct sources",
			gk, loginMaxDelay, g.total, len(g.sources))
		// Start a fresh window so the lock is not re-armed on every further hit.
		g.windowStart = now
		g.total = 0
		g.sources = map[string]struct{}{}
	}
}

// Reset clears a successful signer's per-source and global state for the email.
func (b *LoginBackoff) Reset(email, source string) {
	b.mu.Lock()
	defer b.mu.Unlock()
	delete(b.fails, loginBackoffKey(email, source))
	delete(b.global, backoffKey(email))
}

// expireAllForTest clears the lockout deadlines (but not the failure counts) for
// every source under an email, simulating the delay wearing off. Test helper.
func (b *LoginBackoff) expireAllForTest(email string) {
	b.mu.Lock()
	defer b.mu.Unlock()
	prefix := backoffKey(email) + "|"
	for k, f := range b.fails {
		if strings.HasPrefix(k, prefix) {
			f.until = time.Time{}
		}
	}
	if g := b.global[backoffKey(email)]; g != nil {
		g.until = time.Time{}
	}
}

func (b *LoginBackoff) Sweep() {
	b.mu.Lock()
	defer b.mu.Unlock()
	b.sweepLocked()
}

func (b *LoginBackoff) sweepLocked() {
	for k, f := range b.fails {
		if time.Since(f.last) > time.Hour {
			delete(b.fails, k)
		}
	}
	for k, g := range b.global {
		if time.Since(g.last) > time.Hour {
			delete(b.global, k)
		}
	}
}

func (b *LoginBackoff) evictFailsLocked(now time.Time) {
	b.sweepLocked()
	if len(b.fails) < maxTrackedKeys {
		return
	}
	type entry struct {
		key   string
		until time.Time
	}
	entries := make([]entry, 0, len(b.fails))
	for k, v := range b.fails {
		entries = append(entries, entry{key: k, until: v.until})
	}
	evictCount := len(entries) / 10
	if evictCount < 1 {
		evictCount = 1
	}
	slices.SortFunc(entries, func(a, b entry) int { return a.until.Compare(b.until) })
	for _, e := range entries[:evictCount] {
		delete(b.fails, e.key)
	}
}

func (b *LoginBackoff) evictGlobalLocked(now time.Time) {
	if len(b.global) < maxTrackedKeys {
		return
	}
	type entry struct {
		key   string
		until time.Time
	}
	entries := make([]entry, 0, len(b.global))
	for k, v := range b.global {
		entries = append(entries, entry{key: k, until: v.until})
	}
	evictCount := len(entries) / 10
	if evictCount < 1 {
		evictCount = 1
	}
	slices.SortFunc(entries, func(a, b entry) int { return a.until.Compare(b.until) })
	for _, e := range entries[:evictCount] {
		delete(b.global, e.key)
	}
}
