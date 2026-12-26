#!/usr/bin/env python3
"""Asyncio SMTP receiver with durable spooling and HTTP bridge delivery.

Accepts inbound mail for configured domains on the edge, writes each message
durably to disk before acknowledging ``250 2.0.0 Queued``, and delivers the
processed Markdown + pruned attachments to the Signal bridge over HTTP.
"""

from __future__ import annotations

import asyncio
import base64
import json
import logging
import os
import re
import signal
import ssl
import sys
import time
import urllib.error
import urllib.request
import uuid
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

# Allow running directly as ``python3 edge-mail/server.py`` or importing from tests.
_THIS_DIR = str(Path(__file__).resolve().parent)
if _THIS_DIR not in sys.path:
    sys.path.insert(0, _THIS_DIR)

import processor  # noqa: E402
import spam  # noqa: E402

LOG = logging.getLogger("edge-mail")

MAX_LINE_BYTES = 65536
COMMAND_TIMEOUT_SECONDS = 300
DATA_TIMEOUT_SECONDS = 600
BRIDGE_TIMEOUT_SECONDS = 60

_ADDR_BRACKET_RE = re.compile(r"<([^<>]*)>")
_SIZE_PARAM_RE = re.compile(r"\bSIZE=(\d+)\b", re.IGNORECASE)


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


def extract_address(arg: str) -> str | None:
    """Extract an email address from ``<user@domain>`` or bare ``user@domain``."""
    arg = arg.strip()
    m = _ADDR_BRACKET_RE.search(arg)
    if m:
        return m.group(1).strip()
    token = arg.split()[0] if arg else ""
    if "@" in token:
        return token
    return None


