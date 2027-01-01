#!/usr/bin/env python3
"""
PhoeniX Local HTTP Bridge (Python 3 stdlib only, zero external packages).

Serves the static phoenix/web-ui/ bundle on 127.0.0.1 and proxies allowlisted
JSON-RPC calls to a local blockchaincoinxd / blockchaincoinxd-lite daemon.

Security invariants:
  - Loopback-only bind (127.0.0.1) and loopback-only RPC upstream (127.0.0.1).
  - Strict Host header check (defeats DNS rebinding).
  - Strict Origin, Sec-Fetch-Site, and X-Requested-With checks (defeats CSRF).
  - Per-launch 256-bit bootstrap token exchanged into HttpOnly SameSite=Strict
    session cookie + memory-only session token (constant-time compare).
  - Strict RPC method allowlist (includes Coin Control raw-tx & Console RPCs; gates shutdown via /api/shutdown).
  - Preserves duplicate JSON keys emitted by XCCX json_spirit SMSG RPCs.
"""

from __future__ import annotations

import argparse
import base64
import hmac
import http.cookies
import http.server
import json
import mimetypes
import os
import platform
import re
import secrets
import socket
import sys
import threading
import urllib.error
import urllib.request
import webbrowser
from pathlib import Path
from typing import Any

BASE58_ADDR_RE = re.compile(r"^[1-9A-HJ-NP-Za-km-z]{25,40}$")

ALLOWED_RPCS = frozenset({
    "help",
    "getinfo",
    "getstakinginfo",
    "getpeerinfo",
    "getconnectioncount",
    "getdifficulty",
    "getcheckpoint",
    "getmininginfo",
    "getnettotals",
    "getblockcount",
    "getblockhash",
    "getbestblockhash",
    "getblock",
    "getblockbynumber",
    "getrawmempool",
    "getrawtransaction",
    "decoderawtransaction",
    "createrawtransaction",
    "signrawtransaction",
    "sendrawtransaction",
    "getbalance",
    "listaccounts",
    "getaddressesbyaccount",
    "listtransactions",
    "gettransaction",
    "listreceivedbyaddress",
    "listaddressgroupings",
    "getnewaddress",
    "validateaddress",
    "sendtoaddress",
    "listunspent",
    "reservebalance",
    "walletpassphrase",
    "walletlock",
    "settxfee",
    "dumpprivkey",
    "importprivkey",
    "dumpwallet",
    "importwallet",
    "backupwallet",
    "checkwallet",
    "repairwallet",
    "addnode",
    "getaddednodeinfo",
    "signmessage",
    "verifymessage",
})

CSP_HEADER = (
    "default-src 'self'; "
    "script-src 'self'; "
    "style-src 'self'; "
    "img-src 'self' data: blob:; "
    "font-src 'self'; "
    "connect-src 'self'; "
    "frame-ancestors 'none'; "
    "base-uri 'none'; "
    "form-action 'self'"
)

STATIC_MIME = {
    ".html": "text/html; charset=utf-8",
    ".css": "text/css; charset=utf-8",
    ".js": "application/javascript; charset=utf-8",
    ".svg": "image/svg+xml",
    ".png": "image/png",
    ".ico": "image/x-icon",
    ".json": "application/json; charset=utf-8",
}


def default_datadir(lite: bool) -> Path:
    system = platform.system()
    home = Path.home()
    if system == "Windows":
        appdata = Path(os.environ.get("APPDATA", str(home / "AppData" / "Roaming")))
        return appdata / ("blockchaincoinx-qt-lite" if lite else "blockchaincoinx")
    if system == "Darwin":
        base = home / "Library" / "Application Support"
        return base / ("blockchaincoinx-qt-lite" if lite else "blockchaincoinx")
    return home / (".blockchaincoinx-qt-lite" if lite else ".blockchaincoinx")


def read_conf(conf_path: Path) -> dict[str, str]:
    cfg: dict[str, str] = {}
    if not conf_path.is_file():
        return cfg
    try:
        for raw_line in conf_path.read_text(encoding="utf-8", errors="ignore").splitlines():
            line = raw_line.strip()
            if not line or line.startswith("#"):
                continue
            if "=" not in line:
                continue
            k, v = line.split("=", 1)
            cfg[k.strip().lower()] = v.strip()
    except OSError:
        pass
    return cfg


