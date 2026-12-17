#!/usr/bin/env python3
"""HTTP-to-Signal JSON-RPC bridge for inbound edge-mail deliveries.

Runs on devbox, accepts authenticated POST /deliver requests from the edge
SMTP server, stages any kept binary attachments into a temporary directory,
sends the message through signal-cli's TCP JSON-RPC daemon, and removes the
staged files after delivery.
"""

from __future__ import annotations

import base64
import binascii
from email.utils import getaddresses, parseaddr
import hmac
import json
import logging
import os
import re
import shutil
import socket
import time
import uuid
from dataclasses import dataclass, field
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any

LOG = logging.getLogger("signal-bridge")

MAX_REQUEST_BYTES = 64 * 1024 * 1024
RPC_TIMEOUT_SECONDS = 30.0
MAX_RPC_REPLY_BYTES = 1024 * 1024
SAFE_FILENAME_RE = re.compile(r"[^A-Za-z0-9._-]+")


def parse_host_port(spec: str, default_port: int) -> tuple[str, int]:
    """Parse ``host:port`` or ``[ipv6]:port`` into ``(host, port)``."""
    spec = spec.strip()
    if spec.startswith("["):
        host, _, rest = spec[1:].partition("]")
        port_str = rest.lstrip(":")
        return host, int(port_str) if port_str else default_port
    if ":" in spec:
        host, port_str = spec.rsplit(":", 1)
        return host, int(port_str)
    return spec, default_port


def sanitize_filename(raw_name: str, index: int) -> str:
    """Return a safe single-component filename, rejecting path traversal."""
    if not isinstance(raw_name, str):
        raw_name = ""
    # Split on both POSIX and Windows separators to drop any directory prefix.
    base = raw_name.replace("\\", "/").split("/")[-1].strip()
    if not base or base in (".", "..") or ".." in base:
        base = f"attachment-{index}.bin"
    cleaned = SAFE_FILENAME_RE.sub("_", base).lstrip(".")
    if not cleaned:
        cleaned = f"attachment-{index}.bin"
    return cleaned[:180]


def _split_route_targets(raw_targets: str | list[Any]) -> list[str]:
    """Split a route target spec (list or `|` / `;` delimited string) into unique targets."""
    items = raw_targets if isinstance(raw_targets, list) else re.split(r"[|;]+", str(raw_targets or ""))
    out: list[str] = []
    for item in items:
        val = str(item or "").strip()
        if val and val not in out:
            out.append(val)
    return out


def parse_signal_routes(raw: str) -> dict[str, list[str]]:
    """Parse SIGNAL_ROUTES from JSON object or comma-separated email=target(|target...) pairs."""
    raw = (raw or "").strip()
    if not raw:
        return {}
    routes: dict[str, list[str]] = {}
    if raw.startswith("{"):
        parsed = json.loads(raw)
        if not isinstance(parsed, dict):
            raise ValueError("SIGNAL_ROUTES JSON must be an object")
        for addr, target in parsed.items():
            if not isinstance(addr, str) or not isinstance(target, (str, list)):
                continue
            key = parseaddr(addr)[1].strip().lower() or addr.strip().lower()
            vals = _split_route_targets(target)
            if key and vals:
                routes[key] = vals
        return routes
    for item in raw.split(","):
        item = item.strip()
        if not item or "=" not in item:
            continue
        addr, target = item.split("=", 1)
        key = parseaddr(addr)[1].strip().lower() or addr.strip().lower()
        vals = _split_route_targets(target)
        if key and vals:
            routes[key] = vals
    return routes


