package main

import (
	"bytes"
	"encoding/json"
	"errors"
	"log"
	"slices"
	"strconv"
	"strings"
	"time"

	bolt "go.etcd.io/bbolt"
)

var (
	bucketUsers         = []byte("users")
	bucketUsersByEmail  = []byte("users_by_email")
	bucketRefreshTokens = []byte("refresh_tokens")
	// bucketRefreshTokensByUser indexes refresh tokens as "<userID>/<hash>" so the
	// per-user operations (revoke on password change, device unlink, export, cap
	// enforcement, purge) cost O(that user's tokens) instead of O(all tokens) (P1-6).
	bucketRefreshTokensByUser = []byte("refresh_tokens_by_user")
	bucketPCs                 = []byte("pcs")
	bucketHeadsets            = []byte("headsets")
	bucketMeta                = []byte("meta")

	metaUserCount = []byte("user_count")

	errNotFound         = errors.New("not found")
	errExists           = errors.New("already exists")
	errLimit            = errors.New("limit reached")
	errPasswordMismatch = errors.New("password changed")
	// errTokenReused signals a rotated refresh token replayed after its grace
	// window: the family was revoked and the caller must log it (P1-5).
	errTokenReused = errors.New("refresh token reused")
)

// pcSchemaVersion is bumped when the on-disk PC shape changes; scrubStoredAddrs
// keys the localAddrs migration on it instead of a fragile substring match (P2-20).
const pcSchemaVersion = 1

// maxRefreshTokensPerUser caps how many refresh-token records (live plus
// tombstones) one account may hold, so a single self-registered account looping
// login can no longer grow the bucket without bound (P1-6).
const maxRefreshTokensPerUser = 100

type User struct {
	ID           string    `json:"id"`
	Email        string    `json:"email"`
	Name         string    `json:"name"`
	PasswordHash string    `json:"passwordHash"`
	CreatedAt    time.Time `json:"createdAt"`
	// Access tokens issued before this Unix time are rejected. Set when the
	// password changes, so a stolen access token dies with the refresh tokens.
	TokensValidAfter int64 `json:"tokensValidAfter,omitempty"`
	TokenVersion     int64 `json:"tokenVersion,omitempty"`
}

func (u *User) Public() map[string]any {
	return map[string]any{"id": u.ID, "email": u.Email, "name": u.Name, "createdAt": u.CreatedAt}
}

// RefreshToken is stored by the SHA-256 of the opaque token value.
type RefreshToken struct {
	UserID     string    `json:"userId"`
	SessionID  string    `json:"sessionId,omitempty"` // survives rotation; also in the access token
	DeviceKind string    `json:"deviceKind"`          // web, pc, headset
	DeviceID   string    `json:"deviceId"`
	DeviceName string    `json:"deviceName"`
	CreatedAt  time.Time `json:"createdAt"`
	ExpiresAt  time.Time `json:"expiresAt"`
	LastUsedAt time.Time `json:"lastUsedAt"`
	// Tombstone fields (P1-5). When a token is rotated it is not deleted; it is
	// marked consumed and kept so a retried refresh inside the grace window can
	// converge, and a replay afterwards is detected as theft. SuccessorHash is the
	// hash of the token that replaced this one. The plaintext successor is never
	// stored, so a retry inside the window mints a fresh valid token for the same
	// session rather than returning the lost one byte-for-byte.
	SuccessorHash string    `json:"successorHash,omitempty"`
	ConsumedAt    time.Time `json:"consumedAt,omitempty"`
}

// consumed reports whether this record is a rotation tombstone.
func (t *RefreshToken) consumed() bool { return !t.ConsumedAt.IsZero() }

type PC struct {
	ID         string    `json:"id"`
	UserID     string    `json:"userId"`
	Name       string    `json:"name"`
	GPU        string    `json:"gpu"`
	OS         string    `json:"os"`
	Version    string    `json:"version"`
	CreatedAt  time.Time `json:"createdAt"`
	LastSeenAt time.Time `json:"lastSeenAt"`
	// SchemaVersion keys the on-disk migration; records without it default to 0 and
	// are rewritten once to pcSchemaVersion (P2-20).
	SchemaVersion int `json:"schemaVersion,omitempty"`
}

type Headset struct {
	ID         string    `json:"id"`
	UserID     string    `json:"userId"`
	Name       string    `json:"name"`
	Model      string    `json:"model"`
	CreatedAt  time.Time `json:"createdAt"`
	LastSeenAt time.Time `json:"lastSeenAt"`
}

type Store struct {
	db *bolt.DB
}