def _pairs_collect_duplicates(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    """Preserve duplicate keys produced by XCCX json_spirit (e.g. 'message', 'key', 'bucket')."""
    out: dict[str, Any] = {}
    for k, v in pairs:
        if k in ("message", "key", "bucket", "option"):
            out.setdefault(k + "s", []).append(v)
        else:
            out[k] = v
    return out


class RpcClient:
    def __init__(self, port: int, user: str, password: str) -> None:
        self.url = f"http://127.0.0.1:{port}/"
        token = base64.b64encode(f"{user}:{password}".encode("utf-8")).decode("ascii")
        self.auth_header = f"Basic {token}"

    def call(self, method: str, params: list[Any], preserve_dups: bool = False) -> Any:
        payload = json.dumps({"jsonrpc": "1.0", "id": "phoenix", "method": method, "params": params}).encode("utf-8")
        req = urllib.request.Request(
            self.url,
            data=payload,
            method="POST",
            headers={
                "Content-Type": "application/json",
                "Authorization": self.auth_header,
            },
        )
        try:
            with urllib.request.urlopen(req, timeout=120) as resp:
                raw = resp.read().decode("utf-8", errors="replace")
        except urllib.error.HTTPError as exc:
            raw = exc.read().decode("utf-8", errors="replace")
            try:
                parsed = json.loads(raw)
                err_obj = parsed.get("error")
                if isinstance(err_obj, dict) and err_obj.get("message"):
                    raise RuntimeError(str(err_obj["message"])) from None
            except json.JSONDecodeError:
                pass
            if exc.code == 401:
                raise RuntimeError("Daemon RPC authentication failed (check rpcuser/rpcpassword in blockchaincoinx.conf).") from None
            raise RuntimeError(f"Daemon RPC HTTP {exc.code}") from None
        except urllib.error.URLError:
            raise RuntimeError("Cannot connect to local blockchaincoinxd RPC on 127.0.0.1.") from None

        if preserve_dups:
            parsed = json.loads(raw, object_pairs_hook=_pairs_collect_duplicates)
        else:
            parsed = json.loads(raw)

        if parsed.get("error"):
            err_obj = parsed["error"]
            msg = err_obj.get("message") if isinstance(err_obj, dict) else str(err_obj)
            raise RuntimeError(str(msg))
        return parsed.get("result")


def parse_local_key_line(line: str) -> dict[str, str] | None:
    # Format from rpcsmessage.cpp: "<address> - <pubkey> Receive on, Anon on - <label>"
    parts = line.split(" - ")
    if len(parts) < 2:
        return None
    address = parts[0].strip()
    rest = parts[1].strip()
    pubkey = rest.split(" ", 1)[0].strip()
    label = parts[2].strip() if len(parts) >= 3 else ""
    return {"address": address, "pubkey": pubkey, "label": label}


def load_labels(labels_path: Path) -> dict[str, str]:
    if not labels_path.is_file():
        return {}
    try:
        raw = json.loads(labels_path.read_text(encoding="utf-8"))
        if not isinstance(raw, dict):
            return {}
        out: dict[str, str] = {}
        for k, v in raw.items():
            if isinstance(k, str) and isinstance(v, str) and BASE58_ADDR_RE.match(k):
                clean = "".join(ch for ch in v.strip() if ord(ch) >= 32)[:64]
                if clean:
                    out[k] = clean
        return out
    except (OSError, json.JSONDecodeError):
        return {}


def save_labels(labels_path: Path, labels: dict[str, str]) -> None:
    labels_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = labels_path.with_suffix(".json.tmp")
    tmp_path.write_text(json.dumps(labels, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    os.replace(str(tmp_path), str(labels_path))


VALID_BOOTSTRAP_PHASES = frozenset({
    "downloading",
    "verifying",
    "extracting",
    "p2p_fallback",
    "ready",
    "error",
})


def load_bootstrap_status(status_path: Path) -> dict[str, Any] | None:
    """Read optional launcher bootstrap telemetry from datadir/phoenix-bootstrap-status.json."""
    if not status_path.is_file():
        return None
    try:
        if status_path.stat().st_size > 8192:
            return None
        raw = json.loads(status_path.read_text(encoding="utf-8"))
        if not isinstance(raw, dict):
            return None
        phase = str(raw.get("phase") or "").strip().lower()
        if phase not in VALID_BOOTSTRAP_PHASES:
            return None

        def _num(key: str) -> float | None:
            val = raw.get(key)
            if isinstance(val, (int, float)) and not isinstance(val, bool) and val >= 0:
                return float(val)
            return None

        pct = _num("percent")
        if pct is not None:
            pct = max(0.0, min(100.0, pct))
        msg_raw = str(raw.get("message") or "")
        message = "".join(ch for ch in msg_raw.strip() if ord(ch) >= 32 and ord(ch) != 127)[:160]
        return {
            "phase": phase,
            "percent": pct,
            "bytesDone": _num("bytesDone"),
            "bytesTotal": _num("bytesTotal"),
            "etaSec": _num("etaSec"),
            "message": message,
            "updatedAt": _num("updatedAt"),
        }
    except (OSError, json.JSONDecodeError, ValueError):
        return None


def build_handler(
    web_ui_dir: Path,
    rpc: RpcClient,
    listen_port: int,
    boot_token: str,
    session_token: str,
    datadir: Path,
    conf_path: Path,
    portable: bool,
    on_shutdown: Any,
):
    allowed_hosts = {f"127.0.0.1:{listen_port}", f"localhost:{listen_port}"}
    allowed_origins = {f"http://127.0.0.1:{listen_port}", f"http://localhost:{listen_port}"}
    web_root_real = os.path.realpath(str(web_ui_dir))
    boot_state = {"consumed": False}
    boot_lock = threading.Lock()
    labels_path = datadir / "phoenix-labels.json"
    bootstrap_status_path = datadir / "phoenix-bootstrap-status.json"
    labels_lock = threading.Lock()
    conf_lock = threading.Lock()
    labels_cache = load_labels(labels_path)

    class PhoenixHandler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt: str, *args: Any) -> None:
            # Never log sensitive paths, tokens, or payloads
            return

        def _send_headers(self, status: int, content_type: str, body_len: int, extra_headers: dict[str, str] | None = None) -> None:
            self.send_response(status)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(body_len))
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Content-Type-Options", "nosniff")
            self.send_header("Referrer-Policy", "no-referrer")
            self.send_header("Content-Security-Policy", CSP_HEADER)
            if extra_headers:
                for k, v in extra_headers.items():
                    self.send_header(k, v)
            self.end_headers()

        def _send_json(self, status: int, data: Any, extra_headers: dict[str, str] | None = None) -> None:
            body = json.dumps(data).encode("utf-8")
            self._send_headers(status, "application/json; charset=utf-8", len(body), extra_headers)
            self.wfile.write(body)

        def _check_host(self) -> bool:
            host = (self.headers.get("Host") or "").strip().lower()
            if host not in allowed_hosts:
                self._send_json(403, {"error": "Forbidden Host header."})
                return False
            return True

        def _check_csrf(self) -> bool:
            origin = (self.headers.get("Origin") or "").strip().lower()
            if origin not in allowed_origins:
                self._send_json(403, {"error": "Forbidden Origin."})
                return False
            sfs = (self.headers.get("Sec-Fetch-Site") or "").strip().lower()
            if sfs and sfs not in ("same-origin", "none"):
                self._send_json(403, {"error": "Cross-site request blocked."})
                return False
            if self.headers.get("X-Requested-With") != "PhoeniX":
                self._send_json(403, {"error": "Missing PhoeniX request header."})
                return False
            return True

        def _check_session(self) -> bool:
            hdr = self.headers.get("X-Phoenix-Session") or ""
            if hdr and hmac.compare_digest(hdr, session_token):
                return True
            cookie_raw = self.headers.get("Cookie") or ""
            if cookie_raw:
                jar = http.cookies.SimpleCookie()
                try:
                    jar.load(cookie_raw)
                except http.cookies.CookieError:
                    jar = http.cookies.SimpleCookie()
                morsel = jar.get("phoenix_session")
                if morsel and hmac.compare_digest(morsel.value, session_token):
                    return True
            self._send_json(401, {"error": "Session not authenticated. Open PhoeniX via the local launcher."})
            return False

        def _read_json_body(self) -> dict[str, Any] | None:
            try:
                length = int(self.headers.get("Content-Length") or "0")
            except ValueError:
                self._send_json(400, {"error": "Invalid Content-Length."})
                return None
            if length < 0 or length > 256 * 1024:
                self._send_json(413, {"error": "Request body too large."})
                return None
            raw = self.rfile.read(length) if length > 0 else b"{}"
            try:
                parsed = json.loads(raw.decode("utf-8"))
            except (UnicodeDecodeError, json.JSONDecodeError):
                self._send_json(400, {"error": "Malformed JSON body."})
                return None
            if not isinstance(parsed, dict):
                self._send_json(400, {"error": "Expected JSON object."})
                return None
            return parsed

        def do_GET(self) -> None:
            if not self._check_host():
                return
            path_only = self.path.split("?", 1)[0]
            if path_only in ("", "/"):
                rel = "index.html"
            else:
                rel = path_only.lstrip("/")

            if "\x00" in rel or ".." in rel.split("/"):
                self._send_json(404, {"error": "Not found."})
                return

            candidate = os.path.realpath(os.path.join(web_root_real, rel))
            if not (candidate.startswith(web_root_real + os.sep) and os.path.isfile(candidate)):
                self._send_json(404, {"error": "Not found."})
                return

            ext = Path(candidate).suffix.lower()
            ctype = STATIC_MIME.get(ext) or mimetypes.guess_type(candidate)[0] or "application/octet-stream"
            data = Path(candidate).read_bytes()
            self._send_headers(200, ctype, len(data))
            self.wfile.write(data)

        def do_POST(self) -> None:
            if not self._check_host() or not self._check_csrf():
                return

            path_only = self.path.split("?", 1)[0]

            if path_only == "/api/auth/exchange":
                body = self._read_json_body()
                if body is None:
                    return
                presented = str(body.get("token") or "")
                with boot_lock:
                    if boot_state["consumed"] or not hmac.compare_digest(presented, boot_token):
                        self._send_json(401, {"error": "Invalid or expired launch token."})
                        return
                    boot_state["consumed"] = True
                cookie = f"phoenix_session={session_token}; HttpOnly; SameSite=Strict; Path=/"
                self._send_json(200, {"ok": True, "sessionToken": session_token}, {"Set-Cookie": cookie})
                return

            if not self._check_session():
                return

            body = self._read_json_body()
            if body is None:
                return

            if path_only == "/api/rpc":
                method = str(body.get("method") or "").strip()
                params = body.get("params")
                if method not in ALLOWED_RPCS:
                    self._send_json(403, {"error": f"RPC method '{method}' is not permitted by PhoeniX bridge."})
                    return
                if not isinstance(params, list):
                    self._send_json(400, {"error": "RPC params must be a JSON array."})
                    return
                try:
                    result = rpc.call(method, params)
                    self._send_json(200, {"result": result})
                except RuntimeError as exc:
                    self._send_json(502, {"error": str(exc)})
                return

            if path_only == "/api/smsg/state":
                self._handle_smsg_state()
                return

            if path_only == "/api/smsg/send":
                to_addr = str(body.get("to") or "").strip()
                from_addr = str(body.get("from") or "").strip()
                message = str(body.get("message") or "")
                anon = bool(body.get("anon"))
                if not to_addr or not message or len(message.encode("utf-8")) > 3950:
                    self._send_json(400, {"error": "Invalid recipient or message length."})
                    return
                try:
                    if anon:
                        res = rpc.call("smsgsendanon", [to_addr, message])
                    else:
                        if not from_addr:
                            self._send_json(400, {"error": "Sender address required for non-anonymous SMSG."})
                            return
                        res = rpc.call("smsgsend", [from_addr, to_addr, message])
                    if isinstance(res, dict) and res.get("error"):
                        self._send_json(400, {"error": str(res["error"])})
                        return
                    self._send_json(200, {"ok": True, "result": res})
                except RuntimeError as exc:
                    self._send_json(502, {"error": str(exc)})
                return

            if path_only == "/api/smsg/pubkey":
                addr = str(body.get("address") or "").strip()
                if not addr:
                    self._send_json(400, {"error": "Address required."})
                    return
                try:
                    res = rpc.call("smsggetpubkey", [addr])
                    pubkey = res.get("compressed public key") if isinstance(res, dict) else None
                    msg = res.get("message") if isinstance(res, dict) else None
                    self._send_json(200, {"pubkey": pubkey, "message": msg})
                except RuntimeError as exc:
                    self._send_json(502, {"error": str(exc)})
                return

            if path_only == "/api/smsg/addkey":
                addr = str(body.get("address") or "").strip()
                pubkey = str(body.get("pubkey") or "").strip()
                if not addr or not pubkey:
                    self._send_json(400, {"error": "Address and compressed public key required."})
                    return
                try:
                    res = rpc.call("smsgaddkey", [addr, pubkey])
                    text = res.get("reason") or res.get("result") if isinstance(res, dict) else "Done."
                    self._send_json(200, {"result": text})
                except RuntimeError as exc:
                    self._send_json(502, {"error": str(exc)})
                return

            if path_only == "/api/meta":
                with labels_lock:
                    snapshot = dict(labels_cache)
                self._send_json(200, {
                    "datadir": str(datadir),
                    "portable": portable,
                    "embedded": False,
                    "requiresEncryption": True,
                    "bootstrapStatus": load_bootstrap_status(bootstrap_status_path),
                    "labels": snapshot,
                })
                return

            if path_only == "/api/wallet/encrypt":
                if body.get("confirm") is not True:
                    self._send_json(400, {"error": "Explicit confirmation is required to encrypt wallet.dat."})
                    return
                passphrase = body.get("passphrase")
                if not isinstance(passphrase, str):
                    self._send_json(400, {"error": "Passphrase must be a string."})
                    return
                if len(passphrase) < 8 or len(passphrase) > 256:
                    self._send_json(400, {"error": "Passphrase must be between 8 and 256 characters."})
                    return
                if any(ord(ch) < 32 or ord(ch) == 127 for ch in passphrase):
                    self._send_json(400, {"error": "Passphrase contains unsupported control characters."})
                    return
                try:
                    res = rpc.call("encryptwallet", [passphrase])
                except RuntimeError as exc:
                    self._send_json(502, {"error": str(exc)})
                    return
                msg = str(res) if isinstance(res, str) and res.strip() else (
                    "Wallet encrypted. Daemon is flushing and stopping safely — reopen PhoeniX to unlock."
                )
                self._send_json(200, {"ok": True, "restarting": True, "message": msg})
                return

            if path_only == "/api/labels":
                addr = str(body.get("address") or "").strip()
                raw_label = str(body.get("label") or "")
                clean_label = "".join(ch for ch in raw_label.strip() if ord(ch) >= 32)[:64]
                if not BASE58_ADDR_RE.match(addr):
                    self._send_json(400, {"error": "Invalid XCCX address format."})
                    return
                with labels_lock:
                    if clean_label:
                        labels_cache[addr] = clean_label
                    else:
                        labels_cache.pop(addr, None)
                    try:
                        save_labels(labels_path, labels_cache)
                    except OSError as exc:
                        self._send_json(500, {"error": f"Failed to persist labels: {exc}"})
                        return
                    snapshot = dict(labels_cache)
                self._send_json(200, {"ok": True, "labels": snapshot})
                return

            if path_only == "/api/config/read":
                with conf_lock:
                    try:
                        if not conf_path.exists():
                            self._send_json(200, {
                                "ok": True,
                                "path": str(conf_path),
                                "exists": False,
                                "content": "",
                                "canAutoRestart": False,
                            })
                            return
                        if conf_path.stat().st_size > 64 * 1024:
                            self._send_json(500, {"error": "blockchaincoinx.conf exceeds the 64 KB editor limit."})
                            return
                        raw_text = conf_path.read_text(encoding="utf-8", errors="replace")
                        if raw_text.startswith("\ufeff"):
                            raw_text = raw_text[1:]
                        raw_text = raw_text.replace("\r\n", "\n").replace("\r", "\n")
                        self._send_json(200, {
                            "ok": True,
                            "path": str(conf_path),
                            "exists": True,
                            "content": raw_text,
                            "canAutoRestart": False,
                        })
                    except OSError as exc:
                        self._send_json(500, {"error": f"Unable to read blockchaincoinx.conf: {exc}"})
                return

            if path_only == "/api/config/write":
                content = body.get("content")
                if not isinstance(content, str):
                    self._send_json(400, {"error": "Config content must be a string."})
                    return
                normalized = content.replace("\r\n", "\n").replace("\r", "\n")
                if len(normalized.encode("utf-8")) > 64 * 1024:
                    self._send_json(400, {"error": "Config file content exceeds 64 KB limit."})
                    return
                if any((ord(ch) < 32 and ch not in ("\n", "\t")) or ord(ch) == 127 for ch in normalized):
                    self._send_json(400, {"error": "Config contains invalid control characters."})
                    return
                if normalized and not normalized.endswith("\n"):
                    normalized += "\n"
                with conf_lock:
                    try:
                        conf_path.parent.mkdir(parents=True, exist_ok=True)
                        if conf_path.is_file():
                            bak_path = conf_path.with_name(conf_path.name + ".bak")
                            bak_path.write_bytes(conf_path.read_bytes())
                            if os.name != "nt":
                                os.chmod(bak_path, 0o600)
                        tmp_path = conf_path.with_name(conf_path.name + ".tmp")
                        raw_bytes = normalized.encode("utf-8")
                        tmp_path.write_bytes(raw_bytes)
                        if os.name != "nt":
                            os.chmod(tmp_path, 0o600)
                        os.replace(tmp_path, conf_path)
                        if os.name != "nt":
                            os.chmod(conf_path, 0o600)
                        self._send_json(200, {
                            "ok": True,
                            "path": str(conf_path),
                            "bytesWritten": len(raw_bytes),
                            "message": "Saved blockchaincoinx.conf cleanly (previous copy backed up to .bak).",
                        })
                    except OSError as exc:
                        self._send_json(500, {"error": f"Failed to save blockchaincoinx.conf: {exc}"})
                return

            if path_only == "/api/restart":
                if body.get("confirm") is not True:
                    self._send_json(400, {"error": "Explicit confirm: true required for safe restart."})
                    return
                try:
                    rpc.call("stop", [])
                except RuntimeError as exc:
                    self._send_json(502, {"error": str(exc)})
                    return
                self._send_json(200, {
                    "ok": True,
                    "restarting": False,
                    "manualRelaunch": True,
                    "message": "Daemon stopped cleanly after flushing wallet.dat & LevelDB. Reopen PhoeniX via launch-phoenix.bat to start with the updated blockchaincoinx.conf.",
                })
                if callable(on_shutdown):
                    threading.Timer(0.6, on_shutdown).start()
                return

            if path_only == "/api/shutdown":
                if body.get("confirm") is not True:
                    self._send_json(400, {"error": "Explicit confirm: true required for safe shutdown."})
                    return
                try:
                    rpc.call("stop", [])
                except RuntimeError as exc:
                    self._send_json(502, {"error": str(exc)})
                    return
                self._send_json(200, {"ok": True, "message": "Daemon stopping gracefully."})
                if callable(on_shutdown):
                    threading.Timer(0.6, on_shutdown).start()
                return

            self._send_json(404, {"error": "Unknown API endpoint."})

        def _handle_smsg_state(self) -> None:
            keys: list[dict[str, str]] = []
            inbox: list[dict[str, Any]] = []
            outbox: list[dict[str, Any]] = []
            buckets: Any = None
            enabled = True
            locked = False

            try:
                raw_keys = rpc.call("smsglocalkeys", ["all"], preserve_dups=True)
                for line in (raw_keys.get("keys") or []) if isinstance(raw_keys, dict) else []:
                    parsed = parse_local_key_line(str(line))
                    if parsed:
                        keys.append(parsed)
            except RuntimeError as exc:
                if "disabled" in str(exc).lower():
                    enabled = False
                else:
                    self._send_json(502, {"error": str(exc)})
                    return

            if enabled:
                try:
                    buckets = rpc.call("smsgbuckets", ["stats"], preserve_dups=True)
                except RuntimeError:
                    buckets = None

                try:
                    raw_in = rpc.call("smsginbox", ["all"], preserve_dups=True)
                    inbox = [m for m in (raw_in.get("messages") or []) if isinstance(m, dict)]
                except RuntimeError as exc:
                    if "locked" in str(exc).lower():
                        locked = True

                if not locked:
                    try:
                        raw_out = rpc.call("smsgoutbox", ["all"], preserve_dups=True)
                        outbox = [m for m in (raw_out.get("messages") or []) if isinstance(m, dict)]
                    except RuntimeError as exc:
                        if "locked" in str(exc).lower():
                            locked = True

            self._send_json(200, {
                "enabled": enabled,
                "locked": locked,
                "keys": keys,
                "inbox": inbox,
                "outbox": outbox,
                "buckets": buckets,
            })

    return PhoenixHandler


def find_open_port(preferred: int) -> int:
    for port in range(preferred, preferred + 20):
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            try:
                s.bind(("127.0.0.1", port))
                return port
            except OSError:
                continue
    raise RuntimeError(f"No free loopback port found in range {preferred}-{preferred + 19}.")


def main() -> int:
    parser = argparse.ArgumentParser(description="PhoeniX local browser-UI bridge for BlockChainCoinX")
    parser.add_argument("--port", type=int, default=33180, help="Loopback HTTP port (default: 33180)")
    parser.add_argument("--rpc-port", type=int, default=0, help="Local daemon RPC port (overrides conf, default: 33100)")
    parser.add_argument("--datadir", type=str, default="", help="Path to BlockChainCoinX datadir")
    parser.add_argument("--conf", type=str, default="", help="Path to blockchaincoinx.conf")
    parser.add_argument("--lite", action="store_true", help="Use blockchaincoinx-qt-lite default datadir")
    parser.add_argument("--portable", action="store_true", help="Use portable ./data directory beside phoenix/")
    parser.add_argument("--no-browser", action="store_true", help="Do not auto-open the system browser")
    args = parser.parse_args()

    if args.datadir:
        datadir = Path(args.datadir)
    elif args.portable:
        datadir = Path(__file__).resolve().parent.parent.parent / "data"
        datadir.mkdir(parents=True, exist_ok=True)
    else:
        datadir = default_datadir(args.lite)
    conf_path = Path(args.conf) if args.conf else (datadir / "blockchaincoinx.conf")
    cfg = read_conf(conf_path)

    rpc_user = os.environ.get("XCCX_RPC_USER") or cfg.get("rpcuser", "")
    rpc_password = os.environ.get("XCCX_RPC_PASSWORD") or cfg.get("rpcpassword", "")
    rpc_port = args.rpc_port or int(cfg.get("rpcport") or 33100)

    if not rpc_user or not rpc_password:
        print(
            f"[PhoeniX] Warning: rpcuser/rpcpassword not found in {conf_path} or XCCX_RPC_USER/XCCX_RPC_PASSWORD.",
            file=sys.stderr,
        )

    web_ui_dir = Path(__file__).resolve().parent.parent / "web-ui"
    if not (web_ui_dir / "index.html").is_file():
        print(f"[PhoeniX] Error: static web-ui bundle not found at {web_ui_dir}", file=sys.stderr)
        return 1

    listen_port = find_open_port(args.port)
    boot_token = secrets.token_urlsafe(32)
    session_token = secrets.token_urlsafe(32)

    rpc = RpcClient(rpc_port, rpc_user, rpc_password)
    server_holder: dict[str, Any] = {"server": None}

    def shutdown_bridge() -> None:
        srv = server_holder.get("server")
        if srv is not None:
            try:
                srv.shutdown()
            except Exception:
                pass

    handler_cls = build_handler(
        web_ui_dir, rpc, listen_port, boot_token, session_token, datadir, conf_path, args.portable, shutdown_bridge
    )
    server = http.server.ThreadingHTTPServer(("127.0.0.1", listen_port), handler_cls)
    server_holder["server"] = server

    launch_url = f"http://127.0.0.1:{listen_port}/#token={boot_token}"
    print(f"[PhoeniX] Loopback UI bridge active on http://127.0.0.1:{listen_port}/ (RPC 127.0.0.1:{rpc_port})")
    print(f"[PhoeniX] Open URL (one-time launch token): {launch_url}")

    if not args.no_browser:
        try:
            webbrowser.open(launch_url)
        except Exception:
            pass

    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\n[PhoeniX] Bridge stopped.")
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
