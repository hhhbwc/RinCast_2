#!/usr/bin/env python3
"""One-command RinCast diagnostics exporter (PC logs + settings + preflight + optional headset).

Collects read-only diagnostics into a single zip plus a human-readable SUMMARY.md:
  * PC logs: streamer.log, streamer.previous.log, streamer.previous2.log, streamer.previous3.log, hmd-*.log, and SteamVR vrserver.txt when present (optional --since)
  * PC settings.json (redacted), tools/preflight.py --json output
  * optional headset via adb: logcat, package version/install time, relevant getprop lines
  * triage.py timeline/summary and key input/audio/IME/hand-switch events

Everything is pure standard library and works under `python -I`. Nothing is uploaded.
Sensitive key values and Bearer tokens are always masked and counted in manifest.json;
--redact-ips optionally masks the last two octets of IPv4 addresses.
Run `--selftest` to validate export + redaction + archive layout on synthetic logs.
"""
from __future__ import annotations

import argparse
import importlib.util
import json
import os
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import zipfile
from datetime import date, datetime, time as dtime
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
TOOLS = Path(__file__).resolve().parent
DEFAULT_OUT_DIR = REPO / "dist" / "diagnostics"
LOG_NAMES = ("streamer.log", "streamer.previous.log", "streamer.previous2.log", "streamer.previous3.log")

# ---------------------------------------------------------------------------
# Redaction
# ---------------------------------------------------------------------------
_CANON_KEYS = {
    "devicesecret": "deviceSecret",
    "refreshtoken": "refreshToken",
    "accesstoken": "accessToken",
    "idtoken": "idToken",
    "authtoken": "authToken",
    "connectsecret": "connectSecret",
    "sessiontoken": "sessionToken",
    "sessionsecret": "sessionSecret",
    "clientsecret": "clientSecret",
    "apikey": "apiKey",
    "api-key": "api-key",
    "api_key": "api_key",
    "privatekey": "privateKey",
    "token": "token",
    "secret": "secret",
    "password": "password",
    "passwd": "passwd",
    # PC settings.json persists the DPAPI-wrapped cloud refresh token under this key;
    # the wrapped blob must not leave the machine inside a diagnostics zip either.
    "cloudrefreshtokenprotected": "cloudRefreshTokenProtected",
}
_KEY_ALT = "|".join(sorted(set(_CANON_KEYS.values()), key=len, reverse=True))
# Authorization headers can carry "Bearer <token>" with spaces; consume the whole credential
# so only "Bearer" is not masked while the token leaks.
_AUTHZ_RE = re.compile(
    r'(?i)\b(?P<prefix>Authorization"?\s*[:=]\s*"?)(?P<scheme>(?:Bearer|Basic|Token)\s+)?(?P<value>[^\s,;\"\'\r\n]+)')
_BEARER_RE = re.compile(r"(?i)\b(?P<prefix>Bearer\s+)(?P<value>[A-Za-z0-9._~+/=-]+)")
_KV_RE = re.compile(
    r'(?i)(?P<prefix>"?\b(?:' + _KEY_ALT + r')\b"?\s*[:=]\s*)'
    r'(?P<value>"(?:[^"\\]|\\.)*"|\'(?:[^\'\\]|\\.)*\'|[^\s,;}\]]+)')
_KV_KEY_RE = re.compile(r'(?i)(' + _KEY_ALT + r')')
_OCTET = r"(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)"
_IPV4_RE = re.compile(rf"\b({_OCTET})\.({_OCTET})\.({_OCTET})\.({_OCTET})\b")
_V4 = rf"(?:{_OCTET}\.){{3}}{_OCTET}"
_IPV6_RE = re.compile(
    rf"(?<![0-9a-zA-Z_:])(?:"
    rf"(?:[0-9a-f]{{1,4}}:){{6}}{_V4}"
    rf"|::(?:[0-9a-f]{{1,4}}:){{0,5}}{_V4}"
    rf"|(?:[0-9a-f]{{1,4}}:){{1,5}}(?::[0-9a-f]{{1,4}}){{0,4}}:{_V4}"
    rf"|(?:[0-9a-f]{{1,4}}:){{1,6}}:{_V4}"
    rf"|(?:(?:[0-9a-f]{{1,4}}:){{7}}[0-9a-f]{{1,4}}"
    rf"|(?:[0-9a-f]{{1,4}}:){{1,7}}:"
    rf"|(?:[0-9a-f]{{1,4}}:){{1,6}}(?::[0-9a-f]{{1,4}}){{1,6}}"
    rf"|::(?:[0-9a-f]{{1,4}}:){{0,6}}[0-9a-f]{{1,4}})(?![0-9a-zA-Z_:])(?!\.\d)"
    rf")(?![0-9a-zA-Z_])(?!\.\d)",
    re.IGNORECASE,
)
_URL_CRED_RE = re.compile(
    r"(?i)\b([a-z][a-z0-9+.-]*://)([^/@\s?#]+):([^/@\s?#]+)@"
)
_QUERY_TOKEN_RE = re.compile(
    r"(?i)([?&](?:access_?token|refresh_?token|id_?token|auth_?token|api_?key|token|secret|password|passwd)=)([^&#\s\"']+)"
)
_WIN_USER_PATH_RE = re.compile(
    r"(?i)(?:"
    r"\\\\[^\\/\s\"']+[\\/](?:[^\\/\s\"']+[\\/])?Users[\\/](?P<unc_user>[^\\/\s\"']+)"
    r"|(?:\\\\\\\\[^\\/\s\"']+(?:\\\\[^\\/\s\"']+)?\\\\\\\\Users\\\\\\\\(?P<unc_esc_user>[^\\/\s\"'\\]+))"
    r"|(?:[A-Za-z]:\\\\Users\\\\(?P<win_esc_user>[^\\/\s\"'\\]+))"
    r"|(?:[A-Za-z]:[\\/]+Users[\\/]+(?P<win_user>[^\\/\s\"'/]+))"
    r")"
)
_CLOUD_USER_RE = re.compile(
    r'(?i)(?P<prefix>\b"?cloud(?:UserName|Email)"?\s*[:=]\s*)'
    r'(?P<value>"[^"\r\n]*"|\'[^\'\r\n]*\'|[^\s,;}]+)'
)