func OpenStore(path string) (*Store, error) {
	// Use bbolt's hashmap freelist (FreelistMapType): faster than the default array
	// freelist as the free page list grows or fragments. The on-disk format is
	// unchanged, so existing databases open as before.
	db, err := bolt.Open(path, 0o600, &bolt.Options{
		Timeout:      2 * time.Second,
		FreelistType: bolt.FreelistMapType,
	})
	if err != nil {
		return nil, err
	}
	err = db.Update(func(tx *bolt.Tx) error {
		for _, b := range [][]byte{bucketUsers, bucketUsersByEmail, bucketRefreshTokens, bucketRefreshTokensByUser, bucketPCs, bucketHeadsets, bucketMeta} {
			if _, err := tx.CreateBucketIfNotExists(b); err != nil {
				return err
			}
		}
		if err := migrateUserCount(tx); err != nil {
			return err
		}
		if err := migrateRefreshTokenIndex(tx); err != nil {
			return err
		}
		return scrubStoredAddrs(tx)
	})
	if err != nil {
		db.Close()
		return nil, err
	}
	return &Store{db: db}, nil
}

// migrateUserCount seeds the meta/user_count key from a one-time Stats() walk on
// databases created before the counter existed. Afterwards CreateUser/DeleteUser
// keep it current, so signupsOpen() on the unauthenticated /config and /info no
// longer walks the whole users bucket on every request (P2-14).
func migrateUserCount(tx *bolt.Tx) error {
	if tx.Bucket(bucketMeta).Get(metaUserCount) != nil {
		return nil
	}
	return setUserCountTx(tx, tx.Bucket(bucketUsers).Stats().KeyN)
}

func getUserCountTx(tx *bolt.Tx) int {
	v := tx.Bucket(bucketMeta).Get(metaUserCount)
	if v == nil {
		return 0
	}
	n, _ := strconv.Atoi(string(v))
	if n < 0 {
		return 0
	}
	return n
}

func setUserCountTx(tx *bolt.Tx, n int) error {
	if n < 0 {
		n = 0
	}
	return tx.Bucket(bucketMeta).Put(metaUserCount, []byte(strconv.Itoa(n)))
}

// migrateRefreshTokenIndex builds the per-user index for tokens stored before it
// existed. It is idempotent and cheap to re-run: it only writes index entries for
// keys that are actually missing (r33 P3), so a boot on an already-indexed store
// does no puts.
func migrateRefreshTokenIndex(tx *bolt.Tx) error {
	idx := tx.Bucket(bucketRefreshTokensByUser)
	return tx.Bucket(bucketRefreshTokens).ForEach(func(k, v []byte) error {
		var t RefreshToken
		if json.Unmarshal(v, &t) != nil || t.UserID == "" {
			return nil
		}
		key := refreshTokenIndexKey(t.UserID, string(k))
		if idx.Get(key) != nil {
			return nil
		}
		return idx.Put(key, k)
	})
}

func refreshTokenIndexKey(userID, hash string) []byte {
	return []byte(userID + "/" + hash)
}

// scrubStoredAddrs rewrites PC records from older versions, which kept the PC's
// addresses on disk. They now live in the Hub, only while the PC is online. The
// migration keys on SchemaVersion rather than a substring match on the JSON, so a
// PC whose name happens to contain "localAddrs" is not rewritten on every boot
// (P2-20).
func scrubStoredAddrs(tx *bolt.Tx) error {
	b := tx.Bucket(bucketPCs)
	var stale []PC
	err := b.ForEach(func(k, v []byte) error {
		var pc PC
		if json.Unmarshal(v, &pc) == nil && pc.SchemaVersion < pcSchemaVersion {
			pc.SchemaVersion = pcSchemaVersion
			stale = append(stale, pc)
		}
		return nil
	})
	if err != nil {
		return err
	}
	for i := range stale {
		if err := put(tx, bucketPCs, stale[i].ID, &stale[i]); err != nil {
			return err
		}
	}
	return nil
}

func (s *Store) Close() error { return s.db.Close() }

func put(tx *bolt.Tx, bucket []byte, key string, v any) error {
	data, err := json.Marshal(v)
	if err != nil {
		return err
	}
	return tx.Bucket(bucket).Put([]byte(key), data)
}

func get(tx *bolt.Tx, bucket []byte, key string, v any) error {
	data := tx.Bucket(bucket).Get([]byte(key))
	if data == nil {
		return errNotFound
	}
	return json.Unmarshal(data, v)
}

func normalizeEmail(email string) string { return strings.ToLower(strings.TrimSpace(email)) }

// CreateUser adds an account. maxUsers caps the total; 0 means no cap. The cap is
// checked against the O(1) meta counter, not a Stats() walk of the bucket (P2-14).
func (s *Store) CreateUser(u *User, maxUsers int) error {
	return s.db.Update(func(tx *bolt.Tx) error {
		email := normalizeEmail(u.Email)
		if tx.Bucket(bucketUsersByEmail).Get([]byte(email)) != nil {
			return errExists
		}
		count := getUserCountTx(tx)
		if maxUsers > 0 && count >= maxUsers {
			return errLimit
		}
		u.Email = email
		if err := tx.Bucket(bucketUsersByEmail).Put([]byte(email), []byte(u.ID)); err != nil {
			return err
		}
		if err := put(tx, bucketUsers, u.ID, u); err != nil {
			return err
		}
		return setUserCountTx(tx, count+1)
	})
}

