package main

import (
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"net"
	"strconv"
	"sync"
	"time"
)

// Hub keeps the volatile state: device codes, PC presence, pending events and
// connect sessions. Nothing here needs to survive a restart; clients simply
// re-register.
type Hub struct {
	mu          sync.RWMutex
	deviceCodes map[string]*DeviceCode // by device code
	userCodes   map[string]string      // user code -> device code
	presence    map[string]*Presence   // by PC id
	sessions    map[string]*ConnectSession
	tokenKey    []byte
	done        chan struct{} // closed by Close so parked long-pollers wake on shutdown (P2-6)
	closeOnce   sync.Once
}

type DeviceCode struct {
	DeviceCode     string
	UserCode       string
	DeviceID       string
	DeviceName     string
	Model          string
	SourceIP       string // rate-limit key of the requester, for the per-source cap (P2-3)
	ExpiresAt      time.Time
	ApprovedUserID string
	Consumed       bool
	LastPoll       time.Time
}

type PCEvent struct {
	Type string         `json:"type"`
	Data map[string]any `json:"data"`
}

type Presence struct {
	LastSeen time.Time
	Busy     bool
	// Where the PC says it can be reached. Held in memory only, and dropped by
	// Sweep once the PC goes offline.
	LocalAddrs []string
	events     []PCEvent
	notify     chan struct{}
	dropped    bool
	// lastPersisted throttles how often a heartbeat writes LastSeenAt to disk, so
	// the hot path doesn't fsync under deviceMu on every beat (P1-7).
	lastPersisted time.Time
}

// EventWaiter holds a captured Presence reference created by PrepareWait so
// AwaitEvents can block without recreating a retired presence entry.
type EventWaiter struct {
	presence *Presence
}

type ConnectSession struct {
	ID          string
	UserID      string
	PCID        string
	HeadsetID   string
	HeadsetName string
	Secret      string
	CreatedAt   time.Time
	LastActive  time.Time
	// Per role (0 = pc, 1 = headset): addresses the rendezvous observed the side
	// sending from (one per IP family) and the addresses it reported itself (LAN,
	// IPv6, router port mappings). The peer gets both and punches toward all.
	Observed   [2][]string
	Candidates [2][]string
}

const (
	rolePC      = 0
	roleHeadset = 1

	maxDeviceCodes = 10000
	maxSessions    = 10000

	// maxDeviceCodesPerSource caps how many outstanding device codes one rate-limit
	// source can hold, so a single address can't churn the map and evict other
	// users' legitimate pending codes (P2-3).
	maxDeviceCodesPerSource = 5
)

// presenceTTL is how long a PC counts as online after it was last heard from.
const presenceTTL = 70 * time.Second

func NewHub() *Hub {
	key := make([]byte, 32)
	if _, err := rand.Read(key); err != nil {
		panic(err)
	}
	return &Hub{
		deviceCodes: map[string]*DeviceCode{},
		userCodes:   map[string]string{},
		presence:    map[string]*Presence{},
		sessions:    map[string]*ConnectSession{},
		tokenKey:    key,
		done:        make(chan struct{}),
	}
}

// Close wakes every parked long-poll waiter so shutdown does not have to wait for
// their deadlines to elapse (P2-6). Safe to call more than once.
func (h *Hub) Close() {
	h.closeOnce.Do(func() { close(h.done) })
}

// --- device codes ---

