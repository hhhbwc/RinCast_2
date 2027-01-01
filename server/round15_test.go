package main

// Round-15 regression tests. Each P1 fix (and the key P2 fixes) gets a test that
// fails against the pre-round-15 behaviour and passes after the fix. See
// .patchwork/round15_server_fixes.md for the red->green evidence.

import (
	"bytes"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"runtime"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	bolt "go.etcd.io/bbolt"
)

// --- P1-1: orphan-account rollback on a lost device-claim race -----------------

func TestRegisterOrphanRollback(t *testing.T) {
	e := newEnv(t)
	// N concurrent registrations, different emails, one shared PC device id. Exactly
	// one wins the PC; the losers committed an account before ensurePCForAuth could
	// fail, so they must roll it back. Without the rollback (pre-round-15) every
	// loser leaves a permanent orphan that eats a -max-users slot and blocks its
	// email from ever registering.
	const N = 6
	start := make(chan struct{})
	var ok201, conflict409 atomic.Int32
	var wg sync.WaitGroup
	for i := range N {
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			<-start
			// r33 P2-D: registration sheds load with 503 + Retry-After once the
			// bounded Argon2id slots are full; a real client retries. This test
			// targets the claim race, so back off and try again on 503.
			code := 0
			for attempt := 0; attempt < 8; attempt++ {
				code, _, _ = e.callRaw("POST", "/auth/register", "", map[string]any{
					"email": fmt.Sprintf("user%d@example.com", i), "password": "hunter2hunter2",
					"deviceKind": "pc", "deviceId": "shared-pc",
				})
				if code != 503 {
					break
				}
				time.Sleep(250 * time.Millisecond)
			}
			switch code {
			case 201:
				ok201.Add(1)
			case 409:
				conflict409.Add(1)
			default:
				t.Errorf("unexpected status %d", code)
			}
		}(i)
	}
	close(start)
	wg.Wait()

	if ok201.Load() != 1 {
		t.Fatalf("expected exactly 1 winner, got %d (409s=%d)", ok201.Load(), conflict409.Load())
	}
	n, err := e.store.UserCount()
	if err != nil {
		t.Fatal(err)
	}
	if n != 1 {
		t.Fatalf("orphan accounts left behind: UserCount=%d, want 1", n)
	}
}

// --- P1-3: login lockout is per (email, source), global only when distributed ---

func TestLoginBackoffPerSourceIsolation(t *testing.T) {
	// The lockout is keyed on (email, source), so an attacker burning attempts from
	// one address only locks that address out; the victim, from a different address,
	// can still sign in. Under the pre-round-15 email-only keying the victim was
	// locked out too (indefinite denial at ~1 request/hour).
	b := NewLoginBackoff()
	attacker := "9.9.9.9"
	victim := "8.8.8.8"
	for i := 0; i < loginFreeAttempts+2; i++ {
		b.Fail("victim@example.com", attacker)
	}
	if b.Wait("victim@example.com", attacker) <= 0 {
		t.Fatal("attacker source should be locked out")
	}
	if w := b.Wait("victim@example.com", victim); w != 0 {
		t.Fatalf("victim source locked out by the attacker: wait=%v", w)
	}
	// A success from the victim source clears only its own state.
	b.Fail("victim@example.com", victim)
	b.Reset("victim@example.com", victim)
	if b.Wait("victim@example.com", victim) != 0 {
		t.Fatal("reset did not clear the victim source")
	}
}

func TestLoginBackoffGlobalLockNeedsManySources(t *testing.T) {
	// A single source can never trip the global per-email lock, no matter how many
	// failures; it takes many failures from many distinct sources (a botnet).
	b := NewLoginBackoff()
	for i := 0; i < globalLockThreshold+10; i++ {
		b.Fail("target@example.com", "9.9.9.9")
	}
	if b.Wait("target@example.com", "9.9.9.9") <= 0 {
		t.Fatal("the single attacking source should be locked")
	}
	if w := b.Wait("target@example.com", "1.1.1.1"); w != 0 {
		t.Fatalf("global lock engaged from a single source: wait=%v", w)
	}

	// Distributed: enough failures from enough distinct sources trips the global lock.
	b2 := NewLoginBackoff()
	per := globalLockThreshold/globalLockSources + 1
	for src := 0; src < globalLockSources; src++ {
		for i := 0; i < per; i++ {
			b2.Fail("target@example.com", fmt.Sprintf("10.0.%d.1", src))
		}
	}
	if b2.Wait("target@example.com", "5.5.5.5") == 0 {
		t.Fatal("global lock did not engage under a distributed attack")
	}
	if b2.LockedEmails() < 1 {
		t.Fatal("LockedEmails should report the globally-locked account")
	}
}