def resolve_signal_recipients(
    meta: Any,
    default_recipient: str,
    routes: dict[str, list[str]],
) -> list[str]:
    """Resolve target Signal recipient(s) from email metadata and configured routes."""
    if not routes:
        return [default_recipient]

    raw_addrs: list[str] = []
    if isinstance(meta, dict):
        rcpt_to = meta.get("rcpt_to")
        if isinstance(rcpt_to, list):
            for entry in rcpt_to:
                if isinstance(entry, str) and entry.strip():
                    addr = parseaddr(entry)[1].strip().lower() or entry.strip().lower()
                    if addr:
                        raw_addrs.append(addr)
        if not raw_addrs and isinstance(meta.get("to"), str) and meta["to"].strip():
            for _, addr in getaddresses([meta["to"]]):
                cleaned = addr.strip().lower()
                if cleaned:
                    raw_addrs.append(cleaned)

    if not raw_addrs:
        return [default_recipient]

    targets: list[str] = []
    for addr in raw_addrs:
        matched = routes.get(addr)
        if not matched and "@" in addr:
            local, domain = addr.rsplit("@", 1)
            if "+" in local:
                base_local = local.split("+", 1)[0]
                matched = routes.get(f"{base_local}@{domain}")
        for resolved in matched or [default_recipient]:
            if resolved and resolved not in targets:
                targets.append(resolved)

    return targets or [default_recipient]


@dataclass
class BridgeConfig:
    listen_host: str = "172.16.5.217"
    listen_port: int = 7584
    token: str = ""
    rpc_host: str = "127.0.0.1"
    rpc_port: int = 7583
    recipient: str = ""
    routes: dict[str, list[str]] = field(default_factory=dict)
    attach_dir: Path = Path("/var/lib/lilxan/mail-attachments")
    rpc_timeout: float = RPC_TIMEOUT_SECONDS

    @classmethod
    def from_env(cls) -> BridgeConfig:
        listen_host, listen_port = parse_host_port(
            os.environ.get("SIGNAL_BRIDGE_LISTEN", "172.16.5.217:7584"), 7584
        )
        token = os.environ.get("SIGNAL_BRIDGE_TOKEN", "").strip()
        recipient = os.environ.get("SIGNAL_RECIPIENT", "").strip()
        routes = parse_signal_routes(os.environ.get("SIGNAL_ROUTES", ""))
        if not token:
            raise ValueError("SIGNAL_BRIDGE_TOKEN is required")
        if not recipient:
            raise ValueError("SIGNAL_RECIPIENT is required")
        return cls(
            listen_host=listen_host,
            listen_port=listen_port,
            token=token,
            rpc_host=os.environ.get("SIGNAL_RPC_HOST", "127.0.0.1").strip(),
            rpc_port=int(os.environ.get("SIGNAL_RPC_PORT", "7583")),
            recipient=recipient,
            routes=routes,
            attach_dir=Path(
                os.environ.get("SIGNAL_ATTACH_DIR", "/var/lib/lilxan/mail-attachments")
            ),
            rpc_timeout=float(
                os.environ.get("SIGNAL_RPC_TIMEOUT", str(RPC_TIMEOUT_SECONDS))
            ),
        )


def _utf16_len(text: str) -> int:
    """Return length in UTF-16 code units as required by signal-cli textStyle."""
    return len(text.encode("utf-16-le")) // 2


_INLINE_MD_RE = re.compile(
    r"`([^`\n]+)`"
    r"|\*\*([^*\n]+)\*\*"
    r"|~~([^~\n]+)~~"
    r"|\[([^\]\n]+)\]\((https?://[^)\s]+)\)"
    r"|(?<!\*)\*([^*\n]+)\*(?!\*)"
)


def _render_inline_md(line: str, base_utf16: int, styles: list[str]) -> str:
    """Strip inline Markdown markers and append Signal UTF-16 style ranges."""
    out_parts: list[str] = []
    pos = 0
    cursor = base_utf16
    for match in _INLINE_MD_RE.finditer(line):
        if match.start() > pos:
            plain = line[pos : match.start()]
            out_parts.append(plain)
            cursor += _utf16_len(plain)
        code_txt, bold_txt, strike_txt, link_lbl, link_url, italic_txt = match.groups()
        if code_txt is not None:
            seg = code_txt
            seg_len = _utf16_len(seg)
            if seg_len > 0:
                styles.append(f"{cursor}:{seg_len}:MONOSPACE")
        elif bold_txt is not None:
            seg = bold_txt
            seg_len = _utf16_len(seg)
            if seg_len > 0:
                styles.append(f"{cursor}:{seg_len}:BOLD")
        elif strike_txt is not None:
            seg = strike_txt
            seg_len = _utf16_len(seg)
            if seg_len > 0:
                styles.append(f"{cursor}:{seg_len}:STRIKETHROUGH")
        elif link_lbl is not None and link_url is not None:
            seg = link_url if link_lbl.strip() == link_url.strip() else f"{link_lbl} ({link_url})"
            seg_len = _utf16_len(seg)
        else:
            seg = italic_txt or ""
            seg_len = _utf16_len(seg)
            if seg_len > 0:
                styles.append(f"{cursor}:{seg_len}:ITALIC")
        out_parts.append(seg)
        cursor += seg_len
        pos = match.end()
    if pos < len(line):
        out_parts.append(line[pos:])
    return "".join(out_parts)