func (h *Hub) NewDeviceCode(deviceID, name, model, sourceIP string, ttl time.Duration) *DeviceCode {
	h.mu.Lock()
	defer h.mu.Unlock()
	now := time.Now()
	if len(h.deviceCodes) >= maxDeviceCodes {
		h.pruneDeviceCodesLocked(now)
	}
	// Bound how many outstanding codes one source holds before adding another, so a
	// single address can't fill the map and start evicting legitimate pending codes
	// belonging to everyone else (P2-3).
	h.pruneSourceDeviceCodesLocked(sourceIP, now)
	var userCode string
	found := false
	for attempts := 0; attempts < 1000; attempts++ {
		userCode = randomUserCode()
		if _, taken := h.userCodes[userCode]; !taken {
			found = true
			break
		}
		if attempts == 10 {
			h.pruneExpiredDeviceCodesLocked(now)
		}
	}
	if !found {
		// Fail closed instead of evicting a live flow's code (P2-3). Practically
		// unreachable at 31^8; the caller turns nil into a 503 "try again".
		return nil
	}
	dc := &DeviceCode{
		DeviceCode: randomToken(32),
		UserCode:   userCode,
		DeviceID:   deviceID,
		DeviceName: name,
		Model:      model,
		SourceIP:   sourceIP,
		ExpiresAt:  now.Add(ttl),
	}
	h.deviceCodes[dc.DeviceCode] = dc
	h.userCodes[userCode] = dc.DeviceCode
	cp := *dc
	return &cp
}

// pruneSourceDeviceCodesLocked retires a source's expired codes and then its
// oldest outstanding ones until fewer than maxDeviceCodesPerSource remain, so the
// new code stays inside the per-source cap. It only ever touches that source's own
// entries, never another user's pending code (P2-3).
func (h *Hub) pruneSourceDeviceCodesLocked(sourceIP string, now time.Time) {
	if sourceIP == "" {
		return
	}
	for k, dc := range h.deviceCodes {
		if dc.SourceIP == sourceIP && (dc.Consumed || now.After(dc.ExpiresAt)) {
			if h.userCodes[dc.UserCode] == k {
				delete(h.userCodes, dc.UserCode)
			}
			delete(h.deviceCodes, k)
		}
	}
	for {
		count := 0
		oldestKey := ""
		var oldestExp time.Time
		for k, dc := range h.deviceCodes {
			if dc.SourceIP != sourceIP {
				continue
			}
			count++
			if oldestKey == "" || dc.ExpiresAt.Before(oldestExp) {
				oldestKey = k
				oldestExp = dc.ExpiresAt
			}
		}
		if count < maxDeviceCodesPerSource || oldestKey == "" {
			return
		}
		if dc := h.deviceCodes[oldestKey]; dc != nil && h.userCodes[dc.UserCode] == oldestKey {
			delete(h.userCodes, dc.UserCode)
		}
		delete(h.deviceCodes, oldestKey)
	}
}

func (h *Hub) pruneExpiredDeviceCodesLocked(now time.Time) {
	for k, dc := range h.deviceCodes {
		if dc.Consumed || now.After(dc.ExpiresAt) {
			if h.userCodes[dc.UserCode] == k {
				delete(h.userCodes, dc.UserCode)
			}
			delete(h.deviceCodes, k)
		}
	}
}

func (h *Hub) pruneDeviceCodesLocked(now time.Time) {
	h.pruneExpiredDeviceCodesLocked(now)
	for len(h.deviceCodes) >= maxDeviceCodes {
		var oldestKey string
		var oldestExp time.Time
		for k, dc := range h.deviceCodes {
			if oldestKey == "" || dc.ExpiresAt.Before(oldestExp) {
				oldestKey = k
				oldestExp = dc.ExpiresAt
			}
		}
		if oldestKey == "" {
			break
		}
		if dc := h.deviceCodes[oldestKey]; dc != nil && h.userCodes[dc.UserCode] == oldestKey {
			delete(h.userCodes, dc.UserCode)
		}
		delete(h.deviceCodes, oldestKey)
	}
}

func (h *Hub) DeviceCodeByUserCode(code string) *DeviceCode {
	h.mu.RLock()
	defer h.mu.RUnlock()
	dc := h.deviceCodes[h.userCodes[normalizeUserCode(code)]]
	if dc == nil || time.Now().After(dc.ExpiresAt) || dc.Consumed {
		return nil
	}
	cp := *dc
	return &cp
}