MAX_TEXT_READ_BYTES = 16 * 1024 * 1024
_READ_CHUNK_BYTES = 256 * 1024


def _redacted_value(value: str) -> str:
    if value.startswith('"') and value.endswith('"'):
        return '"<redacted>"'
    if value.startswith("'") and value.endswith("'"):
        return "'<redacted>'"
    return "<redacted>"


def redact_text(text: str, redact_ips: bool = False):
    """Mask sensitive values/Bearer tokens (and optionally IPv4 host octets).

    Returns (new_text, counts) where counts maps a rule name to occurrences masked.
    """
    counts: dict[str, int] = {}

    def bump(name: str, n: int = 1) -> None:
        counts[name] = counts.get(name, 0) + n

    def authz_sub(m: re.Match) -> str:
        bump("authorization")
        if m.group("scheme") and m.group("scheme").strip().lower() == "bearer":
            bump("bearer")
        return m.group("prefix") + "<redacted>"

    text = _AUTHZ_RE.sub(authz_sub, text)

    def bearer_sub(m: re.Match) -> str:
        bump("bearer")
        return m.group("prefix") + "<redacted>"

    text = _BEARER_RE.sub(bearer_sub, text)

    def kv_sub(m: re.Match) -> str:
        prefix = m.group("prefix")
        val = m.group("value")
        if val.strip('"').strip("'") == "<redacted>":
            return m.group(0)
        km = _KV_KEY_RE.search(prefix)
        canon = _CANON_KEYS.get(km.group(1).lower() if km else "", "token")
        bump(canon)
        return prefix + _redacted_value(val)

    text = _KV_RE.sub(kv_sub, text)

    def url_cred_sub(m: re.Match) -> str:
        bump("url_credentials")
        return f"{m.group(1)}<redacted>:<redacted>@"

    text = _URL_CRED_RE.sub(url_cred_sub, text)

    def query_tok_sub(m: re.Match) -> str:
        bump("token")
        return f"{m.group(1)}<redacted>"

    text = _QUERY_TOKEN_RE.sub(query_tok_sub, text)

    def win_user_sub(m: re.Match) -> str:
        user = (
            m.group("unc_user")
            or m.group("unc_esc_user")
            or m.group("win_esc_user")
            or m.group("win_user")
            or ""
        )
        if not user:
            return m.group(0)
        bump("user_path")
        full = m.group(0)
        idx = full.rfind(user)
        if idx == -1:
            return full
        return full[:idx] + "<redacted>" + full[idx + len(user):]

    text = _WIN_USER_PATH_RE.sub(win_user_sub, text)

    def cloud_user_sub(m: re.Match) -> str:
        val = m.group("value")
        if val.strip('"').strip("'") == "<redacted>":
            return m.group(0)
        bump("cloudEmail" if "cloudemail" in m.group("prefix").lower() else "cloudUserName")
        return m.group("prefix") + _redacted_value(val)

    text = _CLOUD_USER_RE.sub(cloud_user_sub, text)

    if redact_ips:
        def ipv6_sub(m: re.Match) -> str:
            bump("ipv6")
            return "<ipv6-redacted>"

        text = _IPV6_RE.sub(ipv6_sub, text)

        def ip_sub(m: re.Match) -> str:
            bump("ipv4")
            return f"{m.group(1)}.{m.group(2)}.x.x"

        text = _IPV4_RE.sub(ip_sub, text)
    return text, counts


def _is_safe_regular_file(path: Path) -> tuple[bool, str, os.stat_result | None]:
    try:
        st = os.lstat(path)
    except OSError as e:
        return False, f"lstat failed: {e}", None
    if stat.S_ISLNK(st.st_mode):
        return False, "symlink rejected", st
    if not stat.S_ISREG(st.st_mode):
        return False, "not a regular file", st
    return True, "", st


def _read_text_bounded(path: Path, max_bytes: int = MAX_TEXT_READ_BYTES) -> tuple[str, str | None]:
    ok, reason, lst = _is_safe_regular_file(path)
    if not ok or lst is None:
        raise OSError(reason or "unsafe file")
    flags = os.O_RDONLY | getattr(os, "O_BINARY", 0) | getattr(os, "O_NOFOLLOW", 0)
    fd = os.open(path, flags)
    try:
        fst = os.fstat(fd)
        if not stat.S_ISREG(fst.st_mode):
            raise OSError("opened fd is not a regular file")
        if (lst.st_dev, lst.st_ino) != (fst.st_dev, fst.st_ino):
            raise OSError("TOCTOU inode mismatch")
        truncated_note: str | None = None
        chunks: list[bytes] = []
        total = 0
        if fst.st_size > max_bytes:
            skip = fst.st_size - max_bytes
            os.lseek(fd, skip, os.SEEK_SET)
            truncated_note = f"[truncated: kept last {max_bytes} of {fst.st_size} bytes]\n"
        while total < max_bytes:
            to_read = min(_READ_CHUNK_BYTES, max_bytes - total)
            buf = os.read(fd, to_read)
            if not buf:
                break
            chunks.append(buf)
            total += len(buf)
        text = b"".join(chunks).decode("utf-8", errors="replace")
        if truncated_note:
            text = truncated_note + text
        return text, truncated_note
    finally:
        os.close(fd)


# ---------------------------------------------------------------------------
# Logs / dates / collection helpers
# ---------------------------------------------------------------------------
_PC_TS_RE = re.compile(r"^(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2})")
_HMD_TS_RE = re.compile(r"^\[(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2})(?:\.\d+)?\]")


def data_dir_default() -> Path:
    custom = os.environ.get("RINCAST_DATA_DIR")
    if custom:
        return Path(custom)
    return Path(os.environ.get("LOCALAPPDATA", str(Path.home() / "AppData" / "Local"))) / "RinCast"


