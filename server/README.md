# RinCast Server

Accounts, headset sign-in codes, PC presence and the UDP rendezvous that
introduces a headset to its owner's PCs on other networks. The server never
forwards stream traffic: headset and PC always connect directly (same LAN,
IPv6, hole-punched IPv4 or a router port mapping), so it needs almost no
bandwidth. Local streaming never needs this server.

## Run

```sh
go run . -public-url https://rincast.example.com -rendezvous-host rincast.example.com
# or
docker build -t rincast-server . && docker run -p 8080:8080 -p 38720:38720/udp -v rincast:/data \
  -e RINCAST_PUBLIC_URL=https://rincast.example.com -e RINCAST_RENDEZVOUS_HOST=rincast.example.com rincast-server
```

Put HTTPS in front with a reverse proxy (Caddy, nginx, Apache; there is an Apache example in
[`deploy/apache-reverse-proxy.conf`](deploy/apache-reverse-proxy.conf)) and tell the server which
proxy addresses to trust with `-trust-proxy-cidr` (repeatable or comma-separated), so rate limiting
sees real client IPs from `X-Forwarded-For`. **Loopback (`127.0.0.0/8`, `::1/128`) is always
trusted**, which is all the shipped Apache-on-loopback deployment needs. A forged
`X-Forwarded-For` from any other peer is ignored, so a single boolean can no longer disable every
rate limiter (P1-2). The old `-trust-proxy` / `RINCAST_TRUST_PROXY` is deprecated: it no longer
trusts all `X-Forwarded-For`, and setting it without a CIDR logs a warning that only loopback is
trusted. The proxy must be the only way in. UDP 38720 must be reachable directly, not through a
proxy. Give the rendezvous host an AAAA record as well as an A record (and open UDP 38720
for IPv6 too): clients then register over both, and the server can tell each side where
the other is reachable over IPv6 as well.

| Flag / env | Default | Meaning |
|---|---|---|
| `-http` / `RINCAST_HTTP` | `:8080` | HTTP listen address |
| `-udp` / `RINCAST_UDP` | `:38720` | UDP rendezvous (IPv4 and IPv6) |
| `-data` / `RINCAST_DATA` | `./data` | bbolt database + signing key |
| `-public-url` / `RINCAST_PUBLIC_URL` | `http://localhost:8080` | Base URL shown to users (`/link`) |
| `-rendezvous-host` / `RINCAST_RENDEZVOUS_HOST` | `localhost` | Host clients use for UDP |
| `RINCAST_RENDEZVOUS_PORT` | bound port | Override if UDP is port-mapped |
| `-allow-signups` / `RINCAST_ALLOW_SIGNUPS` | `true` | Allow new accounts. Existing accounts and headset sign-in keep working |
| `-max-users` / `RINCAST_MAX_USERS` | `0` | Stop registration at this many accounts (`0` = no limit) |
| `-trust-proxy-cidr` / `RINCAST_TRUST_PROXY_CIDR` | loopback | CIDR(s) of reverse proxies allowed to set `X-Forwarded-For`; loopback is always trusted (P1-2) |
| `-trust-proxy` / `RINCAST_TRUST_PROXY` | `false` | Deprecated: no longer trusts all `X-Forwarded-For`; use `-trust-proxy-cidr` |
| `-refresh-grace` / `RINCAST_REFRESH_GRACE` | `30s` | Window in which a rotated refresh token still converges to the same pair (P1-5) |
| `-admin-token` / `RINCAST_ADMIN_TOKEN` | empty | Operator token; a bearer of it sees `lockedEmails` on `/health` (P1-3) |
| `-privacy-url` / `RINCAST_PRIVACY_URL` | | Privacy policy link for the account site's footer |
| `-imprint-url` / `RINCAST_IMPRINT_URL` | | Legal notice link for the account site's footer |
| `-terms-url` / `RINCAST_TERMS_URL` | | Terms of service link for the account site's footer and the sign-up form |
| `-download-url` / `RINCAST_DOWNLOAD_URL` | | Where the website's download buttons go. A GitHub releases link (such as `https://github.com/TheReal-Flo/RinCast/releases/latest`) also adds links to the source code |
| `-reset-password <email>` | | Set a new random password, write it to a `0600` file and exit (see below) |
| `-reset-password-file <path>` | `<data>/reset-password.txt` | Where `-reset-password` writes the new password (P2-5) |
| `-healthcheck` | | Probe the local `/api/v1/health` and exit 0/1; for a container `HEALTHCHECK` (P2-9) |
| `-log-file` / `RINCAST_LOG_FILE` | empty (stderr only) | Write logs to this file with size rotation (`0600` mode; open/write failures fall back to stderr) |
| `-log-max-mb` / `RINCAST_LOG_MAX_MB` | `16` | MiB per log file before rotating (only with `-log-file`) |
| `-log-keep` / `RINCAST_LOG_KEEP` | `3` | Rotated backups (`.1`…`.N`) to keep; `0` truncates in place |
| `-relay-max-mb` | | Deprecated and ignored (nothing is relayed); still accepted so old service files keep working |

