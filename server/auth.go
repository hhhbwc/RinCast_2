package main

import (
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"strconv"
	"strings"
	"time"

	"golang.org/x/crypto/argon2"
)

// --- Passwords (argon2id) -----------------------------------------------------

const (
	argonTime    = 2
	argonMemory  = 64 * 1024
	argonThreads = 2
	argonKeyLen  = 32
)

func HashPassword(password string) (string, error) {
	salt := make([]byte, 16)
	if _, err := rand.Read(salt); err != nil {
		return "", err
	}
	key := argon2.IDKey([]byte(password), salt, argonTime, argonMemory, argonThreads, argonKeyLen)
	return fmt.Sprintf("argon2id$%d$%d$%d$%s$%s", argonTime, argonMemory, argonThreads,
		base64.RawStdEncoding.EncodeToString(salt), base64.RawStdEncoding.EncodeToString(key)), nil
}

// argon2 parameter bounds (RI-22). Parameters are parsed strictly with
// strconv.ParseUint (whole string; no leading signs, whitespace or trailing
// garbage) and constrained so a damaged or malicious stored record cannot drive
// an OOM or CPU exhaustion attack:
//
//	t ∈ [1, 16], m (memory KiB) ∈ [1, 1 GiB], p ∈ [1, 16],
//	len(salt) ≥ 8, len(key) ∈ [16, 128].
//
// Parameter baselines follow RFC 9106 (§4) and the OWASP password hashing
// cheatsheet. Note that x/crypto/argon2 does not wipe its working memory on
// deallocation; treat that as a known limitation rather than a reason to relax
// these bounds.
const (
	argonMaxTime    = 16
	argonMaxMemory  = 1024 * 1024 // KiB, i.e. 1 GiB
	argonMaxThreads = 16
	argonMinSaltLen = 8
	argonMinKeyLen  = 16
	argonMaxKeyLen  = 128
)

func parseArgon2Param(s string, min, max uint64) (uint64, error) {
	v, err := strconv.ParseUint(s, 10, 64)
	if err != nil || v < min || v > max {
		return 0, errors.New("invalid argon2 parameter")
	}
	return v, nil
}

func VerifyPassword(encoded, password string) bool {
	parts := strings.Split(encoded, "$")
	if len(parts) != 6 || parts[0] != "argon2id" {
		return false
	}
	t, err := parseArgon2Param(parts[1], 1, argonMaxTime)
	if err != nil {
		return false
	}
	m, err := parseArgon2Param(parts[2], 1, argonMaxMemory)
	if err != nil {
		return false
	}
	p, err := parseArgon2Param(parts[3], 1, argonMaxThreads)
	if err != nil {
		return false
	}
	salt, err1 := base64.RawStdEncoding.DecodeString(parts[4])
	want, err2 := base64.RawStdEncoding.DecodeString(parts[5])
	if err1 != nil || err2 != nil || len(salt) < argonMinSaltLen ||
		len(want) < argonMinKeyLen || len(want) > argonMaxKeyLen {
		return false
	}
	got := argon2.IDKey([]byte(password), salt, uint32(t), uint32(m), uint8(p), uint32(len(want)))
	return subtle.ConstantTimeCompare(got, want) == 1
}

// --- Access tokens (compact HS256 JWT) ---------------------------------------

type Claims struct {
	Subject      string `json:"sub"`
	DeviceKind   string `json:"dk"`
	DeviceID     string `json:"did"`
	SessionID    string `json:"sid,omitempty"`
	TokenVersion int64  `json:"ver,omitempty"`
	Issuer       string `json:"iss,omitempty"`
	Audience     string `json:"aud,omitempty"`
	IssuedAt     int64  `json:"iat"`
	ExpiresAt    int64  `json:"exp"`
	NotBefore    int64  `json:"nbf,omitempty"`
}

type TokenSigner struct {
	key []byte
}

var errBadToken = errors.New("invalid token")