func (h *Hub) ApproveDeviceCode(code, userID string) *DeviceCode {
	h.mu.Lock()
	defer h.mu.Unlock()
	dc := h.deviceCodes[h.userCodes[normalizeUserCode(code)]]
	if dc == nil || time.Now().After(dc.ExpiresAt) || dc.Consumed {
		return nil
	}
	if dc.ApprovedUserID != "" && dc.ApprovedUserID != userID {
		return nil
	}
	dc.ApprovedUserID = userID
	cp := *dc
	return &cp
}

// PollDeviceCode returns (code, tooFast). Consumes it when approved.
func (h *Hub) PollDeviceCode(deviceCode string, minInterval time.Duration) (*DeviceCode, bool) {
	h.mu.Lock()
	defer h.mu.Unlock()
	dc := h.deviceCodes[deviceCode]
	if dc == nil || time.Now().After(dc.ExpiresAt) || dc.Consumed {
		return nil, false
	}
	now := time.Now()
	tooFast := now.Sub(dc.LastPoll) < minInterval
	dc.LastPoll = now
	if dc.ApprovedUserID != "" {
		dc.Consumed = true
		delete(h.userCodes, dc.UserCode)
		delete(h.deviceCodes, deviceCode)
	}
	cp := *dc
	return &cp, tooFast
}

// --- presence & events ---

func (h *Hub) presenceLocked(pcID string) *Presence {
	p := h.presence[pcID]
	if p == nil {
		p = &Presence{notify: make(chan struct{}, 1)}
		h.presence[pcID] = p
	}
	return p
}

func (h *Hub) Touch(pcID string, busy *bool) {
	h.mu.Lock()
	defer h.mu.Unlock()
	p := h.presenceLocked(pcID)
	p.LastSeen = time.Now()
	if busy != nil {
		p.Busy = *busy
	}
}

func (h *Hub) Online(pcID string) (online bool, busy bool, lastSeen time.Time) {
	h.mu.RLock()
	defer h.mu.RUnlock()
	p := h.presence[pcID]
	if p == nil {
		return false, false, time.Time{}
	}
	return time.Since(p.LastSeen) < presenceTTL, p.Busy, p.LastSeen
}

func (h *Hub) SetLocalAddrs(pcID string, addrs []string) {
	h.mu.Lock()
	defer h.mu.Unlock()
	h.presenceLocked(pcID).LocalAddrs = addrs
}

// ShouldPersistLastSeen reports whether a heartbeat should write LastSeenAt to disk
// now, throttled to at most once per interval per PC (P1-7). The caller performs
// the actual store write after releasing deviceMu, so the fsync no longer blocks
// every other user's connect/long-poll on the shared lock.
func (h *Hub) ShouldPersistLastSeen(pcID string, now time.Time, interval time.Duration) bool {
	h.mu.Lock()
	defer h.mu.Unlock()
	p := h.presenceLocked(pcID)
	if !p.lastPersisted.IsZero() && now.Sub(p.lastPersisted) < interval {
		return false
	}
	p.lastPersisted = now
	return true
}

// LocalAddrs returns the addresses a PC advertised; never nil.
func (h *Hub) LocalAddrs(pcID string) []string {
	h.mu.RLock()
	defer h.mu.RUnlock()
	if p := h.presence[pcID]; p != nil && p.LocalAddrs != nil {
		return append([]string{}, p.LocalAddrs...)
	}
	return []string{}
}

func (h *Hub) appendEventLocked(p *Presence, ev PCEvent) {
	p.events = append(p.events, ev)
	if len(p.events) > 32 {
		drop := len(p.events) - 32
		copy(p.events, p.events[drop:])
		for i := 32; i < len(p.events); i++ {
			p.events[i] = PCEvent{}
		}
		p.events = p.events[:32]
	}
}

// PushEvent queues an event for a PC and wakes one parked long-poll waiter. The
// send happens under h.mu because dropLocked closes p.notify under the same lock,
// and a send on a closed channel panics.
func (h *Hub) PushEvent(pcID string, ev PCEvent) {
	h.mu.Lock()
	defer h.mu.Unlock()
	p := h.presenceLocked(pcID)
	h.appendEventLocked(p, ev)
	select {
	case p.notify <- struct{}{}:
	default:
	}
}