@dataclass
class ServerConfig:
    listen_host: str = "0.0.0.0"
    listen_port: int = 25
    hostname: str = "mail.fracit.al"
    allowed_domains: frozenset[str] = field(
        default_factory=lambda: frozenset(
            {"fracit.al", "snootyrecords.music", "snooty.music", "darcy.cat"}
        )
    )
    allowed_recipients: dict[str, frozenset[str]] = field(default_factory=dict)
    max_bytes: int = 26214400
    spool_dir: Path = field(default_factory=lambda: Path("/var/lib/edge-mail/spool"))
    mailbox_dir: Path | None = None
    quarantine_dir: Path | None = None
    bridge_url: str = "http://172.16.5.217:7584/deliver"
    bridge_token: str = ""
    tls_cert: str = ""
    tls_key: str = ""
    max_conns_per_ip: int = 10
    rate_window_seconds: float = spam.DEFAULT_RATE_WINDOW_SECONDS
    rate_max_conns_per_window: int = spam.DEFAULT_MAX_CONNS_PER_WINDOW
    rate_max_msgs_per_window: int = spam.DEFAULT_MAX_MSGS_PER_WINDOW
    rate_exempt_ips: frozenset[str] = field(default_factory=frozenset)
    spam_quarantine_score: int = spam.DEFAULT_QUARANTINE_SCORE
    spam_reject_score: int = spam.DEFAULT_REJECT_SCORE
    estrogen_url: str = ""
    estrogen_token: str = ""
    estrogen_timeout: float = spam.DEFAULT_ESTROGEN_TIMEOUT
    retry_interval: float = 30.0

    @classmethod
    def from_env(cls) -> ServerConfig:
        listen_host, listen_port = parse_host_port(
            os.environ.get("EDGE_MAIL_LISTEN", "0.0.0.0:25"), 25
        )
        raw_domains = os.environ.get(
            "EDGE_MAIL_DOMAINS",
            "fracit.al,snootyrecords.music,snooty.music,darcy.cat",
        )
        domains = frozenset(
            d.strip().lower() for d in raw_domains.split(",") if d.strip()
        )
        allowed_recipients = spam.parse_allowed_recipients(
            os.environ.get("EDGE_MAIL_ALLOWED_RECIPIENTS", "")
        )
        raw_exempt = os.environ.get("EDGE_MAIL_RATE_EXEMPT_IPS", "")
        exempt_ips = frozenset(
            ip.strip() for ip in raw_exempt.split(",") if ip.strip()
        )
        spool_dir = Path(os.environ.get("EDGE_MAIL_SPOOL_DIR", "/var/lib/edge-mail/spool"))
        raw_mailbox_dir = os.environ.get("EDGE_MAIL_MAILBOX_DIR", "").strip()
        mailbox_dir = Path(raw_mailbox_dir) if raw_mailbox_dir else None
        raw_quarantine_dir = os.environ.get("EDGE_MAIL_QUARANTINE_DIR", "").strip()
        quarantine_dir = Path(raw_quarantine_dir) if raw_quarantine_dir else None
        return cls(
            listen_host=listen_host,
            listen_port=listen_port,
            hostname=os.environ.get("EDGE_MAIL_HOSTNAME", "mail.fracit.al").strip(),
            allowed_domains=domains,
            allowed_recipients=allowed_recipients,
            max_bytes=int(os.environ.get("EDGE_MAIL_MAX_BYTES", "26214400")),
            spool_dir=spool_dir,
            mailbox_dir=mailbox_dir,
            quarantine_dir=quarantine_dir,
            bridge_url=os.environ.get("EDGE_MAIL_BRIDGE_URL", "http://172.16.5.217:7584/deliver").strip(),
            bridge_token=os.environ.get("EDGE_MAIL_BRIDGE_TOKEN", "").strip(),
            tls_cert=os.environ.get("EDGE_MAIL_TLS_CERT", "").strip(),
            tls_key=os.environ.get("EDGE_MAIL_TLS_KEY", "").strip(),
            max_conns_per_ip=int(os.environ.get("EDGE_MAIL_MAX_CONNS_PER_IP", "10")),
            rate_window_seconds=float(
                os.environ.get("EDGE_MAIL_RATE_WINDOW_SECONDS", str(spam.DEFAULT_RATE_WINDOW_SECONDS))
            ),
            rate_max_conns_per_window=int(
                os.environ.get("EDGE_MAIL_RATE_MAX_CONNS_PER_WINDOW", str(spam.DEFAULT_MAX_CONNS_PER_WINDOW))
            ),
            rate_max_msgs_per_window=int(
                os.environ.get("EDGE_MAIL_RATE_MAX_MSGS_PER_WINDOW", str(spam.DEFAULT_MAX_MSGS_PER_WINDOW))
            ),
            rate_exempt_ips=exempt_ips,
            spam_quarantine_score=int(
                os.environ.get("EDGE_MAIL_SPAM_QUARANTINE_SCORE", str(spam.DEFAULT_QUARANTINE_SCORE))
            ),
            spam_reject_score=int(
                os.environ.get("EDGE_MAIL_SPAM_REJECT_SCORE", str(spam.DEFAULT_REJECT_SCORE))
            ),
            estrogen_url=os.environ.get("EDGE_MAIL_ESTROGEN_URL", "").strip(),
            estrogen_token=os.environ.get("EDGE_MAIL_ESTROGEN_TOKEN", "").strip(),
            estrogen_timeout=float(
                os.environ.get("EDGE_MAIL_ESTROGEN_TIMEOUT", str(spam.DEFAULT_ESTROGEN_TIMEOUT))
            ),
            retry_interval=float(os.environ.get("EDGE_MAIL_RETRY_INTERVAL", "30")),
        )


def _build_ssl_context(cert_path: str, key_path: str) -> ssl.SSLContext | None:
    if not cert_path or not key_path:
        return None
    if not (os.path.isfile(cert_path) and os.path.isfile(key_path)):
        LOG.warning("TLS cert/key not found (%s, %s); STARTTLS disabled", cert_path, key_path)
        return None
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    ctx.load_cert_chain(certfile=cert_path, keyfile=key_path)
    return ctx


