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
	var wg sync.WaitGroup
	for range workers {
		wg.Add(1)
		go func() {
			defer wg.Done()
			<-start
			code, _, _ := e.status("POST", "/auth/refresh", "", map[string]any{"refreshToken": refresh})
			switch code {
			case 200:
				okCount.Add(1)
			case 401:
				failCount.Add(1)
			default:
				t.Errorf("unexpected status %d", code)
			}
		}()
	}
	close(start)
	wg.Wait()

	if okCount.Load() != 1 || failCount.Load() != workers-1 {
		t.Fatalf("concurrent refresh got %d ok and %d 401, want 1 ok and %d 401",
			okCount.Load(), failCount.Load(), workers-1)
	}
}

func TestConcurrentRefreshAndChangePassword(t *testing.T) {
	e := newEnv(t)
	reg := e.call("POST", "/auth/register", "", map[string]any{
		"email": "race-pw-refresh@example.com", "password": "hunter2hunter2", "deviceKind": "web",
	}, 201)
	userID := reg["user"].(map[string]any)["id"].(string)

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
			_, _, rotErr = e.store.RotateRefreshToken(sha256Hex(oldRefresh), sha256Hex(newRefresh), now, time.Hour)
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