// UserCount returns the number of accounts in O(1) from the meta counter (P2-14).
func (s *Store) UserCount() (int, error) {
	n := 0
	err := s.db.View(func(tx *bolt.Tx) error {
		n = getUserCountTx(tx)
		return nil
	})
	return n, err
}

func (s *Store) UserByEmail(email string) (*User, error) {
	var u User
	err := s.db.View(func(tx *bolt.Tx) error {
		id := tx.Bucket(bucketUsersByEmail).Get([]byte(normalizeEmail(email)))
		if id == nil {
			return errNotFound
		}
		return get(tx, bucketUsers, string(id), &u)
	})
	if err != nil {
		return nil, err
	}
	return &u, nil
}

func (s *Store) UserByID(id string) (*User, error) {
	var u User
	if err := s.db.View(func(tx *bolt.Tx) error { return get(tx, bucketUsers, id, &u) }); err != nil {
		return nil, err
	}
	return &u, nil
}

func (s *Store) UpdateUser(u *User) error {
	return s.db.Update(func(tx *bolt.Tx) error { return put(tx, bucketUsers, u.ID, u) })
}

// UpdateUserName atomically updates only the user's display name on the live record
// (without clobbering concurrent password/TokenVersion changes; renaming intentionally
// preserves TokenVersion so active sessions are not kicked).
func (s *Store) UpdateUserName(userID, name string) (*User, error) {
	var u User
	err := s.db.Update(func(tx *bolt.Tx) error {
		if err := get(tx, bucketUsers, userID, &u); err != nil {
			return err
		}
		if name != "" {
			u.Name = name
		}
		return put(tx, bucketUsers, u.ID, &u)
	})
	if err != nil {
		return nil, err
	}
	return &u, nil
}

// ChangePassword atomically updates password hash (and optional name), increments
// TokenVersion on the live record, and revokes all refresh tokens except keepSession.
// When expectedPasswordHash is non-empty, it must still match the live record's
// PasswordHash (CAS) or errPasswordMismatch is returned.
func (s *Store) ChangePassword(userID, expectedPasswordHash, passwordHash, name string, validAfter int64, keepSession string) (*User, error) {
	var u User
	err := s.db.Update(func(tx *bolt.Tx) error {
		if err := get(tx, bucketUsers, userID, &u); err != nil {
			return err
		}
		if expectedPasswordHash != "" && u.PasswordHash != expectedPasswordHash {
			return errPasswordMismatch
		}
		if name != "" {
			u.Name = name
		}
		u.PasswordHash = passwordHash
		u.TokensValidAfter = validAfter
		u.TokenVersion++
		if err := put(tx, bucketUsers, u.ID, &u); err != nil {
			return err
		}
		// Revoke this user's refresh tokens except keepSession, via the per-user
		// index so the write transaction doesn't walk every token in the bucket (P1-6).
		for _, h := range refreshTokenHashesForUserTx(tx, u.ID) {
			var t RefreshToken
			if get(tx, bucketRefreshTokens, h, &t) == nil && (keepSession == "" || t.SessionID != keepSession) {
				if err := deleteRefreshTokenTx(tx, h); err != nil {
					return err
				}
			}
		}
		return nil
	})
	if err != nil {
		return nil, err
	}
	return &u, nil
}

// DeleteUser removes the account and everything stored for it. It returns the
// ids of the PCs that were linked, so the caller can tell them.
func (s *Store) DeleteUser(u *User) ([]string, error) {
	var pcIDs []string
	err := s.db.Update(func(tx *bolt.Tx) error {
		existed := tx.Bucket(bucketUsers).Get([]byte(u.ID)) != nil
		if err := tx.Bucket(bucketUsersByEmail).Delete([]byte(normalizeEmail(u.Email))); err != nil {
			return err
		}
		if err := tx.Bucket(bucketUsers).Delete([]byte(u.ID)); err != nil {
			return err
		}
		// Revoke the user's refresh tokens via the per-user index (P1-6).
		for _, h := range refreshTokenHashesForUserTx(tx, u.ID) {
			if err := deleteRefreshTokenTx(tx, h); err != nil {
				return err
			}
		}
		err := deleteMatching(tx, bucketPCs, func(v []byte) bool {
			var pc PC
			if json.Unmarshal(v, &pc) != nil || pc.UserID != u.ID {
				return false
			}
			pcIDs = append(pcIDs, pc.ID)
			return true
		})
		if err != nil {
			return err
		}
		if err := deleteMatching(tx, bucketHeadsets, func(v []byte) bool {
			var h Headset
			return json.Unmarshal(v, &h) == nil && h.UserID == u.ID
		}); err != nil {
			return err
		}
		if existed {
			return setUserCountTx(tx, getUserCountTx(tx)-1)
		}
		return nil
	})
	return pcIDs, err
}