def _post_to_bridge(bridge_url: str, bridge_token: str, payload: dict[str, Any]) -> None:
    body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    headers = {"Content-Type": "application/json"}
    if bridge_token:
        headers["Authorization"] = f"Bearer {bridge_token}"
    req = urllib.request.Request(bridge_url, data=body, headers=headers, method="POST")
    with urllib.request.urlopen(req, timeout=BRIDGE_TIMEOUT_SECONDS) as resp:
        status = getattr(resp, "status", 200)
        if not (200 <= status < 300):
            raise RuntimeError(f"bridge returned HTTP {status}")
        # The SMTP spool is our durable retry queue. A 2xx status without a
        # confirmed Signal result must never cause the original email to be
        # deleted. Reject empty, malformed or explicitly failed responses.
        response_bytes = resp.read(65537)
        if len(response_bytes) > 65536:
            raise RuntimeError("Signal delivery not confirmed: oversized bridge reply")
        try:
            response = json.loads(response_bytes.decode("utf-8"))
        except (ValueError, UnicodeDecodeError) as exc:
            raise RuntimeError("Signal delivery not confirmed: invalid bridge reply") from exc
        if not isinstance(response, dict) or response.get("ok") is not True:
            raise RuntimeError("Signal delivery not confirmed by bridge")