// PushAndDrop atomically queues a final event (such as "unlinked") onto an
// active presence and retires it under a single lock so no concurrent push or
// waiter can interleave between them.
//
// When the PC is offline there is no presence to queue onto, so the final event
// is dropped (P2-18). That is safe only because of an ordering guarantee that
// lives elsewhere: the callers (handleDeletePC, handleDeleteMe) revoke the
// device's refresh tokens in the same store transaction, and authed re-verifies
// the device record on every request, so an offline PC that missed this event
// gets a 401 on its next call rather than reading a 404 as "re-register". If that
// revocation ordering ever changes, this drop becomes a live re-registration bug.
func (h *Hub) PushAndDrop(pcID string, ev PCEvent) {
	h.mu.Lock()
	defer h.mu.Unlock()
	p := h.presence[pcID]
	if p == nil {
		return
	}
	h.appendEventLocked(p, ev)
	h.dropLocked(pcID)
}

// DropPresence retires a PC's in-memory presence and wakes every parked long-poll
// waiter at once. Queued events stay on the retired object so a waiter that is
// already parked can still drain the last one — handleDeletePC pushes "unlinked"
// before calling this, and without it the PC would read the next 404 as
// "re-register" and put itself back into the account. The object is out of the
// map, so nothing can append to it afterwards and a PC re-registered under the
// same id starts with an empty queue.
func (h *Hub) DropPresence(pcID string) {
	h.mu.Lock()
	defer h.mu.Unlock()
	h.dropLocked(pcID)
}

// dropLocked retires one presence entry. The caller must hold h.mu.
func (h *Hub) dropLocked(pcID string) {
	p := h.presence[pcID]
	if p == nil {
		return
	}
	p.dropped = true
	p.LocalAddrs = nil
	delete(h.presence, pcID)
	// Closing broadcasts to all waiters; a buffered send would reach only one.
	close(p.notify)
}

// PrepareWait captures (or creates) the PC's presence entry and refreshes its
// LastSeen timestamp so callers can synchronize with deletion before blocking.
func (h *Hub) PrepareWait(pcID string) *EventWaiter {
	h.mu.Lock()
	defer h.mu.Unlock()
	p := h.presenceLocked(pcID)
	p.LastSeen = time.Now()
	return &EventWaiter{presence: p}
}

// AwaitEvents blocks on a previously prepared EventWaiter until events arrive,
// the presence is retired, the wait duration elapses, or done is closed.
func (h *Hub) AwaitEvents(w *EventWaiter, wait time.Duration, done <-chan struct{}) []PCEvent {
	if w == nil || w.presence == nil {
		return []PCEvent{}
	}
	p := w.presence
	var deadline *time.Timer
	defer func() {
		if deadline != nil {
			deadline.Stop()
		}
	}()
	for {
		h.mu.Lock()
		if !p.dropped {
			p.LastSeen = time.Now()
		}
		if len(p.events) > 0 {
			evs := p.events
			p.events = nil
			h.mu.Unlock()
			return evs
		}
		if p.dropped || wait <= 0 {
			h.mu.Unlock()
			return []PCEvent{}
		}
		ch := p.notify
		h.mu.Unlock()
		if deadline == nil {
			deadline = time.NewTimer(wait)
		}
		select {
		case <-ch:
		case <-deadline.C:
			h.mu.Lock()
			if !p.dropped {
				p.LastSeen = time.Now()
			}
			h.mu.Unlock()
			return []PCEvent{}
		case <-done:
			return []PCEvent{}
		case <-h.done:
			// Server is shutting down: stop parking so Shutdown doesn't stall on
			// this waiter's deadline (P2-6).
			return []PCEvent{}
		}
	}
}

// WaitEvents long-polls for PC events. The presence object is captured once on
// entry, so a waiter parked across a DropPresence drains what was queued and then
// leaves instead of building a fresh entry for a PC that no longer exists.
func (h *Hub) WaitEvents(pcID string, wait time.Duration, done <-chan struct{}) []PCEvent {
	return h.AwaitEvents(h.PrepareWait(pcID), wait, done)
}