def markdown_to_signal(text: str) -> tuple[str, list[str]]:
    """Convert Markdown text into Signal plain text plus UTF-16 textStyle ranges."""
    if not text:
        return "", []
    lines = text.splitlines()
    out_lines: list[str] = []
    styles: list[str] = []
    cursor = 0
    in_code = False
    code_start: int | None = None
    code_buf: list[str] = []

    def emit_line(rendered: str) -> None:
        nonlocal cursor
        if out_lines:
            cursor += 1  # '\n' is 1 UTF-16 code unit
        out_lines.append(rendered)
        cursor += _utf16_len(rendered)

    for raw in lines:
        stripped = raw.strip()
        if stripped.startswith("```"):
            if not in_code:
                in_code = True
                code_buf = []
                code_start = cursor + (1 if out_lines else 0)
            else:
                in_code = False
                block = "\n".join(code_buf)
                if block:
                    emit_line(block)
                    block_len = _utf16_len(block)
                    if code_start is not None and block_len > 0:
                        styles.append(f"{code_start}:{block_len}:MONOSPACE")
                code_buf = []
                code_start = None
            continue

        if in_code:
            code_buf.append(raw)
            continue

        line_start = cursor + (1 if out_lines else 0)

        if stripped in ("---", "***", "___"):
            emit_line("────────")
            continue

        heading_match = re.match(r"^#{1,6}\s+(.*)$", raw)
        if heading_match:
            inner = _render_inline_md(heading_match.group(1).strip(), line_start, styles)
            emit_line(inner)
            inner_len = _utf16_len(inner)
            if inner_len > 0:
                styles.append(f"{line_start}:{inner_len}:BOLD")
            continue

        if re.match(r"^\s*[-*]\s+", raw):
            bullet_body = re.sub(r"^\s*[-*]\s+", "• ", raw, count=1)
            rendered = _render_inline_md(bullet_body, line_start, styles)
            emit_line(rendered)
            continue

        if raw.startswith("> "):
            quoted = "│ " + raw[2:]
            rendered = _render_inline_md(quoted, line_start, styles)
            emit_line(rendered)
            continue

        if stripped.startswith("|") and stripped.endswith("|"):
            # Skip Markdown table separator rows like | --- | --- |
            if re.match(r"^\|[\s:|\-]+\|$", stripped):
                continue
            cells = [c.strip() for c in stripped.strip("|").split("|")]
            row_text = " | ".join(cells)
            emit_line(row_text)
            row_len = _utf16_len(row_text)
            if row_len > 0:
                styles.append(f"{line_start}:{row_len}:MONOSPACE")
            continue

        rendered = _render_inline_md(raw, line_start, styles)
        emit_line(rendered)

    if in_code and code_buf:
        block = "\n".join(code_buf)
        emit_line(block)
        block_len = _utf16_len(block)
        if code_start is not None and block_len > 0:
            styles.append(f"{code_start}:{block_len}:MONOSPACE")

    return "\n".join(out_lines), styles