class EdgeMailServer:
    """Asyncio SMTP server with durable disk spool and background HTTP delivery."""

    def __init__(self, config: ServerConfig) -> None:
        self.config = config
        self._ssl_ctx = _build_ssl_context(config.tls_cert, config.tls_key)
        self._server: asyncio.Server | None = None
        self._worker_task: asyncio.Task[None] | None = None
        self._wakeup = asyncio.Event()
        self._stop_event = asyncio.Event()
        self._ip_conns: dict[str, int] = {}
        self._active_deliveries: set[str] = set()
        self._rate_limiter = spam.IPRateLimiter(
            window_seconds=config.rate_window_seconds,
            max_conns_per_window=config.rate_max_conns_per_window,
            max_msgs_per_window=config.rate_max_msgs_per_window,
            exempt_ips=config.rate_exempt_ips,
        )
        self._spam_filter = spam.SpamFilter(
            spam.SpamConfig(
                allowed_recipients=config.allowed_recipients,
                quarantine_score=config.spam_quarantine_score,
                reject_score=config.spam_reject_score,
                estrogen_url=config.estrogen_url,
                estrogen_token=config.estrogen_token,
                estrogen_timeout=config.estrogen_timeout,
            )
        )

    @property
    def bound_address(self) -> tuple[str, int]:
        if self._server is None or not self._server.sockets:
            raise RuntimeError("server is not started")
        sockname = self._server.sockets[0].getsockname()
        return str(sockname[0]), int(sockname[1])

    async def start(self) -> None:
        self.config.spool_dir.mkdir(parents=True, exist_ok=True)
        self._stop_event.clear()
        self._server = await asyncio.start_server(
            self._handle_client,
            host=self.config.listen_host,
            port=self.config.listen_port,
            limit=MAX_LINE_BYTES,
        )
        self._worker_task = asyncio.create_task(self._delivery_loop())
        self._wakeup.set()
        host, port = self.bound_address
        LOG.info(
            "Listening on %s:%d (hostname=%s, domains=%s, starttls=%s)",
            host,
            port,
            self.config.hostname,
            ",".join(sorted(self.config.allowed_domains)),
            bool(self._ssl_ctx),
        )

    async def stop(self) -> None:
        self._stop_event.set()
        self._wakeup.set()
        if self._server is not None:
            self._server.close()
            await self._server.wait_closed()
            self._server = None
        if self._worker_task is not None:
            self._worker_task.cancel()
            try:
                await self._worker_task
            except asyncio.CancelledError:
                pass
            self._worker_task = None

    def _write_spool(self, mail_from: str, rcpt_to: list[str], raw_bytes: bytes) -> Path:
        self.config.spool_dir.mkdir(parents=True, exist_ok=True)
        item_id = f"{int(time.time() * 1000)}-{uuid.uuid4().hex}"
        record = {
            "mail_from": mail_from,
            "rcpt_to": rcpt_to,
            "raw_b64": base64.b64encode(raw_bytes).decode("ascii"),
            "received_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        }
        tmp_path = self.config.spool_dir / f".tmp-{item_id}.json"
        final_path = self.config.spool_dir / f"{item_id}.json"
        data = json.dumps(record, ensure_ascii=False).encode("utf-8")
        fd = os.open(tmp_path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        try:
            os.write(fd, data)
            os.fsync(fd)
        finally:
            os.close(fd)
        os.replace(tmp_path, final_path)
        return final_path

    def _write_mailbox(self, mail_from: str, rcpt_to: list[str], raw_bytes: bytes) -> Path | None:
        """Keep a durable copy of the accepted message outside the spool.

        The spool file is deleted once the Signal bridge confirms delivery, so
        without this copy an accepted email cannot be reproduced afterwards.
        The responder polls this directory over ssh.
        """
        if self.config.mailbox_dir is None:
            return None
        self.config.mailbox_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
        item_id = f"{int(time.time() * 1000)}-{uuid.uuid4().hex}"
        tmp_sidecar = self.config.mailbox_dir / f".tmp-{item_id}.json"
        sidecar = self.config.mailbox_dir / f"{item_id}.json"
        tmp_target = self.config.mailbox_dir / f".tmp-{item_id}.eml"
        target = self.config.mailbox_dir / f"{item_id}.eml"
        meta = json.dumps(
            {
                "mail_from": mail_from,
                "rcpt_to": rcpt_to,
                "received_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            },
            ensure_ascii=False,
        ).encode("utf-8")
        sidecar_placed = False
        target_placed = False
        try:
            # Write and place the sidecar before the .eml so a reader polling
            # for *.eml always finds a complete metadata file alongside it.
            sfd = os.open(tmp_sidecar, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
            with os.fdopen(sfd, "wb") as fh:
                fh.write(meta)
                fh.flush()
                os.fsync(fh.fileno())
            os.replace(tmp_sidecar, sidecar)
            sidecar_placed = True

            efd = os.open(tmp_target, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
            with os.fdopen(efd, "wb") as fh:
                fh.write(raw_bytes)
                fh.flush()
                os.fsync(fh.fileno())
            os.replace(tmp_target, target)
            target_placed = True
            return target
        except BaseException:
            for leftover in (tmp_sidecar, tmp_target):
                try:
                    leftover.unlink(missing_ok=True)
                except OSError:
                    pass
            if sidecar_placed and not target_placed:
                try:
                    sidecar.unlink(missing_ok=True)
                except OSError:
                    pass
            raise

    def _write_quarantine(
        self,
        peer_ip: str,
        helo: str,
        mail_from: str,
        rcpt_to: list[str],
        raw_bytes: bytes,
        result: spam.SpamCheckResult,
    ) -> Path:
        qdir = self.config.quarantine_dir or (self.config.spool_dir.parent / "quarantine")
        qdir.mkdir(mode=0o700, parents=True, exist_ok=True)
        item_id = f"{int(time.time() * 1000)}-{uuid.uuid4().hex}"
        record = {
            "remote_ip": peer_ip,
            "helo": helo,
            "mail_from": mail_from,
            "rcpt_to": rcpt_to,
            "verdict": result.verdict,
            "score": result.score,
            "reasons": result.reasons,
            "source": result.source,
            "raw_b64": base64.b64encode(raw_bytes).decode("ascii"),
            "received_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        }
        tmp_path = qdir / f".tmp-{item_id}.json"
        final_path = qdir / f"{item_id}.json"
        data = json.dumps(record, ensure_ascii=False).encode("utf-8")
        fd = os.open(tmp_path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        try:
            os.write(fd, data)
            os.fsync(fd)
        finally:
            os.close(fd)
        os.replace(tmp_path, final_path)
        return final_path

    def _keep_empty_body_copy(self, key: str, raw_email: bytes, keep: int = 20) -> None:
        try:
            empty_dir = self.config.spool_dir.parent / "empty-body"
            empty_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
            target = empty_dir / (Path(key).stem + ".eml")
            target.write_bytes(raw_email)
            os.chmod(target, 0o600)
            copies = sorted(empty_dir.glob("*.eml"))
            for stale in copies[:-keep]:
                stale.unlink(missing_ok=True)
            LOG.warning("Kept raw copy of empty-body mail at %s", target)
        except OSError as exc:
            LOG.error("Could not keep empty-body copy for %s: %s", key, exc)

    async def _deliver_one(self, path: Path) -> bool:
        key = path.name
        if key in self._active_deliveries:
            return False
        self._active_deliveries.add(key)
        try:
            raw_record = await asyncio.to_thread(path.read_bytes)
            record = json.loads(raw_record.decode("utf-8"))
            raw_email = base64.b64decode(record["raw_b64"])
            processed = await asyncio.to_thread(
                processor.process_email,
                raw_email,
                record.get("rcpt_to") or [],
                record.get("mail_from") or "",
            )
            if processed["meta"].get("body_source") == "empty":
                LOG.warning(
                    "Mail body extraction was empty for %s (html=%d, plain=%d, fallback=%d)",
                    key,
                    processed["meta"].get("html_part_count", 0),
                    processed["meta"].get("plain_part_count", 0),
                    processed["meta"].get("fallback_part_count", 0),
                )
                # The spool file is deleted after delivery, so without this
                # copy an empty-body mail cannot be reproduced afterwards.
                await asyncio.to_thread(self._keep_empty_body_copy, key, raw_email)
            bridge_payload = {
                "message": processed["message"],
                "attachments": processed["attachments"],
                "meta": processed["meta"],
            }
            await asyncio.to_thread(
                _post_to_bridge,
                self.config.bridge_url,
                self.config.bridge_token,
                bridge_payload,
            )
            await asyncio.to_thread(path.unlink, missing_ok=True)
            LOG.info(
                "Delivered spool item %s (kept=%d, converted=%d, noise=%d)",
                key,
                len(processed["attachments"]),
                len(processed["converted_pruned"]),
                len(processed["pruned_noise"]),
            )
            return True
        except Exception as exc:
            LOG.warning("Delivery failed for %s: %s", key, exc)
            return False
        finally:
            self._active_deliveries.discard(key)

    async def flush_spool_once(self) -> None:
        if not self.config.spool_dir.exists():
            return
        files = sorted(
            p for p in self.config.spool_dir.iterdir()
            if p.is_file() and p.name.endswith(".json") and not p.name.startswith(".tmp-")
        )
        for path in files:
            if self._stop_event.is_set():
                return
            await self._deliver_one(path)

    async def _delivery_loop(self) -> None:
        while not self._stop_event.is_set():
            self._wakeup.clear()
            try:
                await self.flush_spool_once()
            except Exception as exc:
                LOG.exception("Unexpected error in delivery loop: %s", exc)
            try:
                await asyncio.wait_for(self._wakeup.wait(), timeout=self.config.retry_interval)
            except asyncio.TimeoutError:
                pass

    async def _send_line(self, writer: asyncio.StreamWriter, line: str) -> None:
        writer.write((line + "\r\n").encode("utf-8"))
        await writer.drain()

    async def _read_line(
        self, reader: asyncio.StreamReader, timeout: float
    ) -> bytes | None:
        try:
            line = await asyncio.wait_for(reader.readline(), timeout=timeout)
        except ValueError:
            # Exceeded StreamReader buffer limit (MAX_LINE_BYTES).
            raise OverflowError("line too long")
        if not line:
            return None
        if len(line) > MAX_LINE_BYTES:
            raise OverflowError("line too long")
        return line

    async def _handle_client(
        self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter
    ) -> None:
        peer = writer.get_extra_info("peername")
        peer_ip = str(peer[0]) if peer else "unknown"

        current = self._ip_conns.get(peer_ip, 0)
        if current >= self.config.max_conns_per_ip:
            try:
                await self._send_line(writer, "421 4.7.0 Too many connections")
            except OSError:
                pass
            writer.close()
            try:
                await writer.wait_closed()
            except OSError:
                pass
            return

        if not self._rate_limiter.allow_connection(peer_ip):
            LOG.warning("Connection rate limit exceeded for %s", peer_ip)
            try:
                await self._send_line(writer, "421 4.7.0 Connection rate limit exceeded")
            except OSError:
                pass
            writer.close()
            try:
                await writer.wait_closed()
            except OSError:
                pass
            return

        self._ip_conns[peer_ip] = current + 1
        tls_active = False
        greeted = False
        helo_domain = ""
        mail_from: str | None = None
        rcpt_to: list[str] = []

        try:
            await self._send_line(writer, f"220 {self.config.hostname} ESMTP edge-mail")

            while True:
                try:
                    raw_line = await self._read_line(reader, COMMAND_TIMEOUT_SECONDS)
                except asyncio.TimeoutError:
                    await self._send_line(writer, "421 4.4.2 Idle timeout")
                    break
                except OverflowError:
                    await self._send_line(writer, "500 5.5.2 Line too long")
                    break

                if raw_line is None:
                    break

                line = raw_line.decode("utf-8", errors="replace").rstrip("\r\n")
                if not line:
                    await self._send_line(writer, "500 5.5.2 Empty command")
                    continue

                parts = line.split(None, 1)
                cmd = parts[0].upper()
                arg = parts[1].strip() if len(parts) > 1 else ""

                if cmd == "EHLO":
                    if not arg:
                        await self._send_line(writer, "501 5.5.4 Syntax: EHLO hostname")
                        continue
                    greeted = True
                    helo_domain = arg.split()[0]
                    mail_from = None
                    rcpt_to = []
                    exts = [
                        self.config.hostname,
                        f"SIZE {self.config.max_bytes}",
                        "8BITMIME",
                        "SMTPUTF8",
                    ]
                    if self._ssl_ctx is not None and not tls_active:
                        exts.append("STARTTLS")
                    exts.append("ENHANCEDSTATUSCODES")
                    for idx, ext in enumerate(exts):
                        sep = "-" if idx < len(exts) - 1 else " "
                        await self._send_line(writer, f"250{sep}{ext}")

                elif cmd == "HELO":
                    if not arg:
                        await self._send_line(writer, "501 5.5.4 Syntax: HELO hostname")
                        continue
                    greeted = True
                    helo_domain = arg.split()[0]
                    mail_from = None
                    rcpt_to = []
                    await self._send_line(writer, f"250 {self.config.hostname}")

                elif cmd == "STARTTLS":
                    if self._ssl_ctx is None:
                        await self._send_line(writer, "454 4.7.0 TLS not available")
                        continue
                    if tls_active:
                        await self._send_line(writer, "503 5.5.1 TLS already active")
                        continue
                    await self._send_line(writer, "220 2.0.0 Ready to start TLS")
                    await writer.start_tls(self._ssl_ctx)
                    tls_active = True
                    greeted = False
                    helo_domain = ""
                    mail_from = None
                    rcpt_to = []

                elif cmd == "MAIL":
                    if not arg.upper().startswith("FROM:"):
                        await self._send_line(writer, "501 5.5.4 Syntax: MAIL FROM:<address>")
                        continue
                    from_part = arg[5:].strip()
                    size_match = _SIZE_PARAM_RE.search(from_part)
                    if size_match and int(size_match.group(1)) > self.config.max_bytes:
                        await self._send_line(writer, "552 5.3.4 Message size exceeds fixed limit")
                        continue
                    addr = extract_address(from_part)
                    if addr is None:
                        await self._send_line(writer, "501 5.1.7 Bad sender address syntax")
                        continue
                    mail_from = addr
                    rcpt_to = []
                    await self._send_line(writer, "250 2.1.0 Ok")

                elif cmd == "RCPT":
                    if mail_from is None:
                        await self._send_line(writer, "503 5.5.1 Need MAIL command")
                        continue
                    if not arg.upper().startswith("TO:"):
                        await self._send_line(writer, "501 5.5.4 Syntax: RCPT TO:<address>")
                        continue
                    addr = extract_address(arg[3:].strip())
                    if not addr or "@" not in addr:
                        await self._send_line(writer, "501 5.1.3 Bad recipient address syntax")
                        continue
                    domain = addr.rsplit("@", 1)[1].lower()
                    if domain not in self.config.allowed_domains:
                        await self._send_line(writer, "550 5.7.1 Relaying denied")
                        continue
                    if not self._spam_filter.is_recipient_allowed(addr):
                        LOG.info("Rejected unlisted recipient %s from %s", addr, peer_ip)
                        await self._send_line(writer, "550 5.1.1 User unknown")
                        continue
                    rcpt_to.append(addr)
                    await self._send_line(writer, "250 2.1.5 Ok")

                elif cmd == "DATA":
                    if mail_from is None:
                        await self._send_line(writer, "503 5.5.1 Need MAIL command")
                        continue
                    if not rcpt_to:
                        await self._send_line(writer, "503 5.5.1 Need RCPT command")
                        continue
                    await self._send_line(writer, "354 End data with <CR><LF>.<CR><LF>")

                    chunks: list[bytes] = []
                    total_bytes = 0
                    oversized = False
                    aborted = False

                    while True:
                        try:
                            data_line = await self._read_line(reader, DATA_TIMEOUT_SECONDS)
                        except asyncio.TimeoutError:
                            await self._send_line(writer, "421 4.4.2 Data timeout")
                            aborted = True
                            break
                        except OverflowError:
                            await self._send_line(writer, "500 5.5.2 Line too long")
                            aborted = True
                            break

                        if data_line is None:
                            aborted = True
                            break

                        if data_line in (b".\r\n", b".\n"):
                            break

                        # RFC 5321 section 4.5.2 dot-unstuffing.
                        if data_line.startswith(b".."):
                            data_line = data_line[1:]

                        total_bytes += len(data_line)
                        if total_bytes > self.config.max_bytes:
                            oversized = True
                            chunks.clear()
                            if total_bytes > self.config.max_bytes * 2:
                                await self._send_line(writer, "552 5.3.4 Message size exceeds fixed limit")
                                aborted = True
                                break
                            continue

                        if not oversized:
                            chunks.append(data_line)

                    if aborted:
                        break

                    if oversized:
                        mail_from = None
                        rcpt_to = []
                        await self._send_line(writer, "552 5.3.4 Message size exceeds fixed limit")
                        continue

                    raw_bytes = b"".join(chunks)

                    if not self._rate_limiter.allow_message(peer_ip):
                        LOG.warning("Message rate limit exceeded for %s", peer_ip)
                        mail_from = None
                        rcpt_to = []
                        await self._send_line(writer, "451 4.7.1 Message rate limit exceeded")
                        continue

                    spam_res = await asyncio.to_thread(
                        self._spam_filter.evaluate,
                        peer_ip,
                        helo_domain,
                        mail_from,
                        list(rcpt_to),
                        raw_bytes,
                    )
                    if spam_res.verdict == "reject":
                        LOG.warning(
                            "Rejected spam from %s (source=%s score=%d reasons=%s)",
                            peer_ip,
                            spam_res.source,
                            spam_res.score,
                            ",".join(spam_res.reasons),
                        )
                        mail_from = None
                        rcpt_to = []
                        await self._send_line(writer, "550 5.7.1 Message rejected as spam")
                        continue

                    if spam_res.verdict == "quarantine":
                        try:
                            qpath = await asyncio.to_thread(
                                self._write_quarantine,
                                peer_ip,
                                helo_domain,
                                mail_from,
                                list(rcpt_to),
                                raw_bytes,
                                spam_res,
                            )
                            LOG.warning(
                                "Quarantined message from %s at %s (source=%s score=%d reasons=%s)",
                                peer_ip,
                                qpath.name,
                                spam_res.source,
                                spam_res.score,
                                ",".join(spam_res.reasons),
                            )
                        except OSError as exc:
                            LOG.error("Failed to write quarantine file: %s", exc)
                            await self._send_line(writer, "451 4.3.0 Temporary local storage failure")
                            continue
                        mail_from = None
                        rcpt_to = []
                        await self._send_line(writer, "250 2.0.0 Queued")
                        continue

                    mailbox_path: Path | None = None
                    try:
                        # Archive to mailbox_dir before spooling so a mailbox
                        # write failure returns 451 cleanly without creating a
                        # duplicate spool item on client retry.
                        mailbox_path = await asyncio.to_thread(
                            self._write_mailbox, mail_from, list(rcpt_to), raw_bytes
                        )
                        try:
                            await asyncio.to_thread(
                                self._write_spool, mail_from, list(rcpt_to), raw_bytes
                            )
                        except OSError:
                            if mailbox_path is not None:
                                for placed in (mailbox_path, mailbox_path.with_suffix(".json")):
                                    try:
                                        placed.unlink(missing_ok=True)
                                    except OSError:
                                        pass
                            raise
                    except OSError as exc:
                        LOG.error("Failed to write message storage: %s", exc)
                        await self._send_line(writer, "451 4.3.0 Temporary local storage failure")
                        continue

                    mail_from = None
                    rcpt_to = []
                    await self._send_line(writer, "250 2.0.0 Queued")
                    self._wakeup.set()

                elif cmd == "RSET":
                    mail_from = None
                    rcpt_to = []
                    await self._send_line(writer, "250 2.0.0 Ok")

                elif cmd == "NOOP":
                    await self._send_line(writer, "250 2.0.0 Ok")

                elif cmd == "QUIT":
                    await self._send_line(writer, "221 2.0.0 Bye")
                    break

                else:
                    if not greeted and cmd in ("VRFY", "EXPN"):
                        await self._send_line(writer, "252 2.5.2 Cannot VRFY user")
                    else:
                        await self._send_line(writer, "502 5.5.2 Command not recognized")

        except (ConnectionResetError, BrokenPipeError, ssl.SSLError, OSError) as exc:
            LOG.debug("Connection from %s closed: %s", peer_ip, exc)
        finally:
            remaining = self._ip_conns.get(peer_ip, 1) - 1
            if remaining <= 0:
                self._ip_conns.pop(peer_ip, None)
            else:
                self._ip_conns[peer_ip] = remaining
            writer.close()
            try:
                await writer.wait_closed()
            except OSError:
                pass


async def _run_main() -> None:
    logging.basicConfig(
        level=os.environ.get("EDGE_MAIL_LOG_LEVEL", "INFO").upper(),
        format="%(asctime)s %(levelname)s %(name)s: %(message)s",
    )
    config = ServerConfig.from_env()
    server = EdgeMailServer(config)
    await server.start()

    stop_event = asyncio.Event()
    loop = asyncio.get_running_loop()
    for sig in (signal.SIGINT, signal.SIGTERM):
        try:
            loop.add_signal_handler(sig, stop_event.set)
        except NotImplementedError:
            pass

    await stop_event.wait()
    LOG.info("Shutting down edge-mail server")
    await server.stop()


def main() -> None:
    asyncio.run(_run_main())


if __name__ == "__main__":
    main()