func TestLoginBackoffDecaysStaleCount(t *testing.T) {
	// P1-3: a source that has been quiet for longer than the max delay starts over
	// instead of staying pinned at the ceiling forever.
	b := NewLoginBackoff()
	for i := 0; i < loginFreeAttempts+6; i++ {
		b.Fail("decay@example.com", "9.9.9.9")
	}
	if b.Wait("decay@example.com", "9.9.9.9") <= 0 {
		t.Fatal("should be locked after sustained failures")
	}
	// Age the entry past the decay threshold and fail once more: the count resets,
	// so a single failure no longer keeps the maximum delay pinned.
	b.mu.Lock()
	f := b.fails[loginBackoffKey("decay@example.com", "9.9.9.9")]
	f.last = time.Now().Add(-2 * loginMaxDelay)
	f.until = time.Time{}
	b.mu.Unlock()
	b.Fail("decay@example.com", "9.9.9.9")
	b.mu.Lock()
	count := b.fails[loginBackoffKey("decay@example.com", "9.9.9.9")].count
	b.mu.Unlock()
	if count != 1 {
		t.Fatalf("stale count was not decayed: count=%d, want 1", count)
	}
}

// --- P1-4: per-account device-approval cap -------------------------------------

func TestDeviceApprovalPerAccountLimit(t *testing.T) {
	// Approvals are capped per account (not just per IP), so a phishing victim's
	// account can't be used to link an unbounded number of attacker headsets. Uses the
	// real limiters: approveLimiter allows 10/hour, well under the 20/min linkLimiter.
	e := newEnvWith(t, nil, true)
	tok, _ := e.userToken("ana@example.com")
	dc := e.call("POST", "/device/code", "", map[string]any{"deviceId": "hs-1", "deviceName": "Quest"}, 200)
	userCode := dc["userCode"].(string)
	var ok, limited int
	for i := 0; i < 12; i++ {
		// Re-approving the same code as the same user is idempotent, so this isolates
		// the per-account budget from the per-IP link limiter and the headset cap.
		code, _, _ := e.callRaw("POST", "/device/approve", tok, map[string]any{"userCode": userCode})
		switch code {
		case 200:
			ok++
		case 429:
			limited++
		default:
			t.Fatalf("unexpected status %d on approval %d", code, i)
		}
	}
	if ok != 10 || limited != 2 {
		t.Fatalf("per-account approve cap: got %d ok and %d 429, want 10 and 2", ok, limited)
	}
}

// --- P1-5: refresh grace window and reuse detection ----------------------------

func TestRefreshReuseAfterGrace(t *testing.T) {
	// Replaying a rotated token AFTER its grace window is treated as theft: the whole
	// session family is revoked and the caller is told the session ended. Inside the
	// window the retry converges instead (see TestFullFlow / the concurrency test).
	e := newEnv(t)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "reuse@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	refresh := reg["refreshToken"].(string)
	first := e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": refresh}, 200)
	successor := first["refreshToken"].(string)

	oldHash := sha256Hex(refresh)
	// Force the tombstone well past its grace window and drop the in-memory grace
	// cache entry so the next presentation is unambiguously "after grace".
	if err := e.store.db.Update(func(tx *bolt.Tx) error {
		var tok RefreshToken
		if err := get(tx, bucketRefreshTokens, oldHash, &tok); err != nil {
			return err // not tombstoned -> the rotation did not keep a tombstone
		}
		tok.ConsumedAt = time.Now().Add(-time.Hour)
		return put(tx, bucketRefreshTokens, oldHash, &tok)
	}); err != nil {
		t.Fatal(err)
	}
	e.s.graceMu.Lock()
	delete(e.s.graceCache, oldHash)
	e.s.graceMu.Unlock()

	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": refresh}, 401)
	// The live successor shares the session family, so it is revoked too.
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": successor}, 401)
}

// --- P1-6: refresh-token bucket is bounded per user ----------------------------