def send_signal_rpc(
    rpc_host: str,
    rpc_port: int,
    recipient: str,
    message: str,
    attachment_paths: list[str],
    timeout: float = RPC_TIMEOUT_SECONDS,
    text_styles: list[str] | None = None,
) -> dict[str, Any]:
    """Send a JSON-RPC ``send`` request to signal-cli over TCP."""
    params: dict[str, Any] = {
        "recipient": [recipient],
        "message": message,
        "attachments": attachment_paths,
    }
    if text_styles:
        params["textStyle"] = text_styles
    req_obj = {
        "jsonrpc": "2.0",
        "method": "send",
        "params": params,
        "id": 1,
    }
    raw_req = (json.dumps(req_obj, ensure_ascii=False) + "\n").encode("utf-8")

    # signal-cli may send unsolicited receive notifications before the reply
    # to this request. The first line on the socket is not necessarily an ack.
    deadline = time.monotonic() + timeout
    with socket.create_connection((rpc_host, rpc_port), timeout=timeout) as sock:
        sock.sendall(raw_req)
        pending = bytearray()
        total_bytes = 0
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError("timed out waiting for matching Signal send acknowledgement")
            sock.settimeout(remaining)
            buf = sock.recv(65536)
            if not buf:
                break
            total_bytes += len(buf)
            if total_bytes > MAX_RPC_REPLY_BYTES:
                raise RuntimeError("Signal JSON-RPC reply exceeds size limit")
            pending.extend(buf)
            while b"\n" in pending:
                line, _, rest = pending.partition(b"\n")
                pending = bytearray(rest)
                if not line.strip():
                    continue
                try:
                    frame = json.loads(line)
                except (UnicodeDecodeError, ValueError) as exc:
                    raise RuntimeError("invalid Signal JSON-RPC reply") from exc
                if not isinstance(frame, dict):
                    raise RuntimeError("invalid Signal JSON-RPC reply object")
                if frame.get("id") != req_obj["id"]:
                    continue
                if "result" not in frame and "error" not in frame:
                    raise RuntimeError("matching Signal send reply has no result or error")
                return frame
    raise RuntimeError("Signal connection closed without a matching send acknowledgement")


class _BridgeHTTPServer(ThreadingHTTPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self, config: BridgeConfig) -> None:
        self.bridge_config = config
        super().__init__((config.listen_host, config.listen_port), _BridgeHandler)