def parse_since(value: str) -> datetime:
    """Parse YYYY-MM-DD (midnight) or YYYY-MM-DD[THH:MM[:SS]] into a naive local datetime."""
    text = value.strip()
    if not text:
        raise ValueError("empty --since value")
    if re.fullmatch(r"\d{4}-\d{2}-\d{2}", text):
        return datetime.combine(date.fromisoformat(text), dtime.min)
    cleaned = text.replace("Z", "").replace(" ", "T")
    dt = datetime.fromisoformat(cleaned)
    return dt.replace(tzinfo=None)


def _line_ts(line: str):
    m = _PC_TS_RE.match(line) or _HMD_TS_RE.match(line)
    if not m:
        return None
    try:
        return datetime.strptime(m.group(1), "%Y-%m-%d %H:%M:%S")
    except ValueError:
        return None


def filter_log_lines(text: str, since: datetime | None) -> str:
    """Keep lines on/after `since`; continuation lines follow their preceding kept line."""
    if since is None:
        return text
    kept: list[str] = []
    prefix: list[str] = []
    last_keep = False
    saw_ts = False
    for line in text.splitlines(keepends=True):
        if not saw_ts and line.startswith("[truncated: "):
            prefix.append(line)
            continue
        ts = _line_ts(line)
        if ts is not None:
            saw_ts = True
            last_keep = ts >= since
            if last_keep:
                kept.append(line)
        elif last_keep:
            kept.append(line)
    if not saw_ts:
        return text  # caller decides by mtime when a file has no timestamps at all
    if not kept:
        return ""
    return "".join(prefix + kept)


_VRSERVER_TS_RE = None


def _parse_vrserver_ts(line: str) -> datetime | None:
    global _VRSERVER_TS_RE
    if _VRSERVER_TS_RE is None:
        import re as _re
        _VRSERVER_TS_RE = _re.compile(
            r"^(?:Mon|Tue|Wed|Thu|Fri|Sat|Sun)\s+([A-Z][a-z]{2}\s+\d{1,2}\s+\d{4}\s+\d{2}:\d{2}:\d{2})(?:\.(\d{1,6}))?"
        )
    m = _VRSERVER_TS_RE.match(line)
    if not m:
        return None
    try:
        dt = datetime.strptime(m.group(1), "%b %d %Y %H:%M:%S")
    except ValueError:
        return None
    frac = m.group(2)
    if frac:
        dt = dt.replace(microsecond=int(frac.ljust(6, "0")[:6]))
    return dt


_orig_line_ts = _line_ts


def _line_ts(line: str) -> datetime | None:  # noqa: F811
    ts = _orig_line_ts(line)
    if ts is not None:
        return ts
    return _parse_vrserver_ts(line)