// --- connect sessions ---

func cloneSession(s *ConnectSession) *ConnectSession {
	cp := *s
	for i := range cp.Observed {
		if s.Observed[i] != nil {
			cp.Observed[i] = append([]string(nil), s.Observed[i]...)
		}
	}
	for i := range cp.Candidates {
		if s.Candidates[i] != nil {
			cp.Candidates[i] = append([]string(nil), s.Candidates[i]...)
		}
	}
	return &cp
}

func (h *Hub) pruneSessionsLocked(now time.Time) {
	for id, s := range h.sessions {
		if now.Sub(s.LastActive) > 2*time.Minute {
			delete(h.sessions, id)
		}
	}
	for len(h.sessions) >= maxSessions {
		var oldestID string
		var oldestActive time.Time
		for id, s := range h.sessions {
			if oldestID == "" || s.LastActive.Before(oldestActive) {
				oldestID = id
				oldestActive = s.LastActive
			}
		}
		if oldestID == "" {
			break
		}
		delete(h.sessions, oldestID)
	}
}

func (h *Hub) NewSession(userID, pcID, headsetID, headsetName string) *ConnectSession {
	secret := make([]byte, 32)
	if _, err := rand.Read(secret); err != nil {
		panic(err)
	}
	now := time.Now()
	s := &ConnectSession{
		ID:          randomID(),
		UserID:      userID,
		PCID:        pcID,
		HeadsetID:   headsetID,
		HeadsetName: headsetName,
		Secret:      hex.EncodeToString(secret),
		CreatedAt:   now,
		LastActive:  now,
	}
	h.mu.Lock()
	if len(h.sessions) >= maxSessions {
		h.pruneSessionsLocked(now)
	}
	h.sessions[s.ID] = s
	cp := cloneSession(s)
	h.mu.Unlock()
	return cp
}

// SessionToken authorizes one side of a session at the rendezvous. (Sent to
// clients as "relayToken" for compatibility; nothing is relayed any more.)
func (h *Hub) SessionToken(sessionID string, role int) string {
	mac := hmac.New(sha256.New, h.tokenKey)
	mac.Write([]byte(sessionID))
	mac.Write([]byte{byte(role)})
	return hex.EncodeToString(mac.Sum(nil))
}

const maxCandidates = 16

// RegisterEndpoint records where one side was seen from and the candidates it
// reported. Returns everything known about the peer so far (observed endpoints
// first, then its own candidates), deduplicated.
func (h *Hub) RegisterEndpoint(sessionID string, role int, token string, addr *net.UDPAddr, candidates []string) (self string, peer []string, ok bool) {
	if (role != rolePC && role != roleHeadset) || addr == nil {
		return "", nil, false
	}
	if !hmac.Equal([]byte(token), []byte(h.SessionToken(sessionID, role))) {
		return "", nil, false
	}
	h.mu.Lock()
	defer h.mu.Unlock()
	s := h.sessions[sessionID]
	if s == nil {
		return "", nil, false
	}
	self = addr.String()
	s.Observed[role] = addOnce(s.Observed[role], self, 4)
	for _, c := range candidates {
		if valid := validCandidate(c); valid != "" {
			s.Candidates[role] = addOnce(s.Candidates[role], valid, maxCandidates)
		}
	}
	s.LastActive = time.Now()
	return self, h.peerAddrs(s, 1-role), true
}

// PeerAddrs returns what is known about one side of a session.
func (h *Hub) PeerAddrs(sessionID string, role int) []string {
	if role != rolePC && role != roleHeadset {
		return nil
	}
	h.mu.RLock()
	defer h.mu.RUnlock()
	if s := h.sessions[sessionID]; s != nil {
		return h.peerAddrs(s, role)
	}
	return nil
}