func (s *TokenSigner) Sign(c Claims) string {
	header := base64.RawURLEncoding.EncodeToString([]byte(`{"alg":"HS256","typ":"JWT"}`))
	body, _ := json.Marshal(c)
	payload := header + "." + base64.RawURLEncoding.EncodeToString(body)
	mac := hmac.New(sha256.New, s.key)
	mac.Write([]byte(payload))
	return payload + "." + base64.RawURLEncoding.EncodeToString(mac.Sum(nil))
}

func (s *TokenSigner) Verify(token string, now time.Time) (*Claims, error) {
	parts := strings.Split(token, ".")
	if len(parts) != 3 {
		return nil, errBadToken
	}
	mac := hmac.New(sha256.New, s.key)
	mac.Write([]byte(parts[0] + "." + parts[1]))
	sig, err := base64.RawURLEncoding.DecodeString(parts[2])
	if err != nil || !hmac.Equal(sig, mac.Sum(nil)) {
		return nil, errBadToken
	}

	// RI-04: pin the JWT header. Reject alg=none, non-HS256 algorithms and a
	// wrong typ before trusting the payload.
	var header struct {
		Alg string `json:"alg"`
		Typ string `json:"typ"`
	}
	rawHeader, err := base64.RawURLEncoding.DecodeString(parts[0])
	if err != nil {
		return nil, errBadToken
	}
	if err := json.Unmarshal(rawHeader, &header); err != nil {
		return nil, errBadToken
	}
	if header.Alg != "HS256" || header.Typ != "JWT" {
		return nil, errBadToken
	}

	body, err := base64.RawURLEncoding.DecodeString(parts[1])
	if err != nil {
		return nil, errBadToken
	}
	var c Claims
	if err := json.Unmarshal(body, &c); err != nil {
		return nil, errBadToken
	}
	if c.NotBefore > 0 && now.Unix() < c.NotBefore {
		return nil, errors.New("token not valid yet")
	}
	if c.ExpiresAt <= 0 || now.Unix() >= c.ExpiresAt {
		return nil, errors.New("token expired")
	}
	return &c, nil
}

// --- Helpers ---------------------------------------------------------------------

func randomToken(nBytes int) string {
	b := make([]byte, nBytes)
	if _, err := rand.Read(b); err != nil {
		panic(err)
	}
	return base64.RawURLEncoding.EncodeToString(b)
}

func randomID() string {
	b := make([]byte, 12)
	if _, err := rand.Read(b); err != nil {
		panic(err)
	}
	return hex.EncodeToString(b)
}

func sha256Hex(s string) string {
	sum := sha256.Sum256([]byte(s))
	return hex.EncodeToString(sum[:])
}

// User codes avoid ambiguous characters (0/O, 1/I/L) and read well aloud.
const userCodeAlphabet = "ABCDEFGHJKMNPQRSTUVWXYZ23456789"

func randomUserCode() string {
	// 248 is the largest multiple of len(userCodeAlphabet) (31) that fits in a
	// byte, so rejecting v >= 248 removes the modulo bias that int(v)%31 would
	// otherwise introduce (P2-2). The output format is unchanged.
	const rejectAt = 248
	out := make([]byte, 0, 9)
	b := make([]byte, 1)
	for i := 0; i < 8; i++ {
		if i == 4 {
			out = append(out, '-')
		}
		for {
			if _, err := rand.Read(b); err != nil {
				panic(err)
			}
			if b[0] < rejectAt {
				break
			}
		}
		out = append(out, userCodeAlphabet[int(b[0])%len(userCodeAlphabet)])
	}
	return string(out)
}

func normalizeUserCode(code string) string {
	code = strings.ToUpper(strings.TrimSpace(code))
	code = strings.ReplaceAll(code, " ", "")
	code = strings.ReplaceAll(code, "-", "")
	if len(code) == 8 {
		return code[:4] + "-" + code[4:]
	}
	return code
}