Your own privacy policy, terms and legal notice can be built into the server: put them in
`web/legal/` as `privacy.html`, `terms.html` and `imprint.html` (with any CSS or images they use)
before building. They are served at `/privacy`, `/terms` and `/imprint` and linked from the website
unless the matching `-…-url` option points elsewhere. The repository doesn't include them.

## Resetting a password

The server doesn't send email, so a forgotten password goes through the operator. Stop the
server (it keeps the database locked), then run the command as the same user with the same
`-data` directory:

```sh
rincast-server -data /path/to/data -reset-password user@example.com
```

It writes a new random password to a `0600` file (`<data>/reset-password.txt` unless
`-reset-password-file` says otherwise) and signs out all of that account's devices. The password is
**never printed to stdout**, so it can't leak into the journal, shell history or a log collector
(P2-5); the command only prints where the file is. Read the file, check who is asking before you
hand the password over, have them change it in their account settings, then delete the file. In
Docker, stop the container first, then run
`docker run --rm -v rincast:/data rincast-server -reset-password user@example.com` and read
`/data/reset-password.txt`.

## Limits and stored data

Per client IP (one IPv6 /64 counts as one), per minute: 20 for register, login, refresh, device
code and account changes; 20 for entering a headset code; 120 for `/device/token`; 30 for
`/connect`; 240 for `/pcs` and everything under it; 300 for the public `/config` and `/info`;
120 UDP rendezvous datagrams. Device-code approvals are also capped per **account** (10/hour), not
just per IP, so a phishing victim's account can't be used to link unbounded headsets (P1-4).

Failed sign-ins back off per **(email, source address)** rather than per email (P1-3): after 5
failures one address is blocked for 30 seconds, doubling to 15 minutes, but only *for that
address* — a remote attacker can no longer lock the real owner out of their own account. A separate
global per-email lock engages only under a distributed attack (50 failures from 5+ distinct sources
within 10 minutes). Counts decay after 15 quiet minutes, and lockouts are logged (hashed) so an
operator can see an attack. Whether or not an account exists, being throttled says nothing about
which emails are registered. Someone guessing passwords can therefore only delay their own
sign-ins; devices that are already signed in aren't affected.

Refresh tokens rotate on every use. A rotated token stays redeemable for a short **grace window**
(`-refresh-grace`, default 30s) and returns the *same* new pair, so a lost response or a duplicate
in-flight refresh converges instead of permanently signing a device out; a replay *after* the window
is treated as theft and revokes that session's whole token family (P1-5). Refresh-token records are
capped per account (100, oldest and consumed first) so one account looping login can't grow the
bucket without bound (P1-6). An account can link 25 PCs and 25 headsets.

Emails are normalized to lowercase (local part included), so `Alice@x.com` and `alice@x.com` are the
same account; registration requires a dotted domain (`a@b` is rejected) and does no IDNA, so
non-ASCII addresses are unsupported (P2-13).

The database holds each account's email, name and password hash (argon2id), its PCs' and
headsets' names, models and last-seen times, and hashes of refresh tokens with their device names.
Refresh tokens are stored only as SHA-256 hashes; the grace-window pair is cached in memory only,
never on disk. PC addresses are held in memory only, while the PC is online. Users can download
their data and delete their account from the account site.

## API summary

All endpoints are JSON under `/api/v1`.

- `POST /auth/register`, `/auth/login`, `/auth/refresh` (rotating refresh tokens), `/auth/logout`
- `GET/PATCH /me`. Changing the password signs out every other session.
- `DELETE /me {password}` removes the account, its tokens, PCs and headsets.
- `GET /me/export` returns the user's stored data, without password or token hashes.
- `GET /info` (public): server info, plus `privacyUrl`, `termsUrl` and `imprintUrl` when set.
- Headset sign-in (device code flow): `POST /device/code` → show `userCode`; user approves at
  `/link` (web) or in the PC streamer; headset polls `POST /device/token`.
- PCs: `POST /pcs` (register), `POST /pcs/{id}/heartbeat`, `GET /pcs/{id}/events?wait=25` (long-poll), `GET /pcs`, `DELETE /pcs/{id}`
- `POST /connect {pcId}` → session id, per-session secret, rendezvous token (`relayToken` for
  compatibility) and the PC's advertised addresses; the PC gets a `connect` event.

UDP rendezvous: datagrams prefixed with `RCRV` + JSON (`register`, `ping`). A `ping` is only
answered if the reply is no larger than the request, so pad it to 100 bytes with any extra JSON
field. A side
registers with its token and the addresses it can be reached on (LAN, global IPv6,
router port mapping). The server adds the address it saw the side send from and sends
each side the other's full list, so both punch toward every address at once. Any other
datagram is dropped: there is no relay.

## Test

```sh
go vet ./...
go build ./...
go test -race -count=2 -shuffle=on ./...   # what CI runs (P1-8); -race needs a C toolchain
```

`GET /api/v1/health` is unauthenticated and returns `{ok,time}`; with `-admin-token` set, a request
carrying `Authorization: Bearer <token>` also gets `lockedEmails` (how many accounts are under a
distributed-attack lock) for operator visibility (P1-3).