func TestRefreshTokenCapPerUser(t *testing.T) {
	e := newEnv(t)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "cap@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	userID := reg["user"].(map[string]any)["id"].(string)
	// Mint far more tokens than any real user would, varying deviceId so a per-device
	// cap alone wouldn't bound it. The per-user cap holds the bucket at the limit and
	// retires the oldest first, so the newest session stays live.
	var lastHash string
	for i := 0; i < maxRefreshTokensPerUser+40; i++ {
		tok := randomToken(32)
		lastHash = sha256Hex(tok)
		created := time.Now().Add(time.Duration(i) * time.Millisecond)
		if err := e.store.PutRefreshToken(lastHash, &RefreshToken{
			UserID: userID, SessionID: fmt.Sprintf("s-%d", i), DeviceKind: "web",
			DeviceID: fmt.Sprintf("dev-%d", i), DeviceName: "x",
			CreatedAt: created, ExpiresAt: created.Add(refreshTokenTTL), LastUsedAt: created,
		}); err != nil {
			t.Fatal(err)
		}
	}
	var total int
	if err := e.store.db.View(func(tx *bolt.Tx) error {
		total = len(refreshTokenHashesForUserTx(tx, userID))
		return nil
	}); err != nil {
		t.Fatal(err)
	}
	if total > maxRefreshTokensPerUser {
		t.Fatalf("refresh-token records grew unbounded: %d > cap %d", total, maxRefreshTokensPerUser)
	}
	if _, err := e.store.RefreshTokenByHash(lastHash); err != nil {
		t.Fatalf("newest token was evicted by the cap: %v", err)
	}
	if live, _ := e.store.RefreshTokensForUser(userID); len(live) == 0 {
		t.Fatal("cap evicted every live token")
	}
}

// --- P1-7: heartbeat persist is throttled and PutPC won't resurrect ------------

func TestShouldPersistLastSeenThrottles(t *testing.T) {
	h := NewHub()
	now := time.Now()
	if !h.ShouldPersistLastSeen("pc-1", now, heartbeatPersistInterval) {
		t.Fatal("first heartbeat should persist")
	}
	if h.ShouldPersistLastSeen("pc-1", now.Add(time.Second), heartbeatPersistInterval) {
		t.Fatal("heartbeat inside the interval should be throttled")
	}
	if !h.ShouldPersistLastSeen("pc-1", now.Add(heartbeatPersistInterval+time.Second), heartbeatPersistInterval) {
		t.Fatal("heartbeat after the interval should persist again")
	}
}

func TestPutPCDoesNotResurrectDeleted(t *testing.T) {
	// PutPC now runs outside deviceMu (P1-7), so it must refuse to recreate a PC that
	// was deleted after the caller read it, and must not clobber a re-claimed one.
	store, err := OpenStore(filepath.Join(t.TempDir(), "test.db"))
	if err != nil {
		t.Fatal(err)
	}
	defer store.Close()
	if err := store.CreateUser(&User{ID: "u1", Email: "a@b.com", PasswordHash: "x"}, 0); err != nil {
		t.Fatal(err)
	}
	pc := &PC{ID: "pc-1", UserID: "u1", Name: "Desk"}
	if err := store.RegisterPC(pc, maxPCsPerUser); err != nil {
		t.Fatal(err)
	}
	if err := store.DeletePC("pc-1"); err != nil {
		t.Fatal(err)
	}
	if err := store.PutPC(pc); !errors.Is(err, errNotFound) {
		t.Fatalf("PutPC on a deleted PC = %v, want errNotFound", err)
	}
	if _, err := store.PCByID("pc-1"); !errors.Is(err, errNotFound) {
		t.Fatal("deleted PC was resurrected")
	}
}

// --- P2-3: device-code per-source cap ------------------------------------------

func TestDeviceCodePerSourceCap(t *testing.T) {
	h := NewHub()
	minted := 0
	for i := 0; i < maxDeviceCodesPerSource+3; i++ {
		dc := h.NewDeviceCode(fmt.Sprintf("dev-%d", i), "n", "m", "1.2.3.4", time.Hour)
		if dc == nil {
			t.Fatal("NewDeviceCode returned nil unexpectedly")
		}
		minted++
	}
	// The over-cap source is held at the cap: it retired some of its OWN codes. Which
	// one is not asserted — entries minted within one clock tick tie on ExpiresAt and
	// Go randomizes map order — only the count invariant is meaningful.
	h.mu.RLock()
	count := 0
	for _, dc := range h.deviceCodes {
		if dc.SourceIP == "1.2.3.4" {
			count++
		}
	}
	h.mu.RUnlock()
	if count > maxDeviceCodesPerSource {
		t.Fatalf("source holds %d codes, want <= %d", count, maxDeviceCodesPerSource)
	}
	if count >= minted {
		t.Fatalf("no codes were retired despite exceeding the cap (%d minted, %d held)", minted, count)
	}
	// A different source's code is never evicted by the first source's churn.
	other := h.NewDeviceCode("other", "n", "m", "9.9.9.9", time.Hour)
	if h.DeviceCodeByUserCode(other.UserCode) == nil {
		t.Fatal("a different source's code must not be evicted")
	}
}

// --- P2-2: user-code generation is unbiased ------------------------------------