def _discover_steam_logs_dirs() -> list[Path]:
    import os as _os
    candidates: list[Path] = []
    try:
        import winreg as _winreg
        reg_specs = (
            (_winreg.HKEY_CURRENT_USER, r"Software\Valve\Steam", "SteamPath"),
            (_winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\WOW6432Node\Valve\Steam", "InstallPath"),
            (_winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\Valve\Steam", "InstallPath"),
        )
        for root_key, subkey, value_name in reg_specs:
            try:
                with _winreg.OpenKey(root_key, subkey) as k:
                    val, _ = _winreg.QueryValueEx(k, value_name)
                    if isinstance(val, str) and val.strip():
                        candidates.append(Path(val.strip()) / "logs")
            except OSError:
                continue
    except ImportError:
        pass
    pf86 = _os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")
    candidates.append(Path(pf86) / "Steam" / "logs")
    seen: set[str] = set()
    unique: list[Path] = []
    for d in candidates:
        key = str(d).lower()
        if key not in seen and d.is_dir():
            seen.add(key)
            unique.append(d)
    return unique


def _pull_adb_hmd_logs(adb_exe: str, serial: str, timeout: int = 15) -> list[tuple[str, bytes]]:
    import subprocess as _sp
    pulled: list[tuple[str, bytes]] = []
    for name in ("rincast-hmd.log", "rincast-hmd.log.old", "rincast-hmd.log.old2", "rincast-hmd.log.old3"):
        try:
            proc = _sp.run(
                [adb_exe, "-s", serial, "exec-out", "run-as", "app.rincast.vr", "cat", f"files/{name}"],
                capture_output=True,
                timeout=timeout,
                check=False,
            )
            if proc.returncode == 0 and proc.stdout:
                pulled.append((name, proc.stdout))
        except (OSError, _sp.SubprocessError):
            continue
    return pulled


def _has_timestamped_lines(text: str) -> bool:
    return any(_line_ts(ln) is not None for ln in text.splitlines())


def _candidate_log_paths(logs_dir: Path, include_steam: bool = True) -> list[Path]:
    out: list[Path] = []
    if logs_dir.is_dir():
        for name in LOG_NAMES:
            p = logs_dir / name
            if p.is_file():
                out.append(p)
        try:
            out.extend(sorted(p for p in logs_dir.glob("hmd-*.log") if p.is_file()))
        except OSError:
            pass
    if include_steam:
        for steam_logs in _discover_steam_logs_dirs():
            for name in ("vrserver.txt", "vrserver.previous.txt"):
                p = steam_logs / name
                if p.is_file():
                    out.append(p)
            if out and out[-1].parent == steam_logs:
                break
    return out


def _safe_name(text: str) -> str:
    return re.sub(r"[^A-Za-z0-9._-]+", "_", text).strip("._") or "device"


# ---------------------------------------------------------------------------
# ADB text helpers
# ---------------------------------------------------------------------------
def extract_package_summary(text: str) -> str:
    """Keep only version / install-time lines from `dumpsys package app.rincast.vr`."""
    wanted = re.compile(r"^\s*(?:versionCode|versionName|firstInstallTime|lastUpdateTime)=")
    lines = [ln.strip() for ln in text.splitlines() if wanted.match(ln)]
    # versionCode line can include minSdk/targetSdk; keep it as-is but dedupe repeated lines.
    seen: set[str] = set()
    unique = [ln for ln in lines if not (ln in seen or seen.add(ln))]
    return "\n".join(unique)


_PROP_KEY_RE = re.compile(
    r"(?i)(ro\.product\.(?:model|manufacturer|brand|device)|ro\.build\.version\.(?:release|sdk|incremental)|"
    r"ro\.build\.display|ro\.boot\.hardware|hardware\.egl|refresh|fps|display|density)")


def extract_relevant_props(text: str) -> str:
    """Keep model / OS version / display-refresh related getprop lines."""
    lines = [ln.strip() for ln in text.splitlines() if _PROP_KEY_RE.search(ln)]
    return "\n".join(lines)


def _find_adb(explicit: str | None) -> str | None:
    if explicit:
        return explicit if Path(explicit).is_file() else None
    found = shutil.which("adb")
    if found:
        return found
    for cand in (r"D:\platform-tools\adb.exe", r"C:\platform-tools\adb.exe"):
        if Path(cand).is_file():
            return cand
    return None


def _run_adb(adb: str, serial: str, args: list[str], timeout: int = 45):
    try:
        proc = subprocess.run([adb, "-s", serial, *args], capture_output=True, text=True,
                              encoding="utf-8", errors="replace", timeout=timeout)
        return proc.returncode == 0, proc.stdout + (("\n" + proc.stderr) if proc.stderr.strip() else "")
    except (OSError, subprocess.SubprocessError) as e:
        return False, str(e)


def collect_preflight(timeout: int = 180):
    """Run tools/preflight.py --json into a temp file; returns dict with json/stdout/exit."""
    preflight = TOOLS / "preflight.py"
    if not preflight.is_file():
        return {"json": json.dumps({"error": "tools/preflight.py not found"}, ensure_ascii=False),
                "stdout": "", "exit": -1}
    with tempfile.TemporaryDirectory(prefix="rincast-preflight-") as td:
        out_json = Path(td) / "preflight.json"
        try:
            proc = subprocess.run(
                [sys.executable, "-I", str(preflight), "--json", str(out_json)],
                capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=timeout)
            raw = out_json.read_text(encoding="utf-8", errors="replace") if out_json.exists() else ""
            if not raw:
                raw = json.dumps({"error": "preflight produced no JSON", "exit": proc.returncode},
                                 ensure_ascii=False)
            stdout = proc.stdout + (("\n[stderr]\n" + proc.stderr) if proc.stderr.strip() else "")
            return {"json": raw, "stdout": stdout, "exit": proc.returncode}
        except (OSError, subprocess.SubprocessError) as e:
            return {"json": json.dumps({"error": f"preflight failed to run: {e}"}, ensure_ascii=False),
                    "stdout": "", "exit": -1}


# ---------------------------------------------------------------------------
# Triage and key events
# ---------------------------------------------------------------------------
def _load_triage():
    spec = importlib.util.spec_from_file_location("rincast_triage_export", TOOLS / "triage.py")
    if spec is None or spec.loader is None:
        raise RuntimeError("cannot load tools/triage.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


_EVENT_RULES = [
    ("input_refused", "输入被拒 (input refused)", re.compile(r"input refused", re.I)),
    ("input_works_again", "输入恢复 (input works again)", re.compile(r"input works again", re.I)),
    ("pipe_closed", "CaptureHost 管道断开 (CaptureHost pipe closed)", re.compile(r"CaptureHost pipe closed", re.I)),
    ("ctrl_alt_del", "Ctrl+Alt+Del", re.compile(r"Ctrl\+Alt\+Del", re.I)),
    ("ime_cannot_read", "输入法读不了前台窗口 (Input method: cannot read)",
     re.compile(r"Input method: cannot read", re.I)),
    ("hand_flap", "手柄/手势抖动 ((a flap))", re.compile(r"\(a flap\)", re.I)),
]

_TEN_SEC_RE = re.compile(r"^(AudioStreamer|MicPlayer|AudioPlayer|MicCapture) 10s:")
_LEVEL_INF_RE = re.compile(r"(?:^|\s)level=-inf(?:\s|$)")
_KIND_LABELS = {
    "AudioStreamer": "PC 声音 → 头显",
    "MicPlayer": "头显麦克风 → PC",
    "AudioPlayer": "头显扬声器",
    "MicCapture": "头显麦克风采集",
}


def find_silent_runs(entries: list[dict]) -> list[dict]:
    """Find consecutive 10 s audio lines with level=-inf per source/kind (>=2 lines)."""
    active: dict[tuple[str, str], dict] = {}
    runs: list[dict] = []

    def flush(key):
        cur = active.pop(key, None)
        if cur and cur["lines"] >= 2:
            cur["seconds"] = cur["lines"] * 10
            runs.append(cur)

    for e in entries:
        m = _TEN_SEC_RE.match(e["msg"])
        if not m:
            continue
        kind = m.group(1)
        key = (e["source"], kind)
        silent = bool(_LEVEL_INF_RE.search(e["msg"]))
        cur = active.get(key)
        if not silent:
            if cur:
                flush(key)
            continue
        ts = e["ts"]
        if cur and (ts - cur["last_ts"]).total_seconds() <= 25.0:
            cur["last_ts"] = ts
            cur["end"] = e["ts_raw"]
            cur["lines"] += 1
        else:
            if cur:
                flush(key)
            active[key] = {"source": e["source"], "kind": kind, "start": e["ts_raw"],
                           "end": e["ts_raw"], "last_ts": ts, "lines": 1}
    for key in list(active):
        flush(key)
    runs.sort(key=lambda r: r["start"])
    return runs


def build_summary(entries, triage_render: str, options: dict, log_names: list[str],
                  skipped: list[dict], filtered_out: list[dict], redaction_totals: dict) -> tuple[str, dict]:
    event_lists: dict[str, list[dict]] = {key: [] for key, _, _ in _EVENT_RULES}
    for e in entries:
        for key, _label, rx in _EVENT_RULES:
            if rx.search(e["msg"]):
                event_lists[key].append(e)
    silent_runs = find_silent_runs(entries)

    lines: list[str] = ["# RinCast 诊断摘要", ""]
    lines.append(f"- 生成时间：{datetime.now().strftime('%Y-%m-%d %H:%M:%S')}")
    if options.get("since"):
        lines.append(f"- 日志起始过滤：{options['since']}")
    if options.get("redact_ips"):
        lines.append("- 已启用 `--redact-ips`：IPv4 后两段已打码")
    if options.get("adb"):
        lines.append(f"- 头显 ADB 序列号：{', '.join(options['adb'])}")
    lines.append(f"- 打包日志文件（{len(log_names)}）：" + (", ".join(log_names) if log_names else "（无）"))
    if redaction_totals:
        parts = [f"{k}={v}" for k, v in sorted(redaction_totals.items())]
        lines.append("- 脱敏统计：" + ", ".join(parts) + "（逐文件计数见 manifest.json）")
    else:
        lines.append("- 脱敏统计：未命中敏感内容")
    if skipped:
        lines.append(f"- 跳过/读取失败（{len(skipped)} 项，见 manifest.json）：")
        for s in skipped[:10]:
            lines.append(f"  - {s.get('path', '?')}: {s.get('reason', '')}")
    if filtered_out:
        lines.append(f"- 因 `--since` 排除的日志（{len(filtered_out)} 个）：" +
                     ", ".join(Path(s["path"]).name for s in filtered_out[:8]) +
                     (" …" if len(filtered_out) > 8 else ""))
    lines += ["", "## 1. 关键事件", ""]
    for key, label, _rx in _EVENT_RULES:
        evs = event_lists[key]
        lines.append(f"### {label}（{len(evs)}）")
        if not evs:
            lines.append("- （无）")
        else:
            for e in evs[:200]:
                lines.append(f"- [{e['ts_raw']}] {e['source']}: {e['msg']}")
            if len(evs) > 200:
                lines.append(f"- …其余 {len(evs) - 200} 条已省略")
        lines.append("")
    lines.append(f"### 连续无声的 10 秒行（{len(silent_runs)} 段）")
    if not silent_runs:
        lines.append("- （无）")
    else:
        for r in silent_runs:
            label = _KIND_LABELS.get(r["kind"], r["kind"])
            lines.append(
                f"- [{r['source']}] {label}：连续 {r['seconds']} 秒无声"
                f"（{r['start']} 至 {r['end']}，{r['lines']} 条 10 秒行 level=-inf）")
    lines += ["", "## 2. triage.py 时间线摘要", "", "```text", triage_render.strip() or "(empty)", "```", ""]
    counts = {
        "key_events": {key: len(v) for key, v in event_lists.items()},
        "silent_runs": len(silent_runs),
        "silent_seconds": sum(r["seconds"] for r in silent_runs),
    }
    return "\n".join(lines), counts


# ---------------------------------------------------------------------------
# Export
# ---------------------------------------------------------------------------
def export_diagnostics(logs_dir: Path, data_dir: Path, out_dir: Path, *,
                       since: datetime | None = None, redact_ips: bool = False,
                       adb_serials: list[str] | None = None, adb_path: str | None = None,
                       run_preflight: bool = True, timeout: int = 45,
                       include_steam: bool = True) -> dict:
    adb_serials = list(adb_serials or [])
    redaction_totals: dict[str, int] = {}
    manifest_files: list[dict] = []
    skipped: list[dict] = []
    filtered_out: list[dict] = []
    log_names: list[str] = []

    def display_serial(serial: str) -> str:
        if not redact_ips:
            return serial
        out = _IPV6_RE.sub("<ipv6-redacted>", serial)
        return _IPV4_RE.sub(lambda m: f"{m.group(1)}.{m.group(2)}.x.x", out)

    with tempfile.TemporaryDirectory(prefix="rincast-diag-") as td:
        stage = Path(td)

        def add_text(arcname: str, text: str, *, apply_redaction: bool = True, note: str | None = None) -> str:
            # Normalize CRLF for stable zip text; redact unless already redacted.
            text = text.replace("\r\n", "\n").replace("\r", "\n")
            counts: dict[str, int] = {}
            if apply_redaction:
                text, counts = redact_text(text, redact_ips)
            dest = stage / Path(arcname)
            dest.parent.mkdir(parents=True, exist_ok=True)
            with open(dest, "w", encoding="utf-8", newline="\n") as fh:
                fh.write(text)
            if counts:
                for k, v in counts.items():
                    redaction_totals[k] = redaction_totals.get(k, 0) + v
            entry: dict[str, object] = {"path": arcname, "bytes": dest.stat().st_size, "redactions": counts}
            if note:
                entry["truncated"] = note
            manifest_files.append(entry)
            return text

        # 1) PC logs (read-only; a locked/unreadable file is skipped, never blocks the exporter).
        if not logs_dir.is_dir():
            skipped.append({"path": str(logs_dir), "reason": "logs directory not found"})
        for path in _candidate_log_paths(logs_dir, include_steam=include_steam):
            arc = f"logs/{path.name}"
            ok_file, reason, st_info = _is_safe_regular_file(path)
            if not ok_file or st_info is None:
                skipped.append({"path": arc, "reason": reason})
                continue
            try:
                text, read_note = _read_text_bounded(path)
            except OSError as e:
                skipped.append({"path": arc, "reason": f"read failed: {e}"})
                continue
            if since is not None:
                if _has_timestamped_lines(text):
                    text = filter_log_lines(text, since)
                else:
                    try:
                        if datetime.fromtimestamp(st_info.st_mtime) < since:
                            text = ""
                    except OSError:
                        pass
                if not text.strip():
                    filtered_out.append({"path": arc, "reason": "no lines on/after --since"})
                    continue
            add_text(arc, text, note=read_note)
            log_names.append(path.name)

        # 2) PC settings.json (redacted), never pull headset settings from the device.
        settings_path = data_dir / "settings.json"
        ok_s, reason_s, _ = _is_safe_regular_file(settings_path)
        if ok_s:
            try:
                s_text, s_note = _read_text_bounded(settings_path)
                add_text("pc/settings.json", s_text, note=s_note)
            except OSError as e:
                skipped.append({"path": "pc/settings.json", "reason": f"read failed: {e}"})
        elif settings_path.exists() or settings_path.is_symlink():
            skipped.append({"path": "pc/settings.json", "reason": reason_s})
        else:
            skipped.append({"path": "pc/settings.json", "reason": f"not found: {settings_path}"})

        # 3) preflight --json (read-only environment probes).
        preflight_exit = None
        if run_preflight:
            pf = collect_preflight()
            preflight_exit = pf.get("exit")
            add_text("pc/preflight.json", pf.get("json", "") or "{}\n")
            if pf.get("stdout"):
                add_text("pc/preflight.txt", pf["stdout"])

        # 4) Optional headset collection via adb.
        if adb_serials:
            adb = _find_adb(adb_path)
            if not adb:
                skipped.append({"path": "hmd", "reason": "adb executable not found"})
            else:
                for serial in adb_serials:
                    shown_serial = display_serial(serial)
                    safe = _safe_name(shown_serial)
                    base = f"hmd/{safe}"
                    ok, out = _run_adb(adb, serial, ["logcat", "-d", "-v", "threadtime"], timeout)
                    if ok:
                        add_text(f"{base}/logcat.txt", out)
                    else:
                        skipped.append({"path": f"{base}/logcat.txt",
                                        "reason": "adb logcat failed: " + out.strip()[:200]})
                    ok, out = _run_adb(adb, serial, ["shell", "dumpsys", "package", "app.rincast.vr"], timeout)
                    if ok:
                        summary = extract_package_summary(out) or "(no package/version lines in dumpsys output)\n"
                        add_text(f"{base}/package.txt", summary)
                    else:
                        skipped.append({"path": f"{base}/package.txt",
                                        "reason": "adb dumpsys failed: " + out.strip()[:200]})
                    ok, out = _run_adb(adb, serial, ["shell", "getprop"], timeout)
                    if ok:
                        props = extract_relevant_props(out) or "(no matching getprop keys)\n"
                        add_text(f"{base}/getprop.txt", props)
                    else:
                        skipped.append({"path": f"{base}/getprop.txt",
                                        "reason": "adb getprop failed: " + out.strip()[:200]})
                    try:
                        pulled = _pull_adb_hmd_logs(adb, serial, timeout=min(timeout, 30))
                    except Exception as e:
                        skipped.append({"path": f"{base}/app_logs",
                                        "reason": f"adb hmd log pull failed: {e}"})
                        pulled = []
                    for log_name, raw_bytes in pulled:
                        pull_note = None
                        if len(raw_bytes) > MAX_TEXT_READ_BYTES:
                            pull_note = f"kept last {MAX_TEXT_READ_BYTES} of {len(raw_bytes)} bytes"
                            bounded = raw_bytes[-MAX_TEXT_READ_BYTES:]
                            decoded = f"[truncated: {pull_note}]\n" + bounded.decode("utf-8", errors="replace")
                        else:
                            decoded = raw_bytes.decode("utf-8", errors="replace")
                        add_text(f"{base}/app_logs/{_safe_name(log_name)}", decoded, note=pull_note)

        # 5) triage + key events from the redacted staging logs only.
        triage = _load_triage()
        staged_logs = stage / "logs"
        entries = triage.collect_entries([staged_logs]) if staged_logs.is_dir() else []
        report = triage.analyze(entries)
        triage_render = triage.render(report)
        add_text("triage.txt", triage_render + "\n", apply_redaction=False)
        options = {"since": since.isoformat(sep=" ") if since else None,
                   "redact_ips": bool(redact_ips), "adb": [display_serial(s) for s in adb_serials]}
        summary_text, summary_counts = build_summary(entries, triage_render, options, log_names,
                                                     skipped, filtered_out, redaction_totals)
        # SUMMARY is built only from already-redacted staging logs; do not count its mentions again.
        add_text("SUMMARY.md", summary_text, apply_redaction=False)
        # SUMMARY may add redaction counts if a message token wasn't already masked; refresh totals
        # already happened inside add_text.

        manifest = {
            "tool": "export-diagnostics.py",
            "version": 1,
            "generated_at": datetime.now().astimezone().isoformat(timespec="seconds"),
            "options": options,
            "preflight_exit_code": preflight_exit,
            "files": manifest_files,
            "redaction_totals": dict(sorted(redaction_totals.items())),
            "skipped": skipped,
            "filtered_out": filtered_out,
            "summary": summary_counts,
            "triage_health": report.get("health", {}),
        }
        man_path = stage / "manifest.json"
        with open(man_path, "w", encoding="utf-8", newline="\n") as fh:
            json.dump(manifest, fh, ensure_ascii=False, indent=2)
            fh.write("\n")

        out_dir.mkdir(parents=True, exist_ok=True)
        stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
        zip_path = out_dir / f"RinCast-diag-{stamp}.zip"
        suffix = 2
        while zip_path.exists():
            zip_path = out_dir / f"RinCast-diag-{stamp}-{suffix}.zip"
            suffix += 1
        with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=7) as zf:
            for p in sorted(stage.rglob("*")):
                ok_p, _reason_p, _st_p = _is_safe_regular_file(p)
                if ok_p:
                    zf.write(p, p.relative_to(stage).as_posix())
        return {"zip_path": str(zip_path.resolve()), "manifest": manifest, "summary": summary_text,
                "out_dir": str(out_dir.resolve())}


# ---------------------------------------------------------------------------
# Self-test
# ---------------------------------------------------------------------------
def selftest() -> int:
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except (AttributeError, OSError):
        pass

    # Pure helpers.
    cleaned, counts = redact_text(
        'line "deviceSecret":"abc" refreshToken=xyz Authorization: Bearer tok123 '
        'standalone Bearer aaa.bbb "token": "zzz" 192.168.6.119:5555', redact_ips=True)
    for secret in ("abc", "xyz", "tok123", "aaa.bbb", "zzz", "192.168.6.119"):
        assert secret not in cleaned, f"redaction leak: {secret} in {cleaned!r}"
    assert "192.168.x.x:5555" in cleaned, cleaned
    assert counts.get("deviceSecret") == 1 and counts.get("refreshToken") == 1, counts
    assert counts.get("authorization") == 1 and counts.get("bearer") == 2, counts
    assert counts.get("token") == 1 and counts.get("ipv4") == 1, counts
    red_off, c2 = redact_text("host 10.0.0.5", redact_ips=False)
    assert red_off == "host 10.0.0.5" and not c2, (red_off, c2)
    extra_clean, extra_counts = redact_text(
        'https://alice:s3cr3t%21@example.com/v1?access_token=qtok '
        r'C:\Users\Alice\AppData\Local\RinCast '
        r'\\server\share\Users\Bob\logs '
        r'{"path":"C:\\Users\\Carol\\x","cloudUserName":"Alice Smith"} '
        'cloudUserName=Bob_User 2001:db8::1',
        redact_ips=True,
    )
    assert "s3cr3t%21" not in extra_clean and "qtok" not in extra_clean, extra_clean
    assert r"\Users\Alice" not in extra_clean and r"\Users\Bob" not in extra_clean, extra_clean
    assert "Alice Smith" not in extra_clean and "Bob_User" not in extra_clean, extra_clean
    assert "2001:db8::1" not in extra_clean and "<ipv6-redacted>" in extra_clean, extra_clean
    assert extra_counts.get("url_credentials") == 1 and extra_counts.get("cloudUserName") == 2, extra_counts
    assert extra_counts.get("ipv6") == 1, extra_counts
    # Wrapped cloud refresh token (settings.json), cloud e-mail PII and hyphen/underscore
    # API-key header spellings must be masked too (R7 E-01/E-03/E-04 regressions).
    cloud_clean, cloud_counts = redact_text(
        '{"cloudRefreshTokenProtected":"dpapi-blob-zzz","cloudEmail":"alice@example.com"} '
        'x-api-key: sek-999 api_key=ak-777')
    for secret in ("dpapi-blob-zzz", "alice@example.com", "sek-999", "ak-777"):
        assert secret not in cloud_clean, f"redaction leak: {secret} in {cloud_clean!r}"
    assert cloud_counts.get("cloudRefreshTokenProtected") == 1, cloud_counts
    assert cloud_counts.get("cloudEmail") == 1, cloud_counts
    assert cloud_counts.get("api-key") == 1 and cloud_counts.get("api_key") == 1, cloud_counts

    old_ts = "2026-12-17 23:59:00 INFO  old line"
    filtered = filter_log_lines(old_ts + "\n2026-12-18 00:00:00 INFO  new line\n continued\n",
                                parse_since("2026-12-18"))
    assert "old line" not in filtered and "new line" in filtered and "continued" in filtered, filtered
    assert extract_package_summary("  versionCode=22000 minSdk=29\n  versionName=2.2.0\n  "
                                   "firstInstallTime=2026-11-11\n  lastUpdateTime=2026-12-19\n  other=1\n") == \
        "versionCode=22000 minSdk=29\nversionName=2.2.0\nfirstInstallTime=2026-11-11\nlastUpdateTime=2026-12-19"
    props = extract_relevant_props("[ro.product.model]: [A8110]\n[foo.bar]: [x]\n"
                                   "[ro.build.version.release]: [14]\n[persist.display.refresh_rate]: [72]\n")
    assert "A8110" in props and "14" in props and "72" in props and "foo.bar" not in props, props

    streamer = (
        old_ts + "\n"
        '2026-12-18 10:00:00 INFO  RinCast Streamer 2.2.0 starting\n'
        '2026-12-18 10:00:01 INFO  PC settings loaded: {"deviceSecret":"s3cr3t","refreshToken":"r3fr3sh","token":"tok-abc"}\n'
        "2026-12-18 10:00:02 INFO  Authorization: Bearer bearer-xyz\n"
        "2026-12-18 10:00:03 WARN  Headset connected from 192.168.6.119:5555\n"
        "2026-12-18 10:00:04 WARN  InputInjector: input refused (the window in front runs as administrator)\n"
        "2026-12-18 10:00:05 INFO  InputInjector: input works again (a normal window is in front)\n"
        "2026-12-18 10:00:06 WARN  InputInjector: CaptureHost pipe closed (sending input failed with err=109)\n"
        "2026-12-18 10:00:07 INFO  InputInjector: Ctrl+Alt+Del requested; sending it through CaptureHost\n"
        "2026-12-18 10:00:08 WARN  Input method: cannot read the window in front (layout 0804, it runs as administrator)\n"
        "2026-12-18 10:00:10 INFO  AudioStreamer 10s: mode=event tx=1000 pkts level=-inf clip=0\n"
        "2026-12-18 10:00:20 INFO  AudioStreamer 10s: mode=event tx=1000 pkts level=-inf clip=0\n"
        "2026-12-18 10:00:30 INFO  AudioStreamer 10s: mode=event tx=1000 pkts level=-inf clip=0\n"
        "2026-12-18 10:00:40 INFO  AudioStreamer 10s: mode=event tx=1000 pkts level=-6.0 dBFS clip=0\n"
    )
    hmd = (
        '[2026-12-18 10:00:15.000] [I] Headset settings loaded: {"deviceSecret":"hmd-s3cr3t"}\n'
        "[2026-12-18 10:00:16.000] [W] OpenXR left hand: its controller came back within 5.0 s of the hand "
        "taking over (a flap); from now on the hand must stay tracked 3.0 s\n"
        "[2026-12-18 10:00:17.000] [I] OK\n"
    )
    settings = ('{"deviceSecret":"file-secret","refreshToken":"file-refresh",'
                '"cloudRefreshTokenProtected":"dpapi-file-blob","cloudEmail":"file@example.com","codec":"auto"}\n')

    with tempfile.TemporaryDirectory(prefix="rincast-diag-selftest-") as td:
        root = Path(td)
        logs = root / "logs"
        data = root / "data"
        out = root / "out"
        logs.mkdir()
        data.mkdir()
        (logs / "streamer.log").write_text(streamer, encoding="utf-8", newline="\n")
        (logs / "hmd-test.log").write_text(hmd, encoding="utf-8", newline="\n")
        (logs / "streamer.log.tmp").write_text("must not be included", encoding="utf-8")
        (data / "settings.json").write_text(settings, encoding="utf-8", newline="\n")
        (root / "settings-browser-result.json").write_text('{"deviceSecret":"unrelated"}', encoding="utf-8")

        res = export_diagnostics(logs, data, out, since=parse_since("2026-12-18"), redact_ips=True,
                                 run_preflight=False, include_steam=False)
        zpath = Path(res["zip_path"])
        assert zpath.is_file() and zpath.name.startswith("RinCast-diag-") and zpath.suffix == ".zip", zpath
        with zipfile.ZipFile(zpath) as zf:
            names = set(zf.namelist())
            for required in ("SUMMARY.md", "manifest.json", "logs/streamer.log", "logs/hmd-test.log",
                             "pc/settings.json", "triage.txt"):
                assert required in names, f"missing {required} in {sorted(names)}"
            assert "logs/streamer.log.tmp" not in names, names
            assert not any("settings-browser" in n for n in names), names
            log_text = zf.read("logs/streamer.log").decode("utf-8")
            hmd_text = zf.read("logs/hmd-test.log").decode("utf-8")
            summary = zf.read("SUMMARY.md").decode("utf-8")
            manifest = json.loads(zf.read("manifest.json").decode("utf-8"))
            settings_out = zf.read("pc/settings.json").decode("utf-8")
        for secret in ("s3cr3t", "r3fr3sh", "tok-abc", "bearer-xyz", "hmd-s3cr3t", "file-secret",
                       "file-refresh", "192.168.6.119", "old line"):
            assert secret not in log_text, f"streamer.log leaked/failed filter: {secret}"
        assert "old line" not in hmd_text and "192.168." not in hmd_text, hmd_text
        assert "192.168.x.x:5555" in log_text and "deviceSecret" in log_text, log_text
        assert '"<redacted>"' in settings_out and "file-secret" not in settings_out, settings_out
        for secret in ("dpapi-file-blob", "file@example.com"):
            assert secret not in settings_out, f"settings.json leaked {secret}: {settings_out}"
        totals = manifest.get("redaction_totals", {})
        assert totals.get("deviceSecret") == 3, totals
        assert totals.get("refreshToken") == 2, totals
        assert totals.get("cloudRefreshTokenProtected") == 1, totals
        assert totals.get("cloudEmail") == 1, totals
        assert totals.get("token") == 1, totals
        assert totals.get("authorization") == 1 and totals.get("bearer") == 1, totals
        assert totals.get("ipv4") == 1, totals
        assert any(f["path"] == "logs/streamer.log" and f["redactions"].get("deviceSecret") == 1
                   for f in manifest["files"]), manifest["files"]
        for needle in ("input refused", "input works again", "CaptureHost pipe closed", "Ctrl+Alt+Del",
                       "Input method: cannot read", "(a flap)", "连续 30 秒无声", "triage.py"):
            assert needle in summary, f"summary missing {needle!r}:\n{summary}"
        assert manifest["summary"]["silent_seconds"] == 30, manifest["summary"]
        assert manifest["options"]["redact_ips"] is True and manifest["options"]["since"], manifest["options"]

    print("export-diagnostics selftest PASS: zip layout, --since filter, redaction counts, key events & silent-run summary")
    return 0


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------
def main() -> int:
    parser = argparse.ArgumentParser(
        description="Export RinCast diagnostic logs/settings/preflight (and optional headset adb data) to a zip.",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--selftest", action="store_true", help="validate exporter on synthetic temp logs")
    parser.add_argument("--logs-dir", type=Path, default=None, help="PC logs directory (default: <data-dir>/logs)")
    parser.add_argument("--data-dir", type=Path, default=None, help="RinCast PC data directory (settings.json location)")
    parser.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR, help="output directory for the zip")
    parser.add_argument("--since", default=None, help="only include log lines on/after this date/datetime (YYYY-MM-DD)")
    parser.add_argument("--redact-ips", action="store_true", help="mask the last two octets of IPv4 addresses")
    parser.add_argument("--adb", action="append", default=[], metavar="SERIAL",
                        help="also collect headset logcat/package/getprop via adb -s SERIAL")
    parser.add_argument("--adb-path", default=None, help="explicit path to adb executable")
    parser.add_argument("--no-preflight", action="store_true", help="skip running tools/preflight.py")
    args = parser.parse_args()
    if args.selftest:
        return selftest()
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except (AttributeError, OSError):
        pass
    try:
        since = parse_since(args.since) if args.since else None
    except ValueError as e:
        parser.error(f"invalid --since value: {e}")
    data_dir = args.data_dir or data_dir_default()
    logs_dir = args.logs_dir or (data_dir / "logs")
    t0 = time.time()
    res = export_diagnostics(logs_dir, data_dir, args.out_dir, since=since, redact_ips=args.redact_ips,
                             adb_serials=args.adb, adb_path=args.adb_path,
                             run_preflight=not args.no_preflight)
    print(res["summary"].rstrip())
    print()
    print(f"Diagnostics zip: {res['zip_path']}")
    totals = res["manifest"].get("redaction_totals", {})
    redacted = sum(totals.values())
    print(f"Files: {len(res['manifest']['files'])}, redacted values: {redacted}, "
          f"skipped: {len(res['manifest']['skipped'])}, "
          f"filtered by --since: {len(res['manifest'].get('filtered_out', []))}, "
          f"elapsed: {time.time() - t0:.1f}s")
    return 0


if __name__ == "__main__":
    sys.exit(main())