func deleteMatching(tx *bolt.Tx, bucket []byte, match func(v []byte) bool) error {
	b := tx.Bucket(bucket)
	var doomed [][]byte
	err := b.ForEach(func(k, v []byte) error {
		if match(v) {
			doomed = append(doomed, append([]byte(nil), k...))
		}
		return nil
	})
	if err != nil {
		return err
	}
	for _, k := range doomed {
		if err := b.Delete(k); err != nil {
			return err
		}
	}
	return nil
}

// refreshTokenHashesForUserTx returns the token hashes indexed for one user via a
// prefix seek, so callers never walk the whole bucket (P1-6).
func refreshTokenHashesForUserTx(tx *bolt.Tx, userID string) []string {
	idx := tx.Bucket(bucketRefreshTokensByUser)
	prefix := []byte(userID + "/")
	var hashes []string
	c := idx.Cursor()
	for k, _ := c.Seek(prefix); k != nil && bytes.HasPrefix(k, prefix); k, _ = c.Next() {
		hashes = append(hashes, string(k[len(prefix):]))
	}
	return hashes
}

// putRefreshTokenTx stores a token and its per-user index entry in one step.
func putRefreshTokenTx(tx *bolt.Tx, hash string, t *RefreshToken) error {
	if err := put(tx, bucketRefreshTokens, hash, t); err != nil {
		return err
	}
	return tx.Bucket(bucketRefreshTokensByUser).Put(refreshTokenIndexKey(t.UserID, hash), []byte(hash))
}

// deleteRefreshTokenTx removes a token and its index entry. It looks the token up
// first to learn the owning user; a missing token is not an error.
func deleteRefreshTokenTx(tx *bolt.Tx, hash string) error {
	b := tx.Bucket(bucketRefreshTokens)
	raw := b.Get([]byte(hash))
	if raw == nil {
		return nil
	}
	var t RefreshToken
	if json.Unmarshal(raw, &t) == nil && t.UserID != "" {
		if err := tx.Bucket(bucketRefreshTokensByUser).Delete(refreshTokenIndexKey(t.UserID, hash)); err != nil {
			return err
		}
	}
	return b.Delete([]byte(hash))
}

// enforceUserTokenCapTx keeps a user's refresh-token records (live plus
// tombstones) within maxRefreshTokensPerUser by retiring the least valuable ones:
// consumed tombstones first, then the oldest live tokens. This bounds what one
// account looping login can store regardless of how it varies deviceId (P1-6).
func enforceUserTokenCapTx(tx *bolt.Tx, userID string) error {
	hashes := refreshTokenHashesForUserTx(tx, userID)
	if len(hashes) <= maxRefreshTokensPerUser {
		return nil
	}
	type rec struct {
		hash     string
		created  time.Time
		consumed bool
	}
	recs := make([]rec, 0, len(hashes))
	for _, h := range hashes {
		var t RefreshToken
		if get(tx, bucketRefreshTokens, h, &t) == nil {
			recs = append(recs, rec{hash: h, created: t.CreatedAt, consumed: t.consumed()})
		}
	}
	slices.SortFunc(recs, func(a, b rec) int {
		if a.consumed != b.consumed {
			if a.consumed {
				return -1 // retire tombstones before live tokens
			}
			return 1
		}
		return a.created.Compare(b.created) // then oldest first
	})
	for i := 0; i < len(recs)-maxRefreshTokensPerUser; i++ {
		if err := deleteRefreshTokenTx(tx, recs[i].hash); err != nil {
			return err
		}
	}
	return nil
}

// revokeSessionFamilyTx deletes every refresh token (live and tombstone) belonging
// to one session family, used when a rotated token is replayed after its grace
// window. It targets the family, not all of the user's sessions, to avoid signing
// out the user's other devices (P1-5). It returns the hashes it actually deleted
// so callers can evict the matching grace-cache entries (r33 P2-B).
func revokeSessionFamilyTx(tx *bolt.Tx, userID, sessionID string) ([]string, error) {
	if sessionID == "" {
		return nil, nil
	}
	var deleted []string
	for _, h := range refreshTokenHashesForUserTx(tx, userID) {
		var t RefreshToken
		if get(tx, bucketRefreshTokens, h, &t) == nil && t.SessionID == sessionID {
			if err := deleteRefreshTokenTx(tx, h); err != nil {
				return nil, err
			}
			deleted = append(deleted, h)
		}
	}
	return deleted, nil
}