func TestUserCodeNoModuloBias(t *testing.T) {
	// Rejection sampling makes each alphabet index equally likely. The old
	// int(v)%31 favoured the first 8 letters (A-H) ~12% more often than the rest.
	const draws = 20000
	counts := make(map[byte]int)
	total := 0
	for i := 0; i < draws; i++ {
		c := randomUserCode()
		for j := 0; j < len(c); j++ {
			if c[j] == '-' {
				continue
			}
			counts[c[j]]++
			total++
		}
	}
	expected := float64(total) / float64(len(userCodeAlphabet))
	for _, ch := range []byte(userCodeAlphabet) {
		diff := float64(counts[ch]) - expected
		if diff < 0 {
			diff = -diff
		}
		if dev := diff / expected; dev > 0.08 {
			t.Fatalf("character %c deviates %.1f%% from uniform (count=%d expected=%.0f)", ch, dev*100, counts[ch], expected)
		}
	}
	var firstEight int
	for _, ch := range []byte("ABCDEFGH") {
		firstEight += counts[ch]
	}
	if share := float64(firstEight) / float64(total); share > 8.0/31.0+0.01 {
		t.Fatalf("first eight letters over-represented (modulo bias): share=%.3f want<=%.3f", share, 8.0/31.0+0.01)
	}
}

// --- P2-4: signing key is never silently rotated -------------------------------

func TestLoadOrCreateKeyRefusesCorrupt(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "signing.key")
	k1, err := loadOrCreateKey(path)
	if err != nil {
		t.Fatal(err)
	}
	if len(k1) != 64 {
		t.Fatalf("created key is %d bytes, want 64", len(k1))
	}
	k2, err := loadOrCreateKey(path)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(k1, k2) {
		t.Fatal("loadOrCreateKey rotated an existing key")
	}
	// A truncated/corrupt key must be refused, never overwritten with a fresh one
	// (which would sign every user out at once and lose the old key).
	if err := os.WriteFile(path, []byte("tooshort"), 0o600); err != nil {
		t.Fatal(err)
	}
	if _, err := loadOrCreateKey(path); err == nil {
		t.Fatal("a corrupt (short) key was accepted")
	}
	data, _ := os.ReadFile(path)
	if string(data) != "tooshort" {
		t.Fatalf("corrupt key was overwritten: %q", data)
	}
}

// --- P2-5: reset-password writes to a 0600 file, not stdout --------------------

func TestResetPasswordWritesToFileNotStdout(t *testing.T) {
	dir := t.TempDir()
	store, err := OpenStore(filepath.Join(dir, "rincast.db"))
	if err != nil {
		t.Fatal(err)
	}
	hash, _ := HashPassword("old-password")
	if err := store.CreateUser(&User{ID: randomID(), Email: "ana@example.com", Name: "Ana", PasswordHash: hash, CreatedAt: time.Now().UTC()}, 0); err != nil {
		t.Fatal(err)
	}
	store.Close()

	outFile := filepath.Join(dir, "pw.txt")
	if err := resetPasswordToFile(dir, "ana@example.com", outFile); err != nil {
		t.Fatal(err)
	}
	data, err := os.ReadFile(outFile)
	if err != nil {
		t.Fatal(err)
	}
	m := regexp.MustCompile(`New password for ana@example\.com: (\S+)`).FindStringSubmatch(string(data))
	if m == nil {
		t.Fatalf("password not written to the file: %s", data)
	}
	store, err = OpenStore(filepath.Join(dir, "rincast.db"))
	if err != nil {
		t.Fatal(err)
	}
	defer store.Close()
	got, _ := store.UserByEmail("ana@example.com")
	if !VerifyPassword(got.PasswordHash, m[1]) || VerifyPassword(got.PasswordHash, "old-password") {
		t.Fatal("password not replaced")
	}
	// Owner-only mode matters on the Linux deployment; Windows has no equivalent bit.
	if runtime.GOOS != "windows" {
		fi, _ := os.Stat(outFile)
		if perm := fi.Mode().Perm(); perm != 0o600 {
			t.Fatalf("password file mode %#o, want 0600", perm)
		}
	}
}

// --- P2-13: email validation requires a dotted domain --------------------------

func TestValidEmailRequiresDottedDomain(t *testing.T) {
	// mail.ParseAddress accepts a domain-less "a@b"; the dotted-domain rule rejects it.
	if validEmail("a@b") {
		t.Fatal("domain-less a@b should be rejected")
	}
	if validEmail("user@localhost") {
		t.Fatal("domain-less user@localhost should be rejected")
	}
	if !validEmail("a@example.com") {
		t.Fatal("normal address rejected")
	}
	if !validEmail("ana.b+tag@example.com") {
		t.Fatal("normal address rejected")
	}
}

