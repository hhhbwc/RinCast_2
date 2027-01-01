package main

import (
	"encoding/json"
	"errors"
	"sync"
	"testing"
	"time"

	bolt "go.etcd.io/bbolt"
)

func TestLogoutRevokesGraceCacheAndTombstone(t *testing.T) {
	e := newEnv(t)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "sec1-logout@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	t1 := reg["refreshToken"].(string)

	// Rotate T1 -> (A2, T2); T1 is now tombstoned and cached in graceCache.
	rot := e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": t1}, 200)
	t2 := rot["refreshToken"].(string)

	// Logout with T2 inside the grace window.
	e.call("POST", "/auth/logout", "", map[string]any{"refreshToken": t2}, 200)

	// Replaying T1 immediately must NOT hit graceCache or resurrect the session.
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": t1}, 401)
	// Replaying T2 must also fail.
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": t2}, 401)
}

func TestLogoutResistsGraceReplayAfterCacheEviction(t *testing.T) {
	e := newEnv(t)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "sec1-evict@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	t1 := reg["refreshToken"].(string)

	rot := e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": t1}, 200)
	t2 := rot["refreshToken"].(string)

	// Simulate partial/legacy state where only T2 was deleted from the store (e.g. direct
	// DeleteRefreshToken) and graceCache was cleared (e.g. server restart): RotateRefreshToken
	// must still reject T1 because its SuccessorHash no longer exists.
	if err := e.store.DeleteRefreshToken(sha256Hex(t2)); err != nil {
		t.Fatal(err)
	}
	e.s.graceMu.Lock()
	e.s.graceCache = map[string]*refreshGraceEntry{}
	e.s.graceMu.Unlock()

	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": t1}, 401)
}