// revokeLegacyChainTx walks the SuccessorHash chain of a legacy token whose
// SessionID is empty, deleting every record on the chain and revoking the whole
// session family of any chain member that carries a non-empty SessionID. It is
// shared by the reuse-after-grace theft branch and RevokeRefreshTokenFamily:
// cycle-safe (visited set), stops on a missing successor or a cross-user
// successor (P2-1).
//
// r33 P2-A makes the walk two-phase: it first deletes the chain nodes alone,
// collecting their distinct SessionIDs, and only then revokes those families in
// one scan of the user's token index. Revoking mid-walk used to delete chain
// nodes the walk had not reached yet, so a later get(nextHash) failed and the
// walk truncated, leaving orphan successors alive (and the scan was repeated
// per chain member, O(chain × userTokens)). Two phases are O(chain + userTokens)
// and never truncate. It returns every SessionID seen on the chain and the
// hashes deleted so the caller can evict matching grace-cache entries.
func revokeLegacyChainTx(tx *bolt.Tx, rootHash string, rootTok *RefreshToken) (sessionIDs []string, revokedHashes []string, err error) {
	visited := map[string]struct{}{}
	seenSession := map[string]struct{}{}
	curHash := rootHash
	curTok := rootTok
	for {
		if _, seen := visited[curHash]; seen {
			break
		}
		visited[curHash] = struct{}{}
		nextHash := curTok.SuccessorHash
		if err = deleteRefreshTokenTx(tx, curHash); err != nil {
			return nil, nil, err
		}
		revokedHashes = append(revokedHashes, curHash)
		if curTok.SessionID != "" {
			if _, dup := seenSession[curTok.SessionID]; !dup {
				seenSession[curTok.SessionID] = struct{}{}
				sessionIDs = append(sessionIDs, curTok.SessionID)
			}
		}
		if nextHash == "" {
			break
		}
		var nextTok RefreshToken
		if err = get(tx, bucketRefreshTokens, nextHash, &nextTok); err != nil {
			if errors.Is(err, errNotFound) {
				break
			}
			return nil, nil, err
		}
		if nextTok.UserID != rootTok.UserID {
			break
		}
		curHash = nextHash
		curTok = &nextTok
	}
	if len(sessionIDs) > 0 {
		want := make(map[string]struct{}, len(sessionIDs))
		for _, sid := range sessionIDs {
			want[sid] = struct{}{}
		}
		for _, h := range refreshTokenHashesForUserTx(tx, rootTok.UserID) {
			if _, done := visited[h]; done {
				continue
			}
			var t RefreshToken
			if get(tx, bucketRefreshTokens, h, &t) == nil {
				if _, hit := want[t.SessionID]; hit {
					if err := deleteRefreshTokenTx(tx, h); err != nil {
						return nil, nil, err
					}
					revokedHashes = append(revokedHashes, h)
				}
			}
		}
	}
	return sessionIDs, revokedHashes, nil
}

func (s *Store) PutRefreshToken(hash string, t *RefreshToken) error {
	return s.db.Update(func(tx *bolt.Tx) error {
		if err := putRefreshTokenTx(tx, hash, t); err != nil {
			return err
		}
		return enforceUserTokenCapTx(tx, t.UserID)
	})
}

func (s *Store) RefreshTokenByHash(hash string) (*RefreshToken, error) {
	var t RefreshToken
	if err := s.db.View(func(tx *bolt.Tx) error { return get(tx, bucketRefreshTokens, hash, &t) }); err != nil {
		return nil, err
	}
	return &t, nil
}

// RotateRefreshToken atomically consumes oldHash, verifies the live user still
// exists, and persists the replacement token under newHash in one bbolt transaction.
//
// Since round 15 the consumed token is kept as a tombstone rather than deleted
// (P1-5):
//   - inside the grace window a replay (a lost response, a duplicate in-flight
//     refresh) mints a fresh successor for the same session so the device converges
//     on a working token instead of being signed out permanently;
//   - after the grace window a replay is treated as theft: the whole session family
//     is revoked and errTokenReused is returned so the caller can log it.
//
// grace is the window length; ttl is the new token's lifetime.
func (s *Store) RotateRefreshToken(oldHash, newHash string, now time.Time, ttl, grace time.Duration) (*User, *RefreshToken, error) {
	u, tok, _, _, _, _, err := s.rotateRefreshToken(oldHash, newHash, now, ttl, grace)
	return u, tok, err
}

