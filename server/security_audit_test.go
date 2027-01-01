package main

import (
	"errors"
	"fmt"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

func TestDeviceKindScopesAndFailClosed(t *testing.T) {
	e := newEnv(t)
	regWeb := e.call("POST", "/auth/register", "", map[string]any{
		"email": "scope@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	webTok := regWeb["accessToken"].(string)
	userID := regWeb["user"].(map[string]any)["id"].(string)

	loginPC := e.call("POST", "/auth/login", "", map[string]any{
		"email": "scope@example.com", "password": "hunter2hunter2", "deviceKind": "pc", "deviceId": "pc-1",
	}, 200)
	pcTok := loginPC["accessToken"].(string)

	// Start a device link flow and verify both web and pc tokens can look up and approve.
	code1 := e.call("POST", "/device/code", "", map[string]any{"deviceId": "hs-1", "deviceName": "Quest"}, 200)
	userCode1 := code1["userCode"].(string)
	e.call("GET", "/device/lookup?code="+userCode1, webTok, nil, 200)
	e.call("GET", "/device/lookup?code="+userCode1, pcTok, nil, 200)
	e.call("POST", "/device/approve", pcTok, map[string]any{"userCode": userCode1}, 200)

	// Poll to get a real headset access token.
	hsTokResp := e.call("POST", "/device/token", "", map[string]any{"deviceCode": code1["deviceCode"]}, 200)
	hsTok := hsTokResp["accessToken"].(string)

	// Second device code for testing rejection of headset / empty / unknown kinds.
	code2 := e.call("POST", "/device/code", "", map[string]any{"deviceId": "hs-2", "deviceName": "Quest 2"}, 200)
	userCode2 := code2["userCode"].(string)

	now := time.Now()
	emptyKindTok := e.s.signer.Sign(Claims{
		Subject: userID, DeviceKind: "", DeviceID: "x", SessionID: "s1",
		IssuedAt: now.Unix(), ExpiresAt: now.Add(time.Hour).Unix(),
	})
	unknownKindTok := e.s.signer.Sign(Claims{
		Subject: userID, DeviceKind: "bot", DeviceID: "x", SessionID: "s2",
		IssuedAt: now.Unix(), ExpiresAt: now.Add(time.Hour).Unix(),
	})

	for name, tok := range map[string]string{
		"headset": hsTok,
		"empty":   emptyKindTok,
		"unknown": unknownKindTok,
	} {
		e.call("GET", "/device/lookup?code="+userCode2, tok, nil, 403)
		e.call("POST", "/device/approve", tok, map[string]any{"userCode": userCode2}, 403)
		e.call("PATCH", "/me", tok, map[string]any{"name": "Nope"}, 403)
		e.call("DELETE", "/me", tok, map[string]any{"password": "hunter2hunter2"}, 403)
		e.call("GET", "/me/export", tok, nil, 403)
		e.call("DELETE", "/pcs/pc-1", tok, nil, 403)
		e.call("DELETE", "/headsets/hs-1", tok, nil, 403)
		if name != "headset" {
			// Empty/unknown kinds must also fail closed on connect.
			e.call("POST", "/connect", tok, map[string]any{"pcId": "pc-1"}, 403)
		}
	}

	// PC tokens must also be rejected on all web-only account/device management routes and connect.
	e.call("PATCH", "/me", pcTok, map[string]any{"name": "Nope"}, 403)
	e.call("DELETE", "/me", pcTok, map[string]any{"password": "hunter2hunter2"}, 403)
	e.call("GET", "/me/export", pcTok, nil, 403)
	e.call("DELETE", "/pcs/pc-1", pcTok, nil, 403)
	e.call("DELETE", "/headsets/hs-1", pcTok, nil, 403)
	e.call("POST", "/connect", pcTok, map[string]any{"pcId": "pc-1"}, 403)

	// Web token can still approve code2.
	e.call("POST", "/device/approve", webTok, map[string]any{"userCode": userCode2}, 200)
}

func TestConcurrentRefreshTokenRotation(t *testing.T) {
	e := newEnv(t)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "race-refresh@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	refresh := reg["refreshToken"].(string)

	const workers = 8
	start := make(chan struct{})
	var okCount, failCount atomic.Int32
	tokens := make([]string, workers)
	var wg sync.WaitGroup
	for i := range workers {
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			<-start
			code, body, _ := e.callRaw("POST", "/auth/refresh", "", map[string]any{"refreshToken": refresh})
			switch code {
			case 200:
				okCount.Add(1)
				if rt, ok := body["refreshToken"].(string); ok {
					tokens[i] = rt
				}
			case 401:
				failCount.Add(1)
			default:
				t.Errorf("unexpected status %d", code)
			}
		}(i)
	}
	close(start)
	wg.Wait()

	// P1-5: inside the grace window an already-rotated token stays redeemable, so
	// concurrent presentations of one token (a duplicate in-flight refresh, two
	// threads, a resumed socket) all converge on a valid successor instead of the
	// pre-round-15 behaviour of 1 winner and 7 devices permanently signed out.
	// None of them may be a 401.
	if failCount.Load() != 0 {
		t.Fatalf("grace window should let concurrent refreshes converge; got %d 401s and %d 200s", failCount.Load(), okCount.Load())
	}
	if int(okCount.Load()) != workers {
		t.Fatalf("expected %d converged refreshes, got %d", workers, okCount.Load())
	}
	for i, rt := range tokens {
		if rt == "" {
			t.Fatalf("worker %d got no refresh token", i)
		}
	}
	// The session is still live: a successor returned by the grace path rotates
	// again, proving the concurrent rotations minted real tokens, not corruption.
	if code, _, _ := e.callRaw("POST", "/auth/refresh", "", map[string]any{"refreshToken": tokens[0]}); code != 200 {
		t.Fatalf("successor token from the grace path is not valid: status %d", code)
	}
}

func TestConcurrentRefreshAndChangePassword(t *testing.T) {
	e := newEnv(t)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "race-pw-refresh@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	userID := reg["user"].(map[string]any)["id"].(string)
	hsNow := time.Now().UTC()
	if err := e.store.AddHeadset(&Headset{ID: "hs-race", UserID: userID, Name: "HS Race", CreatedAt: hsNow, LastSeenAt: hsNow}, maxHeadsetsPerUser); err != nil {
		t.Fatal(err)
	}

	for i := range 10 {
		oldRefresh := fmt.Sprintf("old-refresh-%d", i)
		newRefresh := fmt.Sprintf("new-refresh-%d", i)
		now := time.Now()
		if err := e.store.PutRefreshToken(sha256Hex(oldRefresh), &RefreshToken{
			UserID:     userID,
			SessionID:  fmt.Sprintf("other-session-%d", i),
			DeviceKind: "headset",
			DeviceID:   "hs-race",
			CreatedAt:  now,
			ExpiresAt:  now.Add(time.Hour),
			LastUsedAt: now,
		}); err != nil {
			t.Fatal(err)
		}

		start := make(chan struct{})
		var rotErr, pwErr error
		var wg sync.WaitGroup
		wg.Add(2)
		go func() {
			defer wg.Done()
			<-start
			_, _, rotErr = e.store.RotateRefreshToken(sha256Hex(oldRefresh), sha256Hex(newRefresh), now, time.Hour, 0)
		}()
		go func() {
			defer wg.Done()
			<-start
			_, pwErr = e.store.ChangePassword(userID, "", fmt.Sprintf("hash-%d", i), "", now.Unix(), "keep-session")
		}()
		close(start)
		wg.Wait()

		if pwErr != nil {
			t.Fatalf("iter %d: ChangePassword failed: %v", i, pwErr)
		}
		// Regardless of serialization order:
		// - If ChangePassword ran first, RotateRefreshToken must fail (old token was revoked).
		// - If RotateRefreshToken ran first, ChangePassword ran right after and must have revoked newRefresh.
		// In BOTH cases, neither oldRefresh nor newRefresh may survive for other-session.
		tokens, err := e.store.RefreshTokensForUser(userID)
		if err != nil {
			t.Fatal(err)
		}
		for _, tok := range tokens {
			if tok.SessionID == fmt.Sprintf("other-session-%d", i) {
				t.Fatalf("iter %d: revoked session refresh token survived race (rotErr=%v)", i, rotErr)
			}
		}
	}
}

func TestConcurrentChangePasswordCAS(t *testing.T) {
	e := newEnv(t)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "race-pw-cas@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	userID := reg["user"].(map[string]any)["id"].(string)
	u, err := e.store.UserByID(userID)
	if err != nil {
		t.Fatal(err)
	}
	initialHash := u.PasswordHash

	// Simulate two concurrent requests that both passed checkPassword against initialHash.
	start := make(chan struct{})
	errs := make([]error, 2)
	var wg sync.WaitGroup
	for i := range 2 {
		wg.Add(1)
		go func(idx int) {
			defer wg.Done()
			<-start
			_, errs[idx] = e.store.ChangePassword(
				userID, initialHash, fmt.Sprintf("new-hash-%d", idx), "", time.Now().Unix(), "",
			)
		}(i)
	}
	close(start)
	wg.Wait()

	var okCount, conflictCount int
	for _, err := range errs {
		switch {
		case err == nil:
			okCount++
		case errors.Is(err, errPasswordMismatch):
			conflictCount++
		default:
			t.Fatalf("unexpected error: %v", err)
		}
	}
	if okCount != 1 || conflictCount != 1 {
		t.Fatalf("concurrent ChangePassword CAS got %d ok and %d conflict, want 1 and 1 (errs=%v)", okCount, conflictCount, errs)
	}
}

func TestUnlinkedHeadsetConnectRejectedAndDeviceClaimsEnforced(t *testing.T) {
	e := newEnv(t)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "dev-scope@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	webTok := reg["accessToken"].(string)
	userID := reg["user"].(map[string]any)["id"].(string)

	pc1Tok := e.call("POST", "/auth/login", "", map[string]any{
		"email": "dev-scope@example.com", "password": "hunter2hunter2", "deviceKind": "pc", "deviceId": "pc-1",
	}, 200)["accessToken"].(string)
	e.call("POST", "/pcs", pc1Tok, map[string]any{"id": "pc-1", "name": "PC 1"}, 200)
	e.call("POST", "/pcs", webTok, map[string]any{"id": "pc-2", "name": "PC 2"}, 200)

	// PC-1 cannot heartbeat or poll events for PC-2.
	e.call("POST", "/pcs/pc-2/heartbeat", pc1Tok, map[string]any{"busy": false}, 403)
	e.call("GET", "/pcs/pc-2/events?wait=0", pc1Tok, nil, 403)

	// Headset linked, then unlinked: authed rejects subsequent calls (including connect) with 401.
	now := time.Now().UTC()
	if err := e.store.AddHeadset(&Headset{ID: "hs-1", UserID: userID, Name: "Quest", CreatedAt: now, LastSeenAt: now}, maxHeadsetsPerUser); err != nil {
		t.Fatal(err)
	}
	hsTok := e.s.signer.Sign(Claims{
		Subject: userID, DeviceKind: "headset", DeviceID: "hs-1", SessionID: "s-hs",
		IssuedAt: now.Unix(), ExpiresAt: now.Add(time.Hour).Unix(),
	})
	e.call("DELETE", "/headsets/hs-1", webTok, nil, 200)
	e.call("POST", "/connect", hsTok, map[string]any{"pcId": "pc-1"}, 401)

	// Unlinked PC token is immediately rejected on authed routes.
	e.call("DELETE", "/pcs/pc-1", webTok, nil, 200)
	e.call("GET", "/pcs", pc1Tok, nil, 401)
}

func TestPartialEvictionPreservesActiveLimits(t *testing.T) {
	l := NewRateLimiter(1, time.Minute)
	l.buckets["victim"] = &bucket{tokens: 0, last: time.Now()}
	for i := range maxTrackedKeys - 1 {
		l.buckets[fmt.Sprintf("k-%d", i)] = &bucket{tokens: 1, last: time.Now().Add(time.Minute)}
	}
	l.Allow("incoming")
	if _, exists := l.buckets["victim"]; exists {
		t.Fatal("oldest bucket should have been evicted")
	}
	// evictLocked drops the oldest 10% (maxTrackedKeys/10) and Allow then inserts the
	// new key, so a healthy partial eviction leaves maxTrackedKeys*9/10+1 buckets.
	// Fail only when more than that 10% share was cleared (e.g. a full-map wipe).
	if len(l.buckets) < maxTrackedKeys*9/10 {
		t.Fatalf("eviction cleared too many buckets: %d", len(l.buckets))
	}

	b := NewLoginBackoff()
	b.fails["victim"] = &loginFailures{count: 10, until: time.Now().Add(10 * time.Minute), last: time.Now()}
	for i := range maxTrackedKeys - 1 {
		b.fails[fmt.Sprintf("f-%d", i)] = &loginFailures{count: 1, until: time.Now().Add(time.Hour), last: time.Now()}
	}
	b.Fail("new@example.com", "1.2.3.4")
	if _, exists := b.fails["victim"]; exists {
		t.Fatal("earliest-expiring backoff entry should have been evicted")
	}
}