// --- P2-16: password change with no session id asks for a refresh --------------

func TestChangePasswordEmptySessionIDAsksRefresh(t *testing.T) {
	e := newEnv(t)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "sid@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	u, _ := e.store.UserByEmail("sid@example.com")
	// A token with no SessionID (the legacy shape) can't identify which refresh token
	// to keep, so the handler refuses with 401 rather than signing this session out.
	legacy := e.s.signer.Sign(Claims{Subject: u.ID, DeviceKind: "web",
		IssuedAt: time.Now().Unix(), ExpiresAt: time.Now().Add(time.Hour).Unix()})
	e.call("PATCH", "/me", legacy, map[string]any{"currentPassword": "hunter2hunter2", "newPassword": "brand-new-password"}, 401)
	// Nothing was revoked or changed: the session's refresh token still works and the
	// old password still signs in.
	renewed := e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": reg["refreshToken"]}, 200)
	e.call("POST", "/auth/login", "", map[string]any{"email": "sid@example.com", "password": "hunter2hunter2"}, 200)
	// With a session-id-bearing token the change succeeds and keeps this session.
	e.call("PATCH", "/me", renewed["accessToken"].(string), map[string]any{"currentPassword": "hunter2hunter2", "newPassword": "brand-new-password"}, 200)
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": renewed["refreshToken"]}, 200)
}

// --- P2-20: localAddrs migration keys on SchemaVersion, not a substring --------

func TestSchemaVersionMigration(t *testing.T) {
	path := filepath.Join(t.TempDir(), "test.db")
	store, err := OpenStore(path)
	if err != nil {
		t.Fatal(err)
	}
	// A legacy record (no schemaVersion field => version 0) that also stored addresses.
	legacy := `{"id":"pc-old","userId":"u1","name":"Desk","localAddrs":["203.0.113.5:38711"],"createdAt":"2026-01-01T00:00:00Z","lastSeenAt":"2026-01-01T00:00:00Z"}`
	// A legacy record with NO stored addresses. The old substring heuristic only fired
	// on the literal `"localAddrs"`, so it left this untouched and it stayed version 0;
	// keying on SchemaVersion migrates every pre-versioning record exactly once.
	legacyBare := `{"id":"pc-bare","userId":"u1","name":"Bare","createdAt":"2026-01-01T00:00:00Z","lastSeenAt":"2026-01-01T00:00:00Z"}`
	if err := store.db.Update(func(tx *bolt.Tx) error {
		if err := tx.Bucket(bucketPCs).Put([]byte("pc-old"), []byte(legacy)); err != nil {
			return err
		}
		return tx.Bucket(bucketPCs).Put([]byte("pc-bare"), []byte(legacyBare))
	}); err != nil {
		t.Fatal(err)
	}
	store.Close()

	store, err = OpenStore(path) // runs scrubStoredAddrs
	if err != nil {
		t.Fatal(err)
	}
	defer store.Close()
	if err := store.db.View(func(tx *bolt.Tx) error {
		old := tx.Bucket(bucketPCs).Get([]byte("pc-old"))
		if bytes.Contains(old, []byte("203.0.113.5")) {
			t.Fatalf("legacy address not scrubbed: %s", old)
		}
		if !bytes.Contains(old, []byte(`"schemaVersion":1`)) {
			t.Fatalf("legacy record with addresses not migrated: %s", old)
		}
		// The bare legacy record must also be migrated — the substring heuristic would
		// have skipped it (no `"localAddrs"`), leaving it at version 0 and re-checking
		// it on every boot forever.
		bare := tx.Bucket(bucketPCs).Get([]byte("pc-bare"))
		if !bytes.Contains(bare, []byte(`"schemaVersion":1`)) {
			t.Fatalf("bare legacy record not migrated (substring heuristic skips it): %s", bare)
		}
		return nil
	}); err != nil {
		t.Fatal(err)
	}
}

// --- P2-6: shutdown wakes parked long-pollers ----------------------------------

func TestHubCloseWakesWaiters(t *testing.T) {
	h := NewHub()
	results := make(chan []PCEvent, 1)
	go func() { results <- h.WaitEvents("pc-1", 30*time.Second, nil) }()
	// Let the waiter park, then Close: it must return promptly, not after 30 s.
	time.Sleep(100 * time.Millisecond)
	h.Close()
	select {
	case <-results:
	case <-time.After(2 * time.Second):
		t.Fatal("Hub.Close did not wake the parked long-poller")
	}
	// Close is idempotent.
	h.Close()
}