func (s *Store) rotateRefreshToken(oldHash, newHash string, now time.Time, ttl, grace time.Duration) (*User, *RefreshToken, string, []string, []string, time.Time, error) {
	var oldTok RefreshToken
	var newTok RefreshToken
	var u User
	var reused bool
	var reusedUserID string
	var reusedSessionIDs []string
	var revokedHashes []string
	var graceExpires time.Time
	err := s.db.Update(func(tx *bolt.Tx) error {
		if err := get(tx, bucketRefreshTokens, oldHash, &oldTok); err != nil {
			return err
		}
		if oldTok.consumed() {
			if now.Sub(oldTok.ConsumedAt) > grace {
				// Replay after the grace window: theft. Revoke the family and COMMIT
				// it (returning the sentinel from the callback would roll the revoke
				// back), then signal reuse to the caller.
				reused = true
				reusedUserID = oldTok.UserID
				if oldTok.SessionID != "" {
					reusedSessionIDs = []string{oldTok.SessionID}
					// r33 P2-A: delete the replayed record explicitly — a legacy row
					// whose SessionID was backfilled during a grace replay may miss
					// the per-user index, so the family scan alone can leave it alive.
					if err := deleteRefreshTokenTx(tx, oldHash); err != nil {
						return err
					}
					revokedHashes = append(revokedHashes, oldHash)
					fam, err := revokeSessionFamilyTx(tx, oldTok.UserID, oldTok.SessionID)
					if err != nil {
						return err
					}
					revokedHashes = append(revokedHashes, fam...)
					return nil
				}
				// Legacy tombstone with an empty SessionID: walk the SuccessorHash
				// chain and delete successors plus their session families, the same
				// way RevokeRefreshTokenFamily does (P2-1).
				sids, hashes, err := revokeLegacyChainTx(tx, oldHash, &oldTok)
				if err != nil {
					return err
				}
				reusedSessionIDs = sids
				revokedHashes = hashes
				return nil
			}
			// Inside the grace window, only converge if the previously minted
			// successor is still live in the store. If the session was logged out
			// or revoked, or the successor was already rotated, replaying the
			// tombstone must not resurrect it (SEC-1).
			if oldTok.SuccessorHash == "" {
				return errNotFound
			}
			var succ RefreshToken
			if err := get(tx, bucketRefreshTokens, oldTok.SuccessorHash, &succ); err != nil {
				return errNotFound
			}
			if succ.consumed() || succ.UserID != oldTok.UserID {
				return errNotFound
			}
			if oldTok.SessionID != "" && succ.SessionID != oldTok.SessionID {
				return errNotFound
			}
			if oldTok.SessionID == "" && succ.SessionID != "" {
				oldTok.SessionID = succ.SessionID
			}
			// Inside the window: fall through and mint a fresh successor so a retry
			// converges. The original ConsumedAt is kept so the window is measured
			// from the first rotation and a replay can't extend it indefinitely.
		}
		if now.After(oldTok.ExpiresAt) {
			return errNotFound
		}
		if err := get(tx, bucketUsers, oldTok.UserID, &u); err != nil {
			return err
		}
		if oldTok.DeviceID != "" {
			switch oldTok.DeviceKind {
			case "pc":
				var pc PC
				if err := get(tx, bucketPCs, oldTok.DeviceID, &pc); err != nil {
					return err
				} else if pc.UserID != u.ID {
					return errNotFound
				}
			case "headset":
				var hs Headset
				if err := get(tx, bucketHeadsets, oldTok.DeviceID, &hs); err != nil {
					return err
				} else if hs.UserID != u.ID {
					return errNotFound
				}
			}
		}
		sessionID := oldTok.SessionID
		if sessionID == "" {
			sessionID = randomID()
			oldTok.SessionID = sessionID
		}
		newTok = RefreshToken{
			UserID: u.ID, SessionID: sessionID, DeviceKind: oldTok.DeviceKind,
			DeviceID: oldTok.DeviceID, DeviceName: oldTok.DeviceName,
			CreatedAt: now, ExpiresAt: now.Add(ttl), LastUsedAt: now,
		}
		// Tombstone the old token in place instead of deleting it (P1-5).
		if oldTok.ConsumedAt.IsZero() {
			oldTok.ConsumedAt = now
		}
		// r33 P2-C: the grace deadline is anchored to the ORIGINAL first rotation,
		// so a replay inside the window cannot extend it (RFC 9700 §4.13.2).
		graceExpires = oldTok.ConsumedAt.Add(grace)
		oldTok.SuccessorHash = newHash
		oldTok.LastUsedAt = now
		if err := put(tx, bucketRefreshTokens, oldHash, &oldTok); err != nil {
			return err
		}
		if err := putRefreshTokenTx(tx, newHash, &newTok); err != nil {
			return err
		}
		return enforceUserTokenCapTx(tx, u.ID)
	})
	if err != nil {
		return nil, nil, "", nil, nil, time.Time{}, err
	}
	if reused {
		log.Printf("SECURITY: refresh-token reuse after grace window for user %q session %q; revoked that session family",
			reusedUserID, reusedSessionIDs)
		return nil, nil, reusedUserID, reusedSessionIDs, revokedHashes, time.Time{}, errTokenReused
	}
	return &u, &newTok, "", nil, nil, graceExpires, nil
}

func (s *Store) DeleteRefreshToken(hash string) error {
	return s.db.Update(func(tx *bolt.Tx) error { return deleteRefreshTokenTx(tx, hash) })
}