func TestPasswordChangeAndDeleteDeviceEvictGraceCache(t *testing.T) {
	e := newEnv(t)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "sec1-pw@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	webRefresh := reg["refreshToken"].(string)
	// Refresh web session so Claims.SessionID is populated for password change.
	webRot := e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": webRefresh}, 200)
	webAccess := webRot["accessToken"].(string)

	// Sign in a second session and rotate it so its predecessor sits in graceCache.
	login2 := e.call("POST", "/auth/login", "", map[string]any{
		"email": "sec1-pw@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 200)
	otherT1 := login2["refreshToken"].(string)
	otherRot := e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": otherT1}, 200)
	otherT2 := otherRot["refreshToken"].(string)

	// Changing password from webAccess must revoke the other session AND evict its graceCache.
	e.call("PATCH", "/me", webAccess, map[string]any{
		"currentPassword": "hunter2hunter2",
		"newPassword":     "newpass999999",
	}, 200)
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": otherT1}, 401)
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": otherT2}, 401)

	// Exercise the store-level grace check directly (tombstone present, successor deleted or consumed).
	login3 := e.call("POST", "/auth/login", "", map[string]any{
		"email": "sec1-pw@example.com", "password": "newpass999999", "deviceKind": "web",
	}, 200)
	t0 := login3["refreshToken"].(string)
	now := time.Now()
	_, _, err := e.store.RotateRefreshToken(sha256Hex(t0), sha256Hex(randomToken(32)),
		now, refreshTokenTTL, time.Minute)
	if err != nil {
		t.Fatalf("first rotation failed: %v", err)
	}
	t1Raw := randomToken(32)
	_, _, err = e.store.RotateRefreshToken(sha256Hex(t0), sha256Hex(t1Raw),
		now.Add(time.Second), refreshTokenTTL, time.Minute)
	if err != nil {
		t.Fatalf("grace retry with live successor failed: %v", err)
	}
	// Advance chain to t1 -> t2 so t1 is now a consumed tombstone (not live).
	t2Raw := randomToken(32)
	_, _, err = e.store.RotateRefreshToken(sha256Hex(t1Raw), sha256Hex(t2Raw),
		now.Add(2*time.Second), refreshTokenTTL, time.Minute)
	if err != nil {
		t.Fatalf("second rotation failed: %v", err)
	}
	// Replaying t0 inside grace must fail because its successor t1 is already consumed.
	if _, _, err := e.store.RotateRefreshToken(sha256Hex(t0), sha256Hex(randomToken(32)),
		now.Add(3*time.Second), refreshTokenTTL, time.Minute); !errors.Is(err, errNotFound) {
		t.Fatalf("expected errNotFound replaying t0 after successor t1 was consumed, got %v", err)
	}
	// Delete t2 and verify replaying t1 tombstone inside grace also fails with errNotFound.
	if err := e.store.DeleteRefreshToken(sha256Hex(t2Raw)); err != nil {
		t.Fatal(err)
	}
	if _, _, err := e.store.RotateRefreshToken(sha256Hex(t1Raw), sha256Hex(randomToken(32)),
		now.Add(4*time.Second), refreshTokenTTL, time.Minute); !errors.Is(err, errNotFound) {
		t.Fatalf("expected errNotFound replaying t1 after successor t2 was deleted, got %v", err)
	}
	// Cross-user successor mismatch must also fail closed inside grace.
	otherUser := &User{ID: randomID(), Email: "other-succ@example.com", Name: "Other", PasswordHash: "x", CreatedAt: now}
	if err := e.store.CreateUser(otherUser, 0); err != nil {
		t.Fatal(err)
	}
	tCross0 := randomToken(32)
	tCross1 := randomToken(32)
	if err := e.store.PutRefreshToken(sha256Hex(tCross1), &RefreshToken{
		UserID: otherUser.ID, SessionID: "s-cross", DeviceKind: "web",
		CreatedAt: now, ExpiresAt: now.Add(refreshTokenTTL), LastUsedAt: now,
	}); err != nil {
		t.Fatal(err)
	}
	if err := e.store.PutRefreshToken(sha256Hex(tCross0), &RefreshToken{
		UserID: login3["user"].(map[string]any)["id"].(string), SessionID: "s-cross", DeviceKind: "web",
		CreatedAt: now, ExpiresAt: now.Add(refreshTokenTTL), LastUsedAt: now,
		ConsumedAt: now, SuccessorHash: sha256Hex(tCross1),
	}); err != nil {
		t.Fatal(err)
	}
	if _, _, err := e.store.RotateRefreshToken(sha256Hex(tCross0), sha256Hex(randomToken(32)),
		now.Add(time.Second), refreshTokenTTL, time.Minute); !errors.Is(err, errNotFound) {
		t.Fatalf("expected errNotFound for cross-user successor during grace, got %v", err)
	}
}

func TestDeletePCAndHeadsetAndAccountEvictGraceCache(t *testing.T) {
	e := newEnv(t)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "sec1-devices@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	webAccess := reg["accessToken"].(string)
	webT1 := reg["refreshToken"].(string)
	webRot := e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": webT1}, 200)
	webT2 := webRot["refreshToken"].(string)
	webAccess = webRot["accessToken"].(string)
	userID := reg["user"].(map[string]any)["id"].(string)

	// PC session: rotate so pcT1 sits in graceCache, then DELETE /pcs/{id}.
	pcLogin := e.call("POST", "/auth/login", "", map[string]any{
		"email": "sec1-devices@example.com", "password": "hunter2hunter2",
		"deviceKind": "pc", "deviceId": "pc-sec1", "deviceName": "PC-SEC1",
	}, 200)
	pcT1 := pcLogin["refreshToken"].(string)
	pcRot := e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": pcT1}, 200)
	pcT2 := pcRot["refreshToken"].(string)
	e.call("DELETE", "/pcs/pc-sec1", webAccess, nil, 200)
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": pcT1}, 401)
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": pcT2}, 401)

	// Headset session: link headset, rotate so hsT1 sits in graceCache, then DELETE /headsets/{id}.
	u, err := e.store.UserByID(userID)
	if err != nil {
		t.Fatal(err)
	}
	now := time.Now().UTC()
	if err := e.store.AddHeadset(&Headset{
		ID: "hs-sec1", UserID: userID, Name: "HS-SEC1", Model: "Q3", CreatedAt: now, LastSeenAt: now,
	}, maxHeadsetsPerUser); err != nil {
		t.Fatal(err)
	}
	hsTok, err := e.s.issueTokens(u, "headset", "hs-sec1", "HS-SEC1")
	if err != nil {
		t.Fatal(err)
	}
	hsT1 := hsTok.RefreshToken
	hsRot := e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": hsT1}, 200)
	hsT2 := hsRot["refreshToken"].(string)
	e.call("DELETE", "/headsets/hs-sec1", webAccess, nil, 200)
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": hsT1}, 401)
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": hsT2}, 401)

	// Account deletion: webT1 is still in graceCache for the live web session.
	e.call("DELETE", "/me", webAccess, map[string]any{"password": "hunter2hunter2"}, 200)
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": webT1}, 401)
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": webT2}, 401)
}

func TestLegacyEmptySessionIDBackfillAndLogoutChain(t *testing.T) {
	e := newEnv(t)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "sec1-legacy@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	userID := reg["user"].(map[string]any)["id"].(string)
	now := time.Now().UTC()

	// 1. Rotating a legacy live token with empty SessionID must backfill SessionID on the tombstone.
	legacyLive := randomToken(32)
	if err := e.store.PutRefreshToken(sha256Hex(legacyLive), &RefreshToken{
		UserID: userID, SessionID: "", DeviceKind: "web",
		CreatedAt: now, ExpiresAt: now.Add(refreshTokenTTL), LastUsedAt: now,
	}); err != nil {
		t.Fatal(err)
	}
	_, rotatedTok, err := e.store.RotateRefreshToken(sha256Hex(legacyLive), sha256Hex(randomToken(32)),
		now, refreshTokenTTL, time.Minute)
	if err != nil {
		t.Fatalf("RotateRefreshToken on legacy live token failed: %v", err)
	}
	if rotatedTok.SessionID == "" {
		t.Fatal("expected rotated token to receive a non-empty SessionID")
	}
	tomb, err := e.store.RefreshTokenByHash(sha256Hex(legacyLive))
	if err != nil {
		t.Fatalf("expected legacy tombstone to remain: %v", err)
	}
	if tomb.SessionID != rotatedTok.SessionID {
		t.Fatalf("expected tombstone SessionID backfilled to %q, got %q", rotatedTok.SessionID, tomb.SessionID)
	}

	// 2. Logging out with a legacy empty-SessionID tombstone follows SuccessorHash and revokes the whole family.
	t0 := randomToken(32)
	t1 := randomToken(32)
	t2 := randomToken(32)
	famID := "legacy-fam-1"
	if err := e.store.PutRefreshToken(sha256Hex(t2), &RefreshToken{
		UserID: userID, SessionID: famID, DeviceKind: "web",
		CreatedAt: now, ExpiresAt: now.Add(refreshTokenTTL), LastUsedAt: now,
	}); err != nil {
		t.Fatal(err)
	}
	if err := e.store.PutRefreshToken(sha256Hex(t1), &RefreshToken{
		UserID: userID, SessionID: famID, DeviceKind: "web",
		CreatedAt: now, ExpiresAt: now.Add(refreshTokenTTL), LastUsedAt: now,
		ConsumedAt: now, SuccessorHash: sha256Hex(t2),
	}); err != nil {
		t.Fatal(err)
	}
	if err := e.store.PutRefreshToken(sha256Hex(t0), &RefreshToken{
		UserID: userID, SessionID: "", DeviceKind: "web",
		CreatedAt: now, ExpiresAt: now.Add(refreshTokenTTL), LastUsedAt: now,
		ConsumedAt: now, SuccessorHash: sha256Hex(t1),
	}); err != nil {
		t.Fatal(err)
	}
	// Put t1->t2 into graceCache too to confirm returned sessionID evicts it.
	e.s.gracePut(sha256Hex(t1), sha256Hex(t2), &RefreshToken{
		UserID: userID, SessionID: famID, DeviceKind: "web",
	}, &tokenResponse{RefreshToken: t2}, now.Add(time.Minute), e.s.graceGeneration())

	e.call("POST", "/auth/logout", "", map[string]any{"refreshToken": t0}, 200)
	for _, tok := range []string{t0, t1, t2} {
		if _, err := e.store.RefreshTokenByHash(sha256Hex(tok)); !errors.Is(err, errNotFound) {
			t.Fatalf("expected token revoked after legacy chain logout, got %v", err)
		}
		e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": tok}, 401)
	}
	if e.s.graceGet(sha256Hex(t1), now) != nil {
		t.Fatal("expected graceCache entry for successor family evicted on legacy logout")
	}

	// 3. Cycle guard: cyclic legacy empty-SessionID chain terminates and removes both nodes.
	c1 := randomToken(32)
	c2 := randomToken(32)
	if err := e.store.PutRefreshToken(sha256Hex(c1), &RefreshToken{
		UserID: userID, SessionID: "", DeviceKind: "web",
		CreatedAt: now, ExpiresAt: now.Add(refreshTokenTTL), LastUsedAt: now,
		ConsumedAt: now, SuccessorHash: sha256Hex(c2),
	}); err != nil {
		t.Fatal(err)
	}
	if err := e.store.PutRefreshToken(sha256Hex(c2), &RefreshToken{
		UserID: userID, SessionID: "", DeviceKind: "web",
		CreatedAt: now, ExpiresAt: now.Add(refreshTokenTTL), LastUsedAt: now,
		ConsumedAt: now, SuccessorHash: sha256Hex(c1),
	}); err != nil {
		t.Fatal(err)
	}
	if _, _, _, err := e.store.RevokeRefreshTokenFamily(sha256Hex(c1)); err != nil {
		t.Fatalf("cyclic legacy revoke failed: %v", err)
	}
	for _, tok := range []string{c1, c2} {
		if _, err := e.store.RefreshTokenByHash(sha256Hex(tok)); !errors.Is(err, errNotFound) {
			t.Fatalf("expected cyclic token removed, got %v", err)
		}
	}
}

func TestGraceGenPreventsStaleReinsertAfterEvict(t *testing.T) {
	e := newEnv(t)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "sec1-gen@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	userID := reg["user"].(map[string]any)["id"].(string)
	t1 := reg["refreshToken"].(string)
	oldHash := sha256Hex(t1)
	t2 := randomToken(32)
	newHash := sha256Hex(t2)
	now := time.Now()

	// Snapshot generation before RotateRefreshToken, simulating handleRefresh.
	staleGen := e.s.graceGeneration()
	_, newTok, err := e.store.RotateRefreshToken(oldHash, newHash, now, refreshTokenTTL, time.Minute)
	if err != nil {
		t.Fatal(err)
	}
	// Concurrent logout evicts (and bumps graceGen) before handleRefresh calls gracePut.
	e.s.graceEvictSession(userID, newTok.SessionID, newHash)
	e.s.gracePut(oldHash, newHash, newTok, &tokenResponse{RefreshToken: t2}, now.Add(time.Minute), staleGen)
	if e.s.graceGet(oldHash, now) != nil {
		t.Fatal("stale gracePut after graceEvictSession must not re-insert entry")
	}

	// Verify fresh generation inserts, and graceEvictUser / graceEvictDevice both bump graceGen.
	gen2 := e.s.graceGeneration()
	e.s.gracePut(oldHash, newHash, newTok, &tokenResponse{RefreshToken: t2}, now.Add(time.Minute), gen2)
	if e.s.graceGet(oldHash, now) == nil {
		t.Fatal("fresh gracePut with matching generation must insert entry")
	}
	e.s.graceEvictUser(userID, "")
	e.s.gracePut(oldHash, newHash, newTok, &tokenResponse{RefreshToken: t2}, now.Add(time.Minute), gen2)
	if e.s.graceGet(oldHash, now) != nil {
		t.Fatal("stale gracePut after graceEvictUser must not re-insert entry")
	}

	gen3 := e.s.graceGeneration()
	e.s.graceEvictDevice(userID, "dev-x")
	e.s.gracePut(oldHash, newHash, newTok, &tokenResponse{RefreshToken: t2}, now.Add(time.Minute), gen3)
	if e.s.graceGet(oldHash, now) != nil {
		t.Fatal("stale gracePut after graceEvictDevice must not re-insert entry")
	}
}

func TestLegacyGraceAdoptsSuccessorSessionIDAndReuseEvictsGrace(t *testing.T) {
	e := newEnv(t)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "sec1-adopt@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	userID := reg["user"].(map[string]any)["id"].(string)
	now := time.Now()

	// P2-A: legacy consumed tombstone (SessionID="") pointing to live successor ("fam-1").
	t0, t1 := randomToken(32), randomToken(32)
	if err := e.store.db.Update(func(tx *bolt.Tx) error {
		if err := putRefreshTokenTx(tx, sha256Hex(t0), &RefreshToken{
			UserID: userID, SessionID: "", DeviceKind: "web",
			CreatedAt: now.Add(-time.Minute), ExpiresAt: now.Add(time.Hour),
			ConsumedAt: now.Add(-2 * time.Second), SuccessorHash: sha256Hex(t1),
		}); err != nil {
			return err
		}
		return putRefreshTokenTx(tx, sha256Hex(t1), &RefreshToken{
			UserID: userID, SessionID: "fam-1", DeviceKind: "web",
			CreatedAt: now.Add(-2 * time.Second), ExpiresAt: now.Add(time.Hour),
		})
	}); err != nil {
		t.Fatal(err)
	}
	t2 := randomToken(32)
	_, tok2, err := e.store.RotateRefreshToken(sha256Hex(t0), sha256Hex(t2), now, refreshTokenTTL, time.Minute)
	if err != nil {
		t.Fatalf("grace replay of legacy t0 failed: %v", err)
	}
	if tok2.SessionID != "fam-1" {
		t.Fatalf("expected rotated successor to adopt fam-1, got %q", tok2.SessionID)
	}

	// P2-B: errTokenReused must evict graceCache for that session family.
	t3 := randomToken(32)
	oldHash := sha256Hex(t2)
	gen := e.s.graceGeneration()
	_, tok3, err := e.store.RotateRefreshToken(oldHash, sha256Hex(t3), now, refreshTokenTTL, time.Minute)
	if err != nil {
		t.Fatal(err)
	}
	e.s.gracePut(oldHash, sha256Hex(t3), tok3, &tokenResponse{RefreshToken: t3}, now.Add(time.Minute), gen)
	if e.s.graceGet(oldHash, now) == nil {
		t.Fatal("expected grace entry before reuse event")
	}
	// Backdate t0 past grace window so replaying t0 triggers errTokenReused for fam-1.
	if err := e.store.db.Update(func(tx *bolt.Tx) error {
		var rt RefreshToken
		if err := get(tx, bucketRefreshTokens, sha256Hex(t0), &rt); err != nil {
			return err
		}
		rt.ConsumedAt = now.Add(-2 * time.Hour)
		return put(tx, bucketRefreshTokens, sha256Hex(t0), &rt)
	}); err != nil {
		t.Fatal(err)
	}
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": t0}, 401)
	if e.s.graceGet(oldHash, now) != nil {
		t.Fatal("expected errTokenReused to evict graceCache for fam-1")
	}
}

// TestLegacyReuseAfterGraceRevokesChainAndEvictsGrace covers P2-1: a legacy
// tombstone with an empty SessionID replayed after the grace window must walk
// the SuccessorHash chain, delete every successor and the whole family of any
// chain member carrying a SessionID, and evict the matching grace-cache entries
// through the HTTP refresh path.
func TestLegacyReuseAfterGraceRevokesChainAndEvictsGrace(t *testing.T) {
	e := newEnv(t)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "sec1-reuse-chain@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	userID := reg["user"].(map[string]any)["id"].(string)
	now := time.Now()

	fam1, fam2 := "reuse-fam-1", "reuse-fam-2"
	t1, t2, t3, sibling, o1 := randomToken(32), randomToken(32), randomToken(32), randomToken(32), randomToken(32)

	if err := e.store.db.Update(func(tx *bolt.Tx) error {
		// Sibling device in the same fam-1 family: must be wiped together with the chain.
		if err := putRefreshTokenTx(tx, sha256Hex(sibling), &RefreshToken{
			UserID: userID, SessionID: fam1, DeviceKind: "web", DeviceID: "dev-sibling",
			CreatedAt: now, ExpiresAt: now.Add(time.Hour), LastUsedAt: now,
		}); err != nil {
			return err
		}
		if err := putRefreshTokenTx(tx, sha256Hex(t3), &RefreshToken{
			UserID: userID, SessionID: fam1, DeviceKind: "web",
			CreatedAt: now, ExpiresAt: now.Add(time.Hour), LastUsedAt: now,
		}); err != nil {
			return err
		}
		if err := putRefreshTokenTx(tx, sha256Hex(t2), &RefreshToken{
			UserID: userID, SessionID: fam1, DeviceKind: "web",
			CreatedAt: now, ExpiresAt: now.Add(time.Hour), LastUsedAt: now,
			SuccessorHash: sha256Hex(t3),
		}); err != nil {
			return err
		}
		// Legacy root: empty SessionID, consumed past the grace window.
		if err := putRefreshTokenTx(tx, sha256Hex(t1), &RefreshToken{
			UserID: userID, SessionID: "", DeviceKind: "web",
			CreatedAt: now, ExpiresAt: now.Add(time.Hour), LastUsedAt: now,
			ConsumedAt: now.Add(-2 * time.Hour), SuccessorHash: sha256Hex(t2),
		}); err != nil {
			return err
		}
		// Negative control: a different family must survive the fam-1 revocation.
		return putRefreshTokenTx(tx, sha256Hex(o1), &RefreshToken{
			UserID: userID, SessionID: fam2, DeviceKind: "web",
			CreatedAt: now, ExpiresAt: now.Add(time.Hour), LastUsedAt: now,
		})
	}); err != nil {
		t.Fatal(err)
	}

	gen := e.s.graceGeneration()
	// Grace entries for t2/t3 (fam-1) and the unrelated o1 (fam-2).
	e.s.gracePut(sha256Hex(t2), sha256Hex(t3), &RefreshToken{UserID: userID, SessionID: fam1},
		&tokenResponse{RefreshToken: t3}, now.Add(time.Minute), gen)
	e.s.gracePut(sha256Hex(t3), "", &RefreshToken{UserID: userID, SessionID: fam1},
		&tokenResponse{RefreshToken: t3}, now.Add(time.Minute), gen)
	e.s.gracePut(sha256Hex(o1), "", &RefreshToken{UserID: userID, SessionID: fam2},
		&tokenResponse{RefreshToken: o1}, now.Add(time.Minute), gen)

	// Replay the legacy root after grace: theft revocation through the HTTP path.
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": t1}, 401)

	for _, tok := range []string{t1, t2, t3, sibling} {
		if _, err := e.store.RefreshTokenByHash(sha256Hex(tok)); !errors.Is(err, errNotFound) {
			t.Fatalf("expected token %s revoked after legacy reuse replay, got %v", tok, err)
		}
	}
	if _, err := e.store.RefreshTokenByHash(sha256Hex(o1)); err != nil {
		t.Fatalf("unrelated fam-2 token must survive fam-1 revocation: %v", err)
	}
	if e.s.graceGet(sha256Hex(t2), now) != nil || e.s.graceGet(sha256Hex(t3), now) != nil {
		t.Fatal("expected fam-1 successor grace entries evicted after legacy reuse replay")
	}
	if e.s.graceGet(sha256Hex(o1), now) == nil {
		t.Fatal("unrelated fam-2 grace entry must not be evicted")
	}
	// Replaying t2/t3 themselves must no longer return the cached response.
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": t2}, 401)
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": t3}, 401)
}

// TestLegacyReuseAfterGraceDeletesAllEmptyChain covers P2-1 variant (b): a
// chain whose members all carry an empty SessionID is deleted end to end.
func TestLegacyReuseAfterGraceDeletesAllEmptyChain(t *testing.T) {
	e := newEnv(t)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "sec1-reuse-empty@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	userID := reg["user"].(map[string]any)["id"].(string)
	now := time.Now()
	t1, t2 := randomToken(32), randomToken(32)
	if err := e.store.db.Update(func(tx *bolt.Tx) error {
		if err := putRefreshTokenTx(tx, sha256Hex(t2), &RefreshToken{
			UserID: userID, SessionID: "", DeviceKind: "web",
			CreatedAt: now, ExpiresAt: now.Add(time.Hour), LastUsedAt: now,
		}); err != nil {
			return err
		}
		return putRefreshTokenTx(tx, sha256Hex(t1), &RefreshToken{
			UserID: userID, SessionID: "", DeviceKind: "web",
			CreatedAt: now, ExpiresAt: now.Add(time.Hour), LastUsedAt: now,
			ConsumedAt: now.Add(-2 * time.Hour), SuccessorHash: sha256Hex(t2),
		})
	}); err != nil {
		t.Fatal(err)
	}
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": t1}, 401)
	for _, tok := range []string{t1, t2} {
		if _, err := e.store.RefreshTokenByHash(sha256Hex(tok)); !errors.Is(err, errNotFound) {
			t.Fatalf("expected empty-chain token %s deleted, got %v", tok, err)
		}
	}
}

// TestLegacyReuseAfterGraceCycleDoesNotHang covers P2-1 variant (c): a cyclic
// legacy chain must terminate via the visited guard instead of looping forever.
func TestLegacyReuseAfterGraceCycleDoesNotHang(t *testing.T) {
	e := newEnv(t)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "sec1-reuse-cycle@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	userID := reg["user"].(map[string]any)["id"].(string)
	now := time.Now()
	c1, c2 := randomToken(32), randomToken(32)
	if err := e.store.db.Update(func(tx *bolt.Tx) error {
		if err := putRefreshTokenTx(tx, sha256Hex(c2), &RefreshToken{
			UserID: userID, SessionID: "", DeviceKind: "web",
			CreatedAt: now, ExpiresAt: now.Add(time.Hour), LastUsedAt: now,
			ConsumedAt: now.Add(-2 * time.Hour), SuccessorHash: sha256Hex(c1),
		}); err != nil {
			return err
		}
		return putRefreshTokenTx(tx, sha256Hex(c1), &RefreshToken{
			UserID: userID, SessionID: "", DeviceKind: "web",
			CreatedAt: now, ExpiresAt: now.Add(time.Hour), LastUsedAt: now,
			ConsumedAt: now.Add(-2 * time.Hour), SuccessorHash: sha256Hex(c2),
		})
	}); err != nil {
		t.Fatal(err)
	}
	if _, _, _, _, _, _, err := e.store.rotateRefreshToken(sha256Hex(c1), sha256Hex(randomToken(32)),
		now, refreshTokenTTL, time.Minute); !errors.Is(err, errTokenReused) {
		t.Fatalf("expected errTokenReused on cyclic legacy chain, got %v", err)
	}
	for _, tok := range []string{c1, c2} {
		if _, err := e.store.RefreshTokenByHash(sha256Hex(tok)); !errors.Is(err, errNotFound) {
			t.Fatalf("expected cyclic token %s removed, got %v", tok, err)
		}
	}
}

// TestLegacyChainReuseDoesNotTruncate (r33 P2-A): revoking families DURING the
// SuccessorHash walk used to delete chain nodes the walk had not reached yet, so
// the walk stopped on the missing successor and everything downstream (here t4 in
// famB) survived the theft revocation. The two-phase walk must wipe the full
// chain plus the off-chain famA sibling, leaving the unrelated famC alone.
func TestLegacyChainReuseDoesNotTruncate(t *testing.T) {
	e := newEnv(t)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "sec1-truncate@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	userID := reg["user"].(map[string]any)["id"].(string)
	now := time.Now()

	t1, t2, t3, t4, sibling, control := randomToken(32), randomToken(32), randomToken(32),
		randomToken(32), randomToken(32), randomToken(32)
	h1, h2, h3, h4 := sha256Hex(t1), sha256Hex(t2), sha256Hex(t3), sha256Hex(t4)
	if err := e.store.db.Update(func(tx *bolt.Tx) error {
		if err := putRefreshTokenTx(tx, sha256Hex(sibling), &RefreshToken{
			UserID: userID, SessionID: "famA", DeviceKind: "web",
			CreatedAt: now, ExpiresAt: now.Add(time.Hour), LastUsedAt: now,
		}); err != nil {
			return err
		}
		if err := putRefreshTokenTx(tx, h4, &RefreshToken{
			UserID: userID, SessionID: "famB", DeviceKind: "web",
			CreatedAt: now, ExpiresAt: now.Add(time.Hour), LastUsedAt: now,
		}); err != nil {
			return err
		}
		if err := putRefreshTokenTx(tx, h3, &RefreshToken{
			UserID: userID, SessionID: "famA", DeviceKind: "web",
			CreatedAt: now, ExpiresAt: now.Add(time.Hour), LastUsedAt: now,
			SuccessorHash: h4,
		}); err != nil {
			return err
		}
		if err := putRefreshTokenTx(tx, h2, &RefreshToken{
			UserID: userID, SessionID: "famA", DeviceKind: "web",
			CreatedAt: now, ExpiresAt: now.Add(time.Hour), LastUsedAt: now,
			SuccessorHash: h3,
		}); err != nil {
			return err
		}
		if err := putRefreshTokenTx(tx, sha256Hex(control), &RefreshToken{
			UserID: userID, SessionID: "famC", DeviceKind: "web",
			CreatedAt: now, ExpiresAt: now.Add(time.Hour), LastUsedAt: now,
		}); err != nil {
			return err
		}
		return putRefreshTokenTx(tx, h1, &RefreshToken{
			UserID: userID, SessionID: "", DeviceKind: "web",
			CreatedAt: now, ExpiresAt: now.Add(time.Hour), LastUsedAt: now,
			ConsumedAt: now.Add(-2 * time.Hour), SuccessorHash: h2,
		})
	}); err != nil {
		t.Fatal(err)
	}
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": t1}, 401)
	for _, tok := range []string{t1, t2, t3, t4, sibling} {
		if _, err := e.store.RefreshTokenByHash(sha256Hex(tok)); !errors.Is(err, errNotFound) {
			t.Fatalf("expected chain member %s revoked without truncation, got %v", sha256Hex(tok)[:8], err)
		}
	}
	if _, err := e.store.RefreshTokenByHash(sha256Hex(control)); err != nil {
		t.Fatalf("unrelated famC token must survive the famA/famB revocation: %v", err)
	}
}

// TestLogoutAllEmptyChainClearsGraceCache (r33 P2-B): logout used to key the
// eviction on the (empty) SessionID and the single logged-out hash, leaving the
// grace entry of the chain successor alive. The two-phase chain delete returns
// every deleted hash, so the successor's cached pair is gone too.
func TestLogoutAllEmptyChainClearsGraceCache(t *testing.T) {
	e := newEnv(t)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "sec1-allchain@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	userID := reg["user"].(map[string]any)["id"].(string)
	now := time.Now()
	t1, t2 := randomToken(32), randomToken(32)
	h1, h2 := sha256Hex(t1), sha256Hex(t2)
	if err := e.store.db.Update(func(tx *bolt.Tx) error {
		if err := putRefreshTokenTx(tx, h2, &RefreshToken{
			UserID: userID, SessionID: "", DeviceKind: "web",
			CreatedAt: now, ExpiresAt: now.Add(refreshTokenTTL), LastUsedAt: now,
		}); err != nil {
			return err
		}
		return putRefreshTokenTx(tx, h1, &RefreshToken{
			UserID: userID, SessionID: "", DeviceKind: "web",
			CreatedAt: now, ExpiresAt: now.Add(refreshTokenTTL), LastUsedAt: now,
			SuccessorHash: h2,
		})
	}); err != nil {
		t.Fatal(err)
	}
	gen := e.s.graceGeneration()
	e.s.gracePut(h2, "", &RefreshToken{UserID: userID, SessionID: ""},
		&tokenResponse{RefreshToken: t2}, now.Add(time.Hour), gen)
	if e.s.graceGet(h2, now) == nil {
		t.Fatal("fixture: grace entry expected before logout")
	}
	e.call("POST", "/auth/logout", "", map[string]any{"refreshToken": t1}, 200)
	if e.s.graceGet(h2, now) != nil {
		t.Fatal("grace entry keyed on the empty-chain successor must be evicted on logout")
	}
	for _, tok := range []string{t1, t2} {
		if _, err := e.store.RefreshTokenByHash(sha256Hex(tok)); !errors.Is(err, errNotFound) {
			t.Fatalf("expected empty-chain token deleted on logout, got %v", err)
		}
		e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": tok}, 401)
	}
}

// TestGraceWindowAnchoredToFirstRotation (r33 P2-C): rotateRefreshToken must
// report the deadline of the ORIGINAL window, so cached replays expire with it.
func TestGraceWindowAnchoredToFirstRotation(t *testing.T) {
	e := newEnv(t)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "sec1-anchor@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	userID := reg["user"].(map[string]any)["id"].(string)
	now := time.Now()
	grace := time.Minute
	t1, t2, t3 := randomToken(32), randomToken(32), randomToken(32)
	h1, h2 := sha256Hex(t1), sha256Hex(t2)
	if err := e.store.PutRefreshToken(h1, &RefreshToken{
		UserID: userID, SessionID: "fam-anchor", DeviceKind: "web",
		CreatedAt: now, ExpiresAt: now.Add(refreshTokenTTL), LastUsedAt: now,
	}); err != nil {
		t.Fatal(err)
	}
	_, _, _, _, _, exp1, err := e.store.rotateRefreshToken(h1, h2, now, refreshTokenTTL, grace)
	if err != nil {
		t.Fatal(err)
	}
	if !exp1.Equal(now.Add(grace)) {
		t.Fatalf("first rotation grace deadline = %v, want %v", exp1, now.Add(grace))
	}
	// Grace replay 30 s into the window: the deadline stays anchored at T0+grace.
	_, _, _, _, _, exp2, err := e.store.rotateRefreshToken(h1, sha256Hex(t3),
		now.Add(30*time.Second), refreshTokenTTL, grace)
	if err != nil {
		t.Fatalf("grace replay failed: %v", err)
	}
	if !exp2.Equal(now.Add(grace)) {
		t.Fatalf("replay must not extend the window: deadline = %v, want %v", exp2, now.Add(grace))
	}
}

// TestReplayAfterCacheClearCannotDoubleExtendWindow (r33 P2-C, real HTTP): after
// a cache reset, a replay inside the window re-caches at the original deadline;
// once that passes, the replay is theft again and must 401 — not a 200 from an
// entry cached as now+grace at replay time.
func TestReplayAfterCacheClearCannotDoubleExtendWindow(t *testing.T) {
	e := newEnvWith(t, func(cfg *Config) { cfg.RefreshGrace = 4 * time.Second }, false)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "sec1-2x@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	t1 := reg["refreshToken"].(string)
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": t1}, 200)
	e.s.graceMu.Lock()
	e.s.graceCache = map[string]*refreshGraceEntry{}
	e.s.graceMu.Unlock()
	time.Sleep(400 * time.Millisecond)
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": t1}, 200)
	// t=0.4 s now; the original window ends at 4.0 s, a now+grace entry would live
	// until 4.4 s. Check at 4.15 s: only the anchored deadline must have expired.
	time.Sleep(3750 * time.Millisecond)
	if resp := e.s.graceGet(sha256Hex(t1), time.Now()); resp != nil {
		t.Fatal("grace entry must expire at the original deadline, not 2x grace after a replay")
	}
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": t1}, 401)
}

// TestArgonSemSheds503AndRegisterPreChecksRunFirst (r33 P2-D): with every
// Argon2id slot busy, cheap rejections still answer first and a valid signup
// gets 503 server_busy with Retry-After instead of queueing unbounded hashes.
func TestArgonSemSheds503AndRegisterPreChecksRunFirst(t *testing.T) {
	e := newEnv(t)
	e.call("POST", "/auth/register", "", map[string]any{
		"email": "sec1-sem@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	t.Cleanup(func() {
		for {
			select {
			case <-e.s.argonSem:
			default:
				return
			}
		}
	})
	for i := 0; i < cap(e.s.argonSem); i++ {
		e.s.argonSem <- struct{}{}
	}
	if code, _, _ := e.status("POST", "/auth/register", "", map[string]any{
		"email": "sec1-sem@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}); code != 409 {
		t.Fatalf("duplicate email with full argonSem: got %d, want 409 before any hashing", code)
	}
	if code, _, _ := e.status("POST", "/auth/register", "", map[string]any{
		"email": "sec1-sem-b@example.com", "password": "hunter2hunter2",
		"deviceKind": "pc", "deviceId": "bad id\nwith junk",
	}); code != 400 {
		t.Fatalf("illegal device id charset: got %d, want 400", code)
	}
	code, hdr, _ := e.status("POST", "/auth/register", "", map[string]any{
		"email": "sec1-sem-c@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	})
	if code != 503 {
		t.Fatalf("full argonSem: got %d, want 503", code)
	}
	if hdr.Get("Retry-After") == "" {
		t.Fatal("503 server_busy must carry Retry-After")
	}
	<-e.s.argonSem
	if code, _, _ := e.status("POST", "/auth/register", "", map[string]any{
		"email": "sec1-sem-c@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}); code != 201 {
		t.Fatalf("after freeing a slot: got %d, want 201", code)
	}
}

// TestLegacySingleChainNodeSelfLoop (r33): a legacy record pointing at itself is
// deleted once and the walk terminates via the visited guard.
func TestLegacySingleChainNodeSelfLoop(t *testing.T) {
	e := newEnv(t)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "sec1-selfloop@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	userID := reg["user"].(map[string]any)["id"].(string)
	now := time.Now()
	t1 := randomToken(32)
	h1 := sha256Hex(t1)
	if err := e.store.PutRefreshToken(h1, &RefreshToken{
		UserID: userID, SessionID: "", DeviceKind: "web",
		CreatedAt: now, ExpiresAt: now.Add(refreshTokenTTL), LastUsedAt: now,
		ConsumedAt: now.Add(-2 * time.Hour), SuccessorHash: h1,
	}); err != nil {
		t.Fatal(err)
	}
	if _, _, _, err := e.store.RevokeRefreshTokenFamily(h1); err != nil {
		t.Fatalf("self-loop revoke failed: %v", err)
	}
	if _, err := e.store.RefreshTokenByHash(h1); !errors.Is(err, errNotFound) {
		t.Fatalf("self-referencing legacy node must be deleted, got %v", err)
	}
}

// TestConcurrentRefreshAndLogoutInterleave (r33 P2-B, real HTTP under -race):
// hammering refresh on session A while logging out session B must keep them
// independent — A's chain survives, B is dead, and nothing ever 500s.
func TestConcurrentRefreshAndLogoutInterleave(t *testing.T) {
	e := newEnv(t)
	regA := e.call("POST", "/auth/register", "", map[string]any{
		"email": "sec1-race@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	loginB := e.call("POST", "/auth/login", "", map[string]any{
		"email": "sec1-race@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 200)
	tokA, tokB := regA["refreshToken"].(string), loginB["refreshToken"].(string)

	var mu sync.Mutex
	lastA := tokA
	var wg sync.WaitGroup
	wg.Add(2)
	go func() {
		defer wg.Done()
		cur := tokA
		for i := 0; i < 25; i++ {
			code, _, body := e.status("POST", "/auth/refresh", "", map[string]any{"refreshToken": cur})
			if code != 200 {
				t.Errorf("session A refresh got %d while only B was being logged out", code)
				return
			}
			var tr map[string]any
			if err := json.Unmarshal(body, &tr); err != nil {
				t.Errorf("session A refresh body: %v", err)
				return
			}
			nt, _ := tr["refreshToken"].(string)
			if nt == "" {
				t.Error("session A refresh response lost its token")
				return
			}
			cur = nt
			mu.Lock()
			lastA = cur
			mu.Unlock()
		}
	}()
	go func() {
		defer wg.Done()
		for i := 0; i < 25; i++ {
			if code, _, _ := e.status("POST", "/auth/logout", "", map[string]any{"refreshToken": tokB}); code != 200 {
				t.Errorf("repeated logout of B got %d, want 200", code)
				return
			}
		}
	}()
	wg.Wait()

	mu.Lock()
	a := lastA
	mu.Unlock()
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": a}, 200)
	e.call("POST", "/auth/refresh", "", map[string]any{"refreshToken": tokB}, 401)
}
