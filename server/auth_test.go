package main

import (
	"crypto/hmac"
	"crypto/sha256"
	"encoding/base64"
	"encoding/json"
	"strings"
	"testing"
	"time"
)

func testSigner() *TokenSigner {
	return &TokenSigner{key: []byte("r34-1B-test-signing-key-0123456789")}
}

// manualToken builds a token signed with s.key but carrying the given alg/typ
// header, so the header assertions in Verify can be exercised directly.
func manualToken(t *testing.T, s *TokenSigner, c Claims, alg, typ string) string {
	t.Helper()
	header := base64.RawURLEncoding.EncodeToString([]byte(`{"alg":"` + alg + `","typ":"` + typ + `"}`))
	body, err := json.Marshal(c)
	if err != nil {
		t.Fatal(err)
	}
	payload := header + "." + base64.RawURLEncoding.EncodeToString(body)
	mac := hmac.New(sha256.New, s.key)
	mac.Write([]byte(payload))
	return payload + "." + base64.RawURLEncoding.EncodeToString(mac.Sum(nil))
}

func validClaims(now time.Time) Claims {
	return Claims{
		Subject:    "u-1",
		DeviceKind: "web",
		DeviceID:   "d-1",
		IssuedAt:   now.Unix(),
		ExpiresAt:  now.Add(time.Hour).Unix(),
	}
}

func TestVerifyRejectsNoneAlg(t *testing.T) {
	s := testSigner()
	tok := manualToken(t, s, validClaims(time.Now()), "none", "JWT")
	if _, err := s.Verify(tok, time.Now()); err == nil {
		t.Fatal("alg=none token accepted")
	}
}

func TestVerifyRejectsWrongTyp(t *testing.T) {
	s := testSigner()
	tok := manualToken(t, s, validClaims(time.Now()), "HS256", "access")
	if _, err := s.Verify(tok, time.Now()); err == nil {
		t.Fatal("wrong typ token accepted")
	}
}

func TestVerifyRejectsNotYetValid(t *testing.T) {
	s := testSigner()
	now := time.Now()
	c := validClaims(now)
	c.NotBefore = now.Add(time.Hour).Unix()
	tok := manualToken(t, s, c, "HS256", "JWT")
	if _, err := s.Verify(tok, now); err == nil {
		t.Fatal("nbf-future token accepted")
	}
}

func TestVerifyRejectsMissingExpiry(t *testing.T) {
	s := testSigner()
	c := validClaims(time.Now())
	c.ExpiresAt = 0
	tok := manualToken(t, s, c, "HS256", "JWT")
	if _, err := s.Verify(tok, time.Now()); err == nil {
		t.Fatal("exp=0 token accepted")
	}
}

func TestVerifyAcceptsValidToken(t *testing.T) {
	s := testSigner()
	now := time.Now()
	tok := manualToken(t, s, validClaims(now), "HS256", "JWT")
	claims, err := s.Verify(tok, now)
	if err != nil {
		t.Fatalf("valid token rejected: %v", err)
	}
	if claims.Subject != "u-1" {
		t.Fatalf("unexpected subject %q", claims.Subject)
	}
}

// VerifyPassword rejects out-of-bounds / malformed argon2id parameters.
func TestVerifyPasswordRejectsBadParameters(t *testing.T) {
	salt := strings.Repeat("A", 22) // 16 zero bytes, raw std base64
	key := strings.Repeat("A", 43)  // 32 zero bytes, raw std base64
	mk := func(tv, mv, pv, sl, kl string) string {
		return "argon2id$" + tv + "$" + mv + "$" + pv + "$" + sl + "$" + kl
	}
	cases := map[string]string{
		"t=0":         mk("0", "65536", "2", salt, key),
		"m too large": mk("2", "999999999", "2", salt, key),
		"t non-digit": mk("2abc", "65536", "2", salt, key),
		"short salt":  mk("2", "65536", "2", strings.Repeat("A", 6), key),
		"short key":   mk("2", "65536", "2", salt, strings.Repeat("A", 12)),
		"p=0":         mk("2", "65536", "0", salt, key),
	}
	for name, encoded := range cases {
		if VerifyPassword(encoded, "hunter2hunter2") {
			t.Fatalf("%s: malformed hash accepted", name)
		}
	}
}

func TestVerifyPasswordRoundtrip(t *testing.T) {
	h, err := HashPassword("hunter2hunter2")
	if err != nil {
		t.Fatal(err)
	}
	if !VerifyPassword(h, "hunter2hunter2") {
		t.Fatal("correct password rejected")
	}
	if VerifyPassword(h, "wrong-password") {
		t.Fatal("wrong password accepted")
	}
}