// RevokeRefreshTokenFamily deletes the token at hash and every other token
// (live or consumed tombstone) in the same session family so a logged-out
// session cannot be resurrected by replaying a predecessor during grace (SEC-1).
// For legacy tokens with an empty SessionID, it also follows SuccessorHash
// chains iteratively (with cycle protection) to revoke successors and any
// session family they belong to. It returns every affected SessionID and the
// hashes actually deleted so the caller can evict grace-cache entries (r33 P2-B).
func (s *Store) RevokeRefreshTokenFamily(hash string) (userID string, sessionIDs []string, revokedHashes []string, err error) {
	err = s.db.Update(func(tx *bolt.Tx) error {
		var tok RefreshToken
		if err := get(tx, bucketRefreshTokens, hash, &tok); err != nil {
			if errors.Is(err, errNotFound) {
				return nil
			}
			return err
		}
		userID = tok.UserID
		if tok.SessionID != "" {
			sessionIDs = []string{tok.SessionID}
			if err := deleteRefreshTokenTx(tx, hash); err != nil {
				return err
			}
			revokedHashes = append(revokedHashes, hash)
			fam, err := revokeSessionFamilyTx(tx, tok.UserID, tok.SessionID)
			if err != nil {
				return err
			}
			revokedHashes = append(revokedHashes, fam...)
			return nil
		}
		sessionIDs, revokedHashes, err = revokeLegacyChainTx(tx, hash, &tok)
		return err
	})
	return userID, sessionIDs, revokedHashes, err
}

func deleteRefreshTokensForDeviceTx(tx *bolt.Tx, userID, deviceID string) error {
	for _, h := range refreshTokenHashesForUserTx(tx, userID) {
		var t RefreshToken
		if get(tx, bucketRefreshTokens, h, &t) == nil && t.DeviceID == deviceID {
			if err := deleteRefreshTokenTx(tx, h); err != nil {
				return err
			}
		}
	}
	return nil
}

// DeleteRefreshTokensForDevice revokes every token issued to a device.
func (s *Store) DeleteRefreshTokensForDevice(userID, deviceID string) error {
	return s.db.Update(func(tx *bolt.Tx) error {
		return deleteRefreshTokensForDeviceTx(tx, userID, deviceID)
	})
}

// DeletePCAndTokens atomically verifies ownership, removes the PC and revokes all its refresh tokens.
func (s *Store) DeletePCAndTokens(userID, pcID string) error {
	return s.db.Update(func(tx *bolt.Tx) error {
		var pc PC
		if err := get(tx, bucketPCs, pcID, &pc); err != nil {
			return err
		}
		if pc.UserID != userID {
			return errNotFound
		}
		if err := deleteRefreshTokensForDeviceTx(tx, userID, pcID); err != nil {
			return err
		}
		return tx.Bucket(bucketPCs).Delete([]byte(pcID))
	})
}

// DeleteHeadsetAndTokens atomically verifies ownership, removes the headset and revokes all its refresh tokens.
func (s *Store) DeleteHeadsetAndTokens(userID, headsetID string) error {
	return s.db.Update(func(tx *bolt.Tx) error {
		var hs Headset
		if err := get(tx, bucketHeadsets, headsetID, &hs); err != nil {
			return err
		}
		if hs.UserID != userID {
			return errNotFound
		}
		if err := deleteRefreshTokensForDeviceTx(tx, userID, headsetID); err != nil {
			return err
		}
		return tx.Bucket(bucketHeadsets).Delete([]byte(headsetID))
	})
}

// RefreshTokensForUser lists a user's live sessions via the per-user index (P1-6).
// Rotation tombstones are excluded: they are dead tokens kept only for grace and
// reuse detection, not sessions the user still holds. The hashes stay in the store.
func (s *Store) RefreshTokensForUser(userID string) ([]*RefreshToken, error) {
	var out []*RefreshToken
	err := s.db.View(func(tx *bolt.Tx) error {
		for _, h := range refreshTokenHashesForUserTx(tx, userID) {
			var t RefreshToken
			if get(tx, bucketRefreshTokens, h, &t) == nil && !t.consumed() {
				out = append(out, &t)
			}
		}
		return nil
	})
	return out, err
}

func (s *Store) PurgeExpiredTokens(now time.Time) (int, error) {
	n := 0
	err := s.db.Update(func(tx *bolt.Tx) error {
		b := tx.Bucket(bucketRefreshTokens)
		var doomed [][]byte
		_ = b.ForEach(func(k, v []byte) error {
			var t RefreshToken
			// Drop records that no longer parse, and any token (live or tombstone)
			// whose original lifetime has elapsed. Tombstones also get bounded by the
			// per-user cap well before this, so they don't linger for the full TTL.
			if json.Unmarshal(v, &t) != nil || now.After(t.ExpiresAt) {
				doomed = append(doomed, append([]byte(nil), k...))
			}
			return nil
		})
		for _, k := range doomed {
			if err := deleteRefreshTokenTx(tx, string(k)); err != nil {
				return err
			}
			n++
		}
		return nil
	})
	return n, err
}