func (h *Hub) peerAddrs(s *ConnectSession, role int) []string {
	var out []string
	for _, a := range s.Observed[role] {
		out = addOnce(out, a, 2*maxCandidates)
	}
	for _, a := range s.Candidates[role] {
		out = addOnce(out, a, 2*maxCandidates)
	}
	return out
}

func addOnce(list []string, v string, limit int) []string {
	for _, x := range list {
		if x == v {
			return list
		}
	}
	if len(list) >= limit {
		return list
	}
	return append(list, v)
}

// validCandidate normalizes "ip:port" / "[ipv6]:port" and rejects anything that
// is not a concrete unicast address (no hostnames, wildcards, broadcast or multicast).
func validCandidate(c string) string {
	host, port, err := net.SplitHostPort(c)
	if err != nil {
		return ""
	}
	ip := net.ParseIP(host)
	p, err := strconv.Atoi(port)
	if ip == nil || err != nil || p <= 0 || p > 65535 || ip.IsUnspecified() || ip.IsMulticast() || ip.IsLoopback() || ip.Equal(net.IPv4bcast) {
		return ""
	}
	return net.JoinHostPort(ip.String(), strconv.Itoa(p))
}

// sanitizeAddrs keeps the well-formed, distinct endpoints from what a PC reported.
func sanitizeAddrs(addrs []string) []string {
	out := []string{}
	for _, a := range addrs {
		if valid := validCandidate(a); valid != "" {
			out = addOnce(out, valid, maxCandidates)
		}
	}
	return out
}

// DropSessions ends the user's connect sessions, so their rendezvous tokens stop working.
func (h *Hub) DropSessions(userID string) {
	h.mu.Lock()
	defer h.mu.Unlock()
	for id, s := range h.sessions {
		if s.UserID == userID {
			delete(h.sessions, id)
		}
	}
}

// DropSessionsForPC ends connect sessions targeting a specific PC.
func (h *Hub) DropSessionsForPC(pcID string) {
	h.mu.Lock()
	defer h.mu.Unlock()
	for id, s := range h.sessions {
		if s.PCID == pcID {
			delete(h.sessions, id)
		}
	}
}

// DropSessionsForHeadset ends connect sessions initiated by a specific headset.
func (h *Hub) DropSessionsForHeadset(headsetID string) {
	h.mu.Lock()
	defer h.mu.Unlock()
	for id, s := range h.sessions {
		if s.HeadsetID == headsetID {
			delete(h.sessions, id)
		}
	}
}

func (h *Hub) Session(id string) *ConnectSession {
	h.mu.RLock()
	defer h.mu.RUnlock()
	s := h.sessions[id]
	if s == nil {
		return nil
	}
	return cloneSession(s)
}

// Sweep expires stale state. Call periodically.
func (h *Hub) Sweep(now time.Time) {
	h.mu.Lock()
	defer h.mu.Unlock()
	for k, dc := range h.deviceCodes {
		if dc.Consumed || now.After(dc.ExpiresAt.Add(time.Minute)) {
			if h.userCodes[dc.UserCode] == k {
				delete(h.userCodes, dc.UserCode)
			}
			delete(h.deviceCodes, k)
		}
	}
	for id, s := range h.sessions {
		idle := now.Sub(s.LastActive)
		if idle > 2*time.Minute {
			delete(h.sessions, id)
		}
	}
	for id, p := range h.presence {
		if now.Sub(p.LastSeen) >= presenceTTL {
			p.LocalAddrs = nil
		}
		if now.Sub(p.LastSeen) > 24*time.Hour {
			// Same retirement path as DropPresence, so parked waiters are woken
			// and told the entry is gone instead of hanging until their deadline.
			h.dropLocked(id)
		}
	}
}

// ObservedEndpoints returns where the rendezvous has seen one side send from.
func (h *Hub) ObservedEndpoints(sessionID string, role int) []string {
	if role != rolePC && role != roleHeadset {
		return nil
	}
	h.mu.RLock()
	defer h.mu.RUnlock()
	if s := h.sessions[sessionID]; s != nil {
		return append([]string(nil), s.Observed[role]...)
	}
	return nil
}