class _BridgeHandler(BaseHTTPRequestHandler):
    server: _BridgeHTTPServer  # type: ignore[assignment]

    def log_message(self, fmt: str, *args: Any) -> None:
        LOG.info("%s - " + fmt, self.address_string(), *args)

    def _send_json(self, status: int, body: dict[str, Any]) -> None:
        raw = json.dumps(body, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)

    def _check_auth(self) -> bool:
        header = self.headers.get("Authorization", "")
        if not header.startswith("Bearer "):
            return False
        provided = header[len("Bearer ") :].strip()
        expected = self.server.bridge_config.token
        return bool(expected) and hmac.compare_digest(provided, expected)

    def do_GET(self) -> None:
        if self.path == "/health":
            self._send_json(HTTPStatus.OK, {"ok": True})
            return
        self._send_json(HTTPStatus.NOT_FOUND, {"ok": False, "error": "not found"})

    def do_POST(self) -> None:
        if self.path != "/deliver":
            self._send_json(HTTPStatus.NOT_FOUND, {"ok": False, "error": "not found"})
            return

        if not self._check_auth():
            self._send_json(HTTPStatus.UNAUTHORIZED, {"ok": False, "error": "unauthorized"})
            return

        try:
            content_length = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "invalid content-length"})
            return

        if content_length <= 0 or content_length > MAX_REQUEST_BYTES:
            self._send_json(HTTPStatus.REQUEST_ENTITY_TOO_LARGE, {"ok": False, "error": "invalid body size"})
            return

        raw_body = self.rfile.read(content_length)
        try:
            payload = json.loads(raw_body.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError):
            self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "invalid json"})
            return

        if not isinstance(payload, dict):
            self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "payload must be an object"})
            return

        message = payload.get("message", "")
        attachments = payload.get("attachments", [])
        if not isinstance(message, str) or not isinstance(attachments, list):
            self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "invalid message or attachments"})
            return
        if not message and not attachments:
            self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "empty delivery"})
            return

        cfg = self.server.bridge_config
        stage_dir: Path | None = None
        staged_paths: list[str] = []
        response_status = HTTPStatus.OK
        response_body: dict[str, Any] = {"ok": True}

        try:
            if attachments:
                cfg.attach_dir.mkdir(parents=True, exist_ok=True)
                stage_dir = (cfg.attach_dir / uuid.uuid4().hex).resolve()
                stage_dir.mkdir(parents=True, exist_ok=False)

                used_names: set[str] = set()
                for idx, item in enumerate(attachments, start=1):
                    if not isinstance(item, dict):
                        response_status = HTTPStatus.BAD_REQUEST
                        response_body = {"ok": False, "error": "invalid attachment entry"}
                        break
                    data_b64 = item.get("data_b64", "")
                    if not isinstance(data_b64, str):
                        response_status = HTTPStatus.BAD_REQUEST
                        response_body = {"ok": False, "error": "missing data_b64"}
                        break
                    try:
                        raw_att = base64.b64decode(data_b64, validate=True)
                    except (binascii.Error, ValueError):
                        response_status = HTTPStatus.BAD_REQUEST
                        response_body = {"ok": False, "error": "invalid base64 attachment"}
                        break

                    safe_name = sanitize_filename(str(item.get("filename", "")), idx)
                    candidate = safe_name
                    counter = 1
                    while candidate in used_names:
                        stem, ext = os.path.splitext(safe_name)
                        candidate = f"{stem}-{counter}{ext}"
                        counter += 1
                    used_names.add(candidate)

                    target = (stage_dir / candidate).resolve()
                    # Defense in depth: ensure target stays inside stage_dir.
                    if target.parent != stage_dir:
                        response_status = HTTPStatus.BAD_REQUEST
                        response_body = {"ok": False, "error": "unsafe filename"}
                        break
                    target.write_bytes(raw_att)
                    staged_paths.append(str(target))

            if response_status == HTTPStatus.OK:
                plain_message, text_styles = markdown_to_signal(message)
                target_recipients = resolve_signal_recipients(
                    payload.get("meta"),
                    cfg.recipient,
                    cfg.routes,
                )
                results: list[Any] = []
                for target_recipient in target_recipients:
                    rpc_resp = send_signal_rpc(
                        cfg.rpc_host,
                        cfg.rpc_port,
                        target_recipient,
                        plain_message,
                        staged_paths,
                        timeout=cfg.rpc_timeout,
                        text_styles=text_styles,
                    )
                    if "error" in rpc_resp and rpc_resp["error"] is not None:
                        LOG.error("signal-cli RPC error for %s: %s", target_recipient, rpc_resp["error"])
                        response_status = HTTPStatus.BAD_GATEWAY
                        response_body = {"ok": False, "error": rpc_resp["error"]}
                        break
                    if rpc_resp.get("result") is None:
                        response_status = HTTPStatus.BAD_GATEWAY
                        response_body = {"ok": False, "error": "Signal send was not confirmed"}
                        break
                    results.append(rpc_resp.get("result"))
                if response_status == HTTPStatus.OK:
                    response_body = {
                        "ok": True,
                        "result": results[0] if len(results) == 1 else results,
                        "recipients": target_recipients,
                    }
        except Exception as exc:
            LOG.exception("Delivery failed: %s", exc)
            response_status = HTTPStatus.BAD_GATEWAY
            response_body = {"ok": False, "error": str(exc)}
        finally:
            if stage_dir is not None:
                shutil.rmtree(stage_dir, ignore_errors=True)

        self._send_json(response_status, response_body)


def create_bridge_server(config: BridgeConfig) -> _BridgeHTTPServer:
    """Create a configured ThreadingHTTPServer instance."""
    return _BridgeHTTPServer(config)


def main() -> None:
    logging.basicConfig(
        level=os.environ.get("SIGNAL_BRIDGE_LOG_LEVEL", "INFO").upper(),
        format="%(asctime)s %(levelname)s %(name)s: %(message)s",
    )
    config = BridgeConfig.from_env()
    srv = create_bridge_server(config)
    host, port = srv.server_address[:2]
    LOG.info(
        "signal-bridge listening on %s:%s -> signal-cli %s:%d",
        host,
        port,
        config.rpc_host,
        config.rpc_port,
    )
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        LOG.info("Shutting down signal-bridge")
    finally:
        srv.server_close()


if __name__ == "__main__":
    main()