func (s *Store) PutPC(pc *PC) error {
	return s.db.Update(func(tx *bolt.Tx) error {
		var existing PC
		if err := get(tx, bucketPCs, pc.ID, &existing); err != nil {
			// Do not resurrect a deleted PC. The heartbeat path writes outside
			// deviceMu (P1-7), so the PC may have been unlinked after it was read;
			// returning errNotFound lets the caller skip the stale write.
			return err
		}
		if existing.UserID != pc.UserID {
			// A PC id is bound to one account; re-linking to another account
			// requires unlinking first.
			return errExists
		}
		pc.SchemaVersion = pcSchemaVersion
		return put(tx, bucketPCs, pc.ID, pc)
	})
}

// RegisterPC stores a PC, refusing a new one once the user has limit PCs or was deleted.
func (s *Store) RegisterPC(pc *PC, limit int) error {
	return s.db.Update(func(tx *bolt.Tx) error {
		pc.SchemaVersion = pcSchemaVersion
		var u User
		if err := get(tx, bucketUsers, pc.UserID, &u); err != nil {
			return err
		}
		var existing PC
		if err := get(tx, bucketPCs, pc.ID, &existing); err == nil {
			if existing.UserID != pc.UserID {
				return errExists
			}
			return put(tx, bucketPCs, pc.ID, pc)
		}
		n := 0
		err := tx.Bucket(bucketPCs).ForEach(func(k, v []byte) error {
			var other PC
			if json.Unmarshal(v, &other) == nil && other.UserID == pc.UserID {
				n++
			}
			return nil
		})
		if err != nil {
			return err
		}
		if n >= limit {
			return errLimit
		}
		return put(tx, bucketPCs, pc.ID, pc)
	})
}

func (s *Store) PCByID(id string) (*PC, error) {
	var pc PC
	if err := s.db.View(func(tx *bolt.Tx) error { return get(tx, bucketPCs, id, &pc) }); err != nil {
		return nil, err
	}
	return &pc, nil
}

func (s *Store) DeletePC(id string) error {
	return s.db.Update(func(tx *bolt.Tx) error { return tx.Bucket(bucketPCs).Delete([]byte(id)) })
}

func (s *Store) PCsForUser(userID string) ([]*PC, error) {
	var out []*PC
	err := s.db.View(func(tx *bolt.Tx) error {
		return tx.Bucket(bucketPCs).ForEach(func(k, v []byte) error {
			var pc PC
			if json.Unmarshal(v, &pc) == nil && pc.UserID == userID {
				out = append(out, &pc)
			}
			return nil
		})
	})
	return out, err
}

func (s *Store) PutHeadset(h *Headset) error {
	return s.db.Update(func(tx *bolt.Tx) error { return put(tx, bucketHeadsets, h.ID, h) })
}

// AddHeadset links a headset, refusing a new one once the user has limit headsets or was deleted.
func (s *Store) AddHeadset(h *Headset, limit int) error {
	return s.db.Update(func(tx *bolt.Tx) error {
		var u User
		if err := get(tx, bucketUsers, h.UserID, &u); err != nil {
			return err
		}
		b := tx.Bucket(bucketHeadsets)
		if raw := b.Get([]byte(h.ID)); raw != nil {
			var existing Headset
			if json.Unmarshal(raw, &existing) == nil && existing.UserID != h.UserID {
				return errExists
			}
		}
		n := 0
		err := b.ForEach(func(k, v []byte) error {
			var other Headset
			if json.Unmarshal(v, &other) == nil && other.UserID == h.UserID && other.ID != h.ID {
				n++
			}
			return nil
		})
		if err != nil {
			return err
		}
		if n >= limit {
			return errLimit
		}
		return put(tx, bucketHeadsets, h.ID, h)
	})
}

func (s *Store) HeadsetsForUser(userID string) ([]*Headset, error) {
	var out []*Headset
	err := s.db.View(func(tx *bolt.Tx) error {
		return tx.Bucket(bucketHeadsets).ForEach(func(k, v []byte) error {
			var h Headset
			if json.Unmarshal(v, &h) == nil && h.UserID == userID {
				out = append(out, &h)
			}
			return nil
		})
	})
	return out, err
}

func (s *Store) HeadsetByID(id string) (*Headset, error) {
	var h Headset
	if err := s.db.View(func(tx *bolt.Tx) error { return get(tx, bucketHeadsets, id, &h) }); err != nil {
		return nil, err
	}
	return &h, nil
}

func (s *Store) DeleteHeadset(id string) error {
	return s.db.Update(func(tx *bolt.Tx) error { return tx.Bucket(bucketHeadsets).Delete([]byte(id)) })
}
