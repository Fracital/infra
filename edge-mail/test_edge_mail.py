#!/usr/bin/env python3
"""Unit tests for edge-mail processor, SMTP server, and Signal bridge."""

from __future__ import annotations

import asyncio
import base64
import io
import json
import os
import smtplib
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import urllib.error
import urllib.request
import zipfile
from email.message import EmailMessage
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from unittest import mock

_THIS_DIR = str(Path(__file__).resolve().parent)
if _THIS_DIR not in sys.path:
    sys.path.insert(0, _THIS_DIR)

import processor  # noqa: E402
import server as smtp_server  # noqa: E402
import signal_bridge  # noqa: E402
import spam  # noqa: E402


def _make_docx_bytes(heading: str, paragraph: str, table_rows: list[list[str]]) -> bytes:
    """Build a minimal valid .docx zip archive in memory."""
    w = "http://schemas.openxmlformats.org/wordprocessingml/2006/main"
    tr_xml_parts: list[str] = []
    for row in table_rows:
        tc_parts = [
            f"<w:tc><w:p><w:r><w:t>{cell}</w:t></w:r></w:p></w:tc>"
            for cell in row
        ]
        tr_xml_parts.append("<w:tr>" + "".join(tc_parts) + "</w:tr>")
    doc_xml = (
        f'<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
        f'<w:document xmlns:w="{w}"><w:body>'
        f'<w:p><w:pPr><w:pStyle w:val="Heading1"/></w:pPr><w:r><w:t>{heading}</w:t></w:r></w:p>'
        f'<w:p><w:r><w:t>{paragraph}</w:t></w:r></w:p>'
        f'<w:tbl>{"".join(tr_xml_parts)}</w:tbl>'
        f"</w:body></w:document>"
    )
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("word/document.xml", doc_xml.encode("utf-8"))
    return buf.getvalue()


def _make_odt_bytes(heading: str, paragraph: str) -> bytes:
    """Build a minimal valid .odt zip archive in memory."""
    content_xml = (
        '<?xml version="1.0" encoding="UTF-8"?>'
        '<office:document-content '
        'xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0" '
        'xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0">'
        "<office:body><office:text>"
        f'<text:h text:outline-level="2">{heading}</text:h>'
        f"<text:p>{paragraph}</text:p>"
        "</office:text></office:body></office:document-content>"
    )
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("content.xml", content_xml.encode("utf-8"))
    return buf.getvalue()


def _make_xlsx_bytes(shared_strings: list[str], rows: list[list[tuple[str, str, str]]]) -> bytes:
    """Build a minimal valid .xlsx zip archive in memory.

    Each cell tuple is ``(cell_ref, cell_type, value)``.
    """
    ns = "http://schemas.openxmlformats.org/spreadsheetml/2006/main"
    si_xml = "".join(f"<si><t>{s}</t></si>" for s in shared_strings)
    ss_xml = f'<?xml version="1.0" encoding="UTF-8"?><sst xmlns="{ns}">{si_xml}</sst>'

    row_xml_parts: list[str] = []
    for r_idx, row in enumerate(rows, start=1):
        c_parts: list[str] = []
        for ref, ctype, val in row:
            t_attr = f' t="{ctype}"' if ctype else ""
            c_parts.append(f'<c r="{ref}"{t_attr}><v>{val}</v></c>')
        row_xml_parts.append(f'<row r="{r_idx}">{"".join(c_parts)}</row>')
    sheet_xml = (
        f'<?xml version="1.0" encoding="UTF-8"?>'
        f'<worksheet xmlns="{ns}"><sheetData>{"".join(row_xml_parts)}</sheetData></worksheet>'
    )
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("xl/sharedStrings.xml", ss_xml.encode("utf-8"))
        zf.writestr("xl/worksheets/sheet1.xml", sheet_xml.encode("utf-8"))
    return buf.getvalue()


class TestHTMLSanitizationAndMarkdown(unittest.TestCase):
    def test_inline_named_html_part_is_message_body(self) -> None:
        # Some transactional mail includes an inline filename on the root
        # HTML MIME part. It is still the message body, not an attachment.
        msg = EmailMessage()
        msg["From"] = "no-reply@example.test"
        msg["To"] = "user@example.test"
        msg["Subject"] = "Your test verification code"
        msg.make_related()
        body = EmailMessage()
        body.set_content(
            "<html><body><p>Enter code <strong>123456</strong> to sign in.</p></body></html>",
            subtype="html",
        )
        body.add_header("Content-Disposition", "inline", filename="message.html")
        msg.attach(body)

        result = processor.process_email(msg.as_bytes())
        self.assertIn("Enter code", result["message"])
        self.assertIn("123456", result["message"])
        self.assertNotIn("(empty body)", result["message"])
        self.assertNotIn("message.html", result["converted_pruned"])
        self.assertEqual(result["meta"]["body_source"], "html")

    def test_named_related_html_without_disposition_is_body_fallback(self) -> None:
        msg = EmailMessage()
        msg["From"] = "no-reply@example.test"
        msg["To"] = "user@example.test"
        msg["Subject"] = "Your verification link"
        msg.make_related()
        body = EmailMessage()
        body.set_content(
            "<html><body><p>Use <a href='https://example.test/login'>this link</a></p></body></html>",
            subtype="html",
        )
        body.set_param("name", "email.html", header="Content-Type")
        msg.attach(body)

        result = processor.process_email(msg.as_bytes())
        self.assertIn("[this link](https://example.test/login)", result["message"])
        self.assertNotIn("(empty body)", result["message"])
        self.assertEqual(result["meta"]["body_source"], "fallback")
        self.assertNotIn("email.html", result["converted_pruned"])

    def test_amp_html_only_body_fallback(self) -> None:
        msg = EmailMessage()
        msg["From"] = "no-reply@example.test"
        msg["To"] = "user@example.test"
        msg["Subject"] = "Your sign-in code"
        msg.make_mixed()
        body = EmailMessage()
        body.set_content("<html><body><p>Code 654321</p></body></html>", subtype="x-amp-html")
        msg.attach(body)

        result = processor.process_email(msg.as_bytes())
        self.assertIn("Code 654321", result["message"])
        self.assertNotIn("(empty body)", result["message"])
        self.assertEqual(result["meta"]["body_source"], "fallback")

    def test_mjml_font_size_zero_wrappers_keep_body(self) -> None:
        # MJML and react-email set font-size:0px on column wrappers and reset
        # it on the content. The 2026-12-17 Anthropic sign-in mail arrived
        # as "(empty body)" because the wrapper subtree was skipped.
        html = """<html><head><title>t</title></head><body>
        <div style="display:none;opacity:0;max-height:0">Preheader text</div>
        <table><tr><td style="direction:ltr;font-size:0px;padding:20px 0">
        <div style="font-size:0px;text-align:left;display:inline-block;width:100%">
        <div style="font-family:Arial;font-size:16px;line-height:24px">Click below to sign in.</div>
        <a href="https://example.test/magic-link#token" style="font-size:16px">Sign in</a>
        </div></td></tr></table></body></html>"""
        md = processor.html_to_markdown(html)
        self.assertIn("Click below to sign in.", md)
        self.assertIn("[Sign in](https://example.test/magic-link#token)", md)
        self.assertNotIn("Preheader text", md)

    def test_font_size_zero_padding_text_is_still_dropped(self) -> None:
        md = processor.html_to_markdown('<div style="font-size:0">padding junk</div><p>Real text</p>')
        self.assertEqual(md, "Real text")

    def test_unclosed_tags_do_not_leak_font_size_state(self) -> None:
        html = '<div style="font-size:0"><p>junk</div><p>Visible after unclosed p'
        self.assertEqual(processor.html_to_markdown(html), "Visible after unclosed p")

    def test_fully_hidden_html_body_uses_lenient_pass(self) -> None:
        msg = EmailMessage()
        msg["From"] = "no-reply@example.test"
        msg["To"] = "user@example.test"
        msg["Subject"] = "Your secure link"
        msg.set_content(
            '<html><body><div style="opacity:0">Open https://example.test/link</div></body></html>',
            subtype="html",
        )
        result = processor.process_email(msg.as_bytes())
        self.assertIn("https://example.test/link", result["message"])
        self.assertNotIn("(empty body)", result["message"])
        self.assertEqual(result["meta"]["body_source"], "html-lenient")

    def test_html_sanitization_and_markdown_elements(self) -> None:
        html = """
        <html>
          <head><title>Hidden Head</title><style>.x { color: red; }</style></head>
          <body>
            <!-- secret comment -->
            <script>alert("xss")</script>
            <noscript>no js</noscript>
            <svg><text>svg noise</text></svg>
            <iframe src="https://evil.example/frame"></iframe>
            <div style="display: none">Hidden preheader text</div>
            <span style="visibility:hidden">Invisible span</span>
            <p style="opacity: 0;">Zero opacity</p>
            <p style="font-size: 0px">Zero font</p>
            <img src="https://tracker.example/open.php?id=1" width="1" height="1" alt="px">
            <img src="https://cdn.example/1x1.gif" alt="pixel">
            <h1>Quarterly\u200b Report\ufeff</h1>
            <p>Hello <strong>world</strong> and <em>friends</em>! Use <code>edge-mail</code>.</p>
            <p>Visit <a href="https://fracit.al/docs">Fracital Docs</a> or
               <a href="https://fracit.al">https://fracit.al</a> or
               <a href="javascript:alert(1)">bad link</a>.</p>
            <blockquote><p>Quoted line</p></blockquote>
            <ul>
              <li>Alpha\u00ad</li>
              <li>Beta\u034f</li>
            </ul>
            <ol>
              <li>First</li>
              <li>Second</li>
            </ol>
            <pre><code>line1\nline2</code></pre>
            <hr>
            <table>
              <tr><th>Name</th><th>Score</th></tr>
              <tr><td>Alice</td><td>42</td></tr>
              <tr><td>Bob</td><td>99</td></tr>
            </table>
          </body>
        </html>
        """
        msg = EmailMessage()
        msg["From"] = "sender@example.org"
        msg["To"] = "inbox@fracit.al"
        msg["Subject"] = "HTML Test"
        msg["Date"] = "Wed, 16 Dec 2026 22:00:00 +0000"
        msg.set_content("Plain fallback body")
        msg.add_alternative(html, subtype="html")

        res = processor.process_email(msg.as_bytes())
        md = res["message"]

        # Stripped noise must be absent.
        for banned in (
            "Hidden Head",
            "color: red",
            "secret comment",
            'alert("xss")',
            "no js",
            "svg noise",
            "evil.example",
            "Hidden preheader",
            "Invisible span",
            "Zero opacity",
            "Zero font",
            "open.php",
            "1x1.gif",
            "javascript:",
            "\u200b",
            "\ufeff",
            "\u00ad",
            "\u034f",
        ):
            self.assertNotIn(banned, md)

        # Converted Markdown elements must be present.
        self.assertIn("**From:** sender@example.org", md)
        self.assertIn("**Subject:** HTML Test", md)
        self.assertIn("# Quarterly Report", md)
        self.assertIn("**world**", md)
        self.assertIn("*friends*", md)
        self.assertIn("`edge-mail`", md)
        self.assertIn("[Fracital Docs](https://fracit.al/docs)", md)
        self.assertIn("https://fracit.al", md)
        self.assertNotIn("[https://fracit.al](https://fracit.al)", md)
        self.assertIn("bad link", md)
        self.assertIn("> Quoted line", md)
        self.assertIn("- Alpha", md)
        self.assertIn("- Beta", md)
        self.assertIn("1. First", md)
        self.assertIn("2. Second", md)
        self.assertIn("```\nline1\nline2\n```", md)
        self.assertIn("---", md)
        self.assertIn("| Name | Score |", md)
        self.assertIn("| Alice | 42 |", md)
        self.assertIn("| Bob | 99 |", md)

    def test_plain_text_fallback_and_rcpt_to_fallback(self) -> None:
        msg = EmailMessage()
        msg["From"] = "alice@example.org"
        msg["Subject"] = "Plain Only"
        msg.set_content("Line 1\u200b\n\n\n\nLine 2\u200c")

        res = processor.process_email(
            msg.as_bytes(),
            rcpt_to=["target@fracit.al"],
            mail_from="alice@example.org",
        )
        md = res["message"]
        self.assertIn("**To:** target@fracit.al", md)
        self.assertIn("Line 1\n\nLine 2", md)
        self.assertNotIn("\u200b", md)
        self.assertNotIn("\u200c", md)


class TestAttachmentConversionAndPruning(unittest.TestCase):
    def test_convertible_attachments_pruned_and_inlined(self) -> None:
        msg = EmailMessage()
        msg["From"] = "reports@example.org"
        msg["To"] = "inbox@fracit.al"
        msg["Subject"] = "Weekly Bundle"
        msg.set_content("See attached files.")

        msg.add_attachment(
            b"host,status\nedge,ok\ndevbox,ok\n",
            maintype="text",
            subtype="csv",
            filename="status.csv",
        )
        msg.add_attachment(
            b'{"ok":true,"count":3}',
            maintype="application",
            subtype="json",
            filename="summary.json",
        )
        msg.add_attachment(
            b"Quick plain note.\nSecond line.",
            maintype="text",
            subtype="plain",
            filename="notes.txt",
        )
        msg.add_attachment(
            b"<h2>HTML Attachment</h2><p>Clean <b>content</b><script>bad()</script></p>",
            maintype="text",
            subtype="html",
            filename="report.html",
        )
        msg.add_attachment(
            rb"{\rtf1\ansi{\fonttbl\f0 Arial;}Hello \b RTF\b0\par World}",
            maintype="application",
            subtype="rtf",
            filename="memo.rtf",
        )
        msg.add_attachment(
            _make_docx_bytes(
                "Docx Title",
                "Docx paragraph text.",
                [["Key", "Val"], ["A", "1"]],
            ),
            maintype="application",
            subtype="vnd.openxmlformats-officedocument.wordprocessingml.document",
            filename="brief.docx",
        )
        msg.add_attachment(
            _make_odt_bytes("ODT Heading", "ODT body paragraph."),
            maintype="application",
            subtype="vnd.oasis.opendocument.text",
            filename="spec.odt",
        )
        msg.add_attachment(
            _make_xlsx_bytes(
                ["Region", "Latency", "Ashburn"],
                [
                    [("A1", "s", "0"), ("B1", "s", "1")],
                    [("A2", "s", "2"), ("B2", "", "12")],
                ],
            ),
            maintype="application",
            subtype="vnd.openxmlformats-officedocument.spreadsheetml.sheet",
            filename="metrics.xlsx",
        )

        res = processor.process_email(msg.as_bytes())
        self.assertEqual(res["attachments"], [])
        self.assertEqual(
            set(res["converted_pruned"]),
            {
                "status.csv",
                "summary.json",
                "notes.txt",
                "report.html",
                "memo.rtf",
                "brief.docx",
                "spec.odt",
                "metrics.xlsx",
            },
        )
        md = res["message"]
        self.assertIn("### Attachment (converted & pruned): status.csv", md)
        self.assertIn("| edge | ok |", md)
        self.assertIn('  "count": 3', md)
        self.assertIn("Quick plain note.", md)
        self.assertIn("## HTML Attachment", md)
        self.assertNotIn("bad()", md)
        self.assertIn("Hello RTF", md)
        self.assertIn("# Docx Title", md)
        self.assertIn("Docx paragraph text.", md)
        self.assertIn("| A | 1 |", md)
        self.assertIn("## ODT Heading", md)
        self.assertIn("ODT body paragraph.", md)
        self.assertIn("| Region | Latency |", md)
        self.assertIn("| Ashburn | 12 |", md)

    def test_pdf_text_pruned_and_scanned_pdf_kept(self) -> None:
        text_pdf_bytes = b"%PDF-1.4 fake text pdf"
        scanned_pdf_bytes = b"%PDF-1.4 fake scanned pdf"

        def fake_run(cmd, input=None, **kwargs):
            if input == text_pdf_bytes:
                return subprocess.CompletedProcess(
                    cmd,
                    0,
                    stdout=b"Invoice #1042\nTotal due: $120.00\nThank you for your business.",
                    stderr=b"",
                )
            return subprocess.CompletedProcess(cmd, 0, stdout=b"   \n ", stderr=b"")

        msg = EmailMessage()
        msg["From"] = "billing@example.org"
        msg["To"] = "inbox@fracit.al"
        msg["Subject"] = "Two PDFs"
        msg.set_content("Attached are two PDFs.")
        msg.add_attachment(
            text_pdf_bytes, maintype="application", subtype="pdf", filename="invoice.pdf"
        )
        msg.add_attachment(
            scanned_pdf_bytes, maintype="application", subtype="pdf", filename="scan.pdf"
        )

        with mock.patch("processor.subprocess.run", side_effect=fake_run):
            res = processor.process_email(msg.as_bytes())

        self.assertIn("invoice.pdf", res["converted_pruned"])
        self.assertNotIn("scan.pdf", res["converted_pruned"])
        self.assertIn("Invoice #1042", res["message"])
        self.assertEqual(len(res["attachments"]), 1)
        self.assertEqual(res["attachments"][0]["filename"], "scan.pdf")
        self.assertEqual(
            base64.b64decode(res["attachments"][0]["data_b64"]),
            scanned_pdf_bytes,
        )

    def test_png_kept_and_noise_pruned(self) -> None:
        png_bytes = b"\x89PNG\r\n\x1a\n" + b"\x00" * 6000
        tiny_cid_gif = b"GIF89a" + b"\x00" * 50

        msg = EmailMessage()
        msg["From"] = "friend@example.org"
        msg["To"] = "inbox@fracit.al"
        msg["Subject"] = "Photo and noise"
        msg.set_content("Here is a photo.")
        msg.add_attachment(png_bytes, maintype="image", subtype="png", filename="photo.png")
        msg.add_attachment(
            tiny_cid_gif,
            maintype="image",
            subtype="gif",
            filename="sig.gif",
            disposition="inline",
            cid="<sig123@example.org>",
        )
        msg.add_attachment(
            b"pkcs7 signature bytes",
            maintype="application",
            subtype="pkcs7-signature",
            filename="smime.p7s",
        )
        msg.add_attachment(
            b"pgp sig",
            maintype="application",
            subtype="pgp-signature",
            filename="signature.asc",
        )
        msg.add_attachment(
            b"tnef blob",
            maintype="application",
            subtype="ms-tnef",
            filename="winmail.dat",
        )

        res = processor.process_email(msg.as_bytes())
        self.assertEqual(len(res["attachments"]), 1)
        self.assertEqual(res["attachments"][0]["filename"], "photo.png")
        self.assertEqual(base64.b64decode(res["attachments"][0]["data_b64"]), png_bytes)
        self.assertEqual(
            set(res["pruned_noise"]),
            {"sig.gif", "smime.p7s", "signature.asc", "winmail.dat"},
        )
        self.assertIn("Attachments forwarded: photo.png", res["message"])
        self.assertIn("Pruned noise items: 4", res["message"])


class TestSMTPServerAndDelivery(unittest.TestCase):
    def test_bridge_json_error_is_not_confirmed_as_delivery(self) -> None:
        class Unacknowledged:
            status = 200
            headers = {"Content-Type": "application/json"}

            def __enter__(self):
                return self

            def __exit__(self, *args):
                return None

            def read(self, _limit=-1):
                return b'{"ok": false, "error": "unconfirmed"}'

        with mock.patch.object(urllib.request, "urlopen", return_value=Unacknowledged()):
            with self.assertRaisesRegex(RuntimeError, "not confirmed"):
                smtp_server._post_to_bridge(
                    "http://127.0.0.1:7584/deliver",
                    "test-token",
                    {"message": "Test message", "attachments": []},
                )

    def test_smtp_relay_rejection_spool_and_bridge_delivery(self) -> None:
        delivered: list[dict] = []
        auth_headers: list[str] = []
        delivered_event = threading.Event()

        class MockBridgeHandler(BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                return

            def do_POST(self):
                if self.path != "/deliver":
                    self.send_response(404)
                    self.end_headers()
                    return
                auth_headers.append(self.headers.get("Authorization", ""))
                length = int(self.headers.get("Content-Length", "0"))
                body = json.loads(self.rfile.read(length).decode("utf-8"))
                delivered.append(body)
                delivered_event.set()
                resp = json.dumps({"ok": True}).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(resp)))
                self.end_headers()
                self.wfile.write(resp)

        mock_http = HTTPServer(("127.0.0.1", 0), MockBridgeHandler)
        http_port = mock_http.server_address[1]
        http_thread = threading.Thread(target=mock_http.serve_forever, daemon=True)
        http_thread.start()

        with tempfile.TemporaryDirectory() as tmpdir:
            spool_dir = Path(tmpdir) / "spool"
            cfg = smtp_server.ServerConfig(
                listen_host="127.0.0.1",
                listen_port=0,
                hostname="mail.fracit.al",
                allowed_domains=frozenset({"fracit.al"}),
                max_bytes=1024 * 1024,
                spool_dir=spool_dir,
                bridge_url=f"http://127.0.0.1:{http_port}/deliver",
                bridge_token="test-secret-token",
                retry_interval=1.0,
            )

            loop = asyncio.new_event_loop()
            srv = smtp_server.EdgeMailServer(cfg)
            ready = threading.Event()
            bound: list[tuple[str, int]] = []

            def run_loop() -> None:
                asyncio.set_event_loop(loop)
                loop.run_until_complete(srv.start())
                bound.append(srv.bound_address)
                ready.set()
                loop.run_forever()

            srv_thread = threading.Thread(target=run_loop, daemon=True)
            srv_thread.start()
            self.assertTrue(ready.wait(timeout=5.0))
            smtp_host, smtp_port = bound[0]

            try:
                with smtplib.SMTP(smtp_host, smtp_port, timeout=5) as client:
                    client.ehlo("test.client")
                    # Reject relaying outside allowed domain.
                    code, _ = client.mail("sender@outside.example")
                    self.assertEqual(code, 250)
                    code, resp = client.rcpt("victim@otherdomain.example")
                    self.assertEqual(code, 550)
                    self.assertIn(b"Relaying denied", resp)

                    # Accept allowed domain and test dot-unstuffing.
                    msg = EmailMessage()
                    msg["From"] = "sender@outside.example"
                    msg["To"] = "x@fracit.al"
                    msg["Subject"] = "SMTP Integration"
                    msg.set_content("Hello from SMTP!\n.Leading dot line")
                    client.send_message(msg, from_addr="sender@outside.example", to_addrs=["x@fracit.al"])

                self.assertTrue(delivered_event.wait(timeout=5.0))
                self.assertEqual(len(delivered), 1)
                self.assertEqual(auth_headers[0], "Bearer test-secret-token")
                payload = delivered[0]
                self.assertIn("**Subject:** SMTP Integration", payload["message"])
                self.assertIn(".Leading dot line", payload["message"])

                # Spool should be empty once delivery succeeds.
                deadline = time.monotonic() + 2.0
                while list(spool_dir.glob("*.json")) and time.monotonic() < deadline:
                    time.sleep(0.05)
                self.assertEqual(list(spool_dir.glob("*.json")), [])
            finally:
                fut = asyncio.run_coroutine_threadsafe(srv.stop(), loop)
                fut.result(timeout=5.0)
                loop.call_soon_threadsafe(loop.stop)
                srv_thread.join(timeout=5.0)
                loop.close()
                mock_http.shutdown()
                mock_http.server_close()


class TestSignalBridge(unittest.TestCase):
    def test_rpc_ignores_notification_until_matching_send_ack(self) -> None:
        listen = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        listen.bind(("127.0.0.1", 0))
        listen.listen(1)
        port = listen.getsockname()[1]

        def serve() -> None:
            with listen:
                conn, _ = listen.accept()
                with conn:
                    request = b""
                    while b"\n" not in request:
                        request += conn.recv(1024)
                    req = json.loads(request.split(b"\n")[0])
                    unrelated = {"jsonrpc": "2.0", "method": "receive", "params": {}}
                    ack = {"jsonrpc": "2.0", "id": req["id"], "result": {"timestamp": 12345}}
                    conn.sendall((json.dumps(unrelated) + "\n" + json.dumps(ack) + "\n").encode())

        thread = threading.Thread(target=serve, daemon=True)
        thread.start()
        result = signal_bridge.send_signal_rpc(
            "127.0.0.1", port, "+15550109999", "Test message", [], timeout=2.0
        )
        thread.join(timeout=2.0)
        self.assertEqual(result["result"]["timestamp"], 12345)

    def test_rpc_rejects_notification_without_matching_ack(self) -> None:
        listen = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        listen.bind(("127.0.0.1", 0))
        listen.listen(1)
        port = listen.getsockname()[1]

        def serve() -> None:
            with listen:
                conn, _ = listen.accept()
                with conn:
                    conn.recv(2048)
                    conn.sendall(b'{"jsonrpc":"2.0","method":"receive","params":{}}\n')

        thread = threading.Thread(target=serve, daemon=True)
        thread.start()
        with self.assertRaisesRegex(RuntimeError, "matching"):
            signal_bridge.send_signal_rpc(
                "127.0.0.1", port, "+15550109999", "Test message", [], timeout=2.0
            )
        thread.join(timeout=2.0)

    def test_health_auth_deliver_and_cleanup(self) -> None:
        rpc_requests: list[dict] = []
        observed_files_during_rpc: list[bool] = []

        rpc_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        rpc_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        rpc_sock.bind(("127.0.0.1", 0))
        rpc_sock.listen(5)
        rpc_port = rpc_sock.getsockname()[1]
        rpc_stop = threading.Event()

        def rpc_worker() -> None:
            rpc_sock.settimeout(0.2)
            while not rpc_stop.is_set():
                try:
                    conn, _ = rpc_sock.accept()
                except socket.timeout:
                    continue
                except OSError:
                    break
                with conn:
                    data = b""
                    while b"\n" not in data:
                        chunk = conn.recv(65536)
                        if not chunk:
                            break
                        data += chunk
                    req = json.loads(data.decode("utf-8").strip())
                    rpc_requests.append(req)
                    for path in req["params"]["attachments"]:
                        observed_files_during_rpc.append(os.path.isfile(path))
                    resp = {"jsonrpc": "2.0", "id": req["id"], "result": {"timestamp": 12345}}
                    conn.sendall((json.dumps(resp) + "\n").encode("utf-8"))

        rpc_thread = threading.Thread(target=rpc_worker, daemon=True)
        rpc_thread.start()

        with tempfile.TemporaryDirectory() as tmpdir:
            attach_dir = Path(tmpdir) / "attachments"
            cfg = signal_bridge.BridgeConfig(
                listen_host="127.0.0.1",
                listen_port=0,
                token="bridge-tok",
                rpc_host="127.0.0.1",
                rpc_port=rpc_port,
                recipient="+15550109999",
                attach_dir=attach_dir,
            )
            srv = signal_bridge.create_bridge_server(cfg)
            port = srv.server_address[1]
            t = threading.Thread(target=srv.serve_forever, daemon=True)
            t.start()

            try:
                # 1. GET /health
                with urllib.request.urlopen(f"http://127.0.0.1:{port}/health", timeout=5) as r:
                    self.assertEqual(r.status, 200)
                    self.assertEqual(json.loads(r.read().decode("utf-8")), {"ok": True})

                # 2. POST /deliver without valid token -> 401
                bad_req = urllib.request.Request(
                    f"http://127.0.0.1:{port}/deliver",
                    data=b'{"message":"hi"}',
                    headers={"Content-Type": "application/json", "Authorization": "Bearer wrong"},
                    method="POST",
                )
                with self.assertRaises(urllib.error.HTTPError) as ctx:
                    urllib.request.urlopen(bad_req, timeout=5)
                self.assertEqual(ctx.exception.code, 401)

                # 3. POST /deliver with attachment and path-traversal filename
                att_bytes = b"\x89PNG\r\n\x1a\nfakeimage"
                body = json.dumps(
                    {
                        "message": "Hello Signal",
                        "attachments": [
                            {
                                "filename": "../../etc/passwd",
                                "content_type": "image/png",
                                "data_b64": base64.b64encode(att_bytes).decode("ascii"),
                            }
                        ],
                    }
                ).encode("utf-8")
                good_req = urllib.request.Request(
                    f"http://127.0.0.1:{port}/deliver",
                    data=body,
                    headers={"Content-Type": "application/json", "Authorization": "Bearer bridge-tok"},
                    method="POST",
                )
                with urllib.request.urlopen(good_req, timeout=5) as r:
                    self.assertEqual(r.status, 200)
                    resp_json = json.loads(r.read().decode("utf-8"))
                    self.assertTrue(resp_json["ok"])
                    self.assertEqual(resp_json["result"], {"timestamp": 12345})

                self.assertEqual(len(rpc_requests), 1)
                sent = rpc_requests[0]
                self.assertEqual(sent["method"], "send")
                self.assertEqual(sent["params"]["recipient"], ["+15550109999"])
                self.assertEqual(sent["params"]["message"], "Hello Signal")
                self.assertEqual(len(sent["params"]["attachments"]), 1)
                staged_path = Path(sent["params"]["attachments"][0])
                self.assertTrue(str(staged_path).startswith(str(attach_dir.resolve())))
                self.assertEqual(observed_files_during_rpc, [True])
                # Staged file and temp subdir must be cleaned up after RPC finishes.
                self.assertFalse(staged_path.exists())
                self.assertEqual(list(attach_dir.iterdir()), [])
            finally:
                srv.shutdown()
                srv.server_close()
                rpc_stop.set()
                rpc_sock.close()
                rpc_thread.join(timeout=2.0)

    def test_markdown_to_signal_utf16_styles(self) -> None:
        md = (
            "## Hello\n"
            "Emoji \U0001F4E7 **bold** and *italic* and `code` and ~~old~~\n"
            "- [fracit.al](https://fracit.al)\n"
        )
        plain, styles = signal_bridge.markdown_to_signal(md)
        self.assertNotIn("##", plain)
        self.assertNotIn("**", plain)
        self.assertNotIn("~~", plain)
        self.assertIn("• fracit.al (https://fracit.al)", plain)
        self.assertIn("0:5:BOLD", styles)
        # Verify UTF-16 offset after surrogate-pair emoji matches "bold"
        utf16_bytes = plain.encode("utf-16-le")
        found_bold = False
        found_mono = False
        for s in styles:
            start_s, len_s, kind = s.split(":")
            st, ln = int(start_s), int(len_s)
            slice_txt = utf16_bytes[st * 2 : (st + ln) * 2].decode("utf-16-le")
            if kind == "BOLD" and slice_txt == "bold":
                found_bold = True
            if kind == "MONOSPACE" and slice_txt == "code":
                found_mono = True
        self.assertTrue(found_bold, styles)
        self.assertTrue(found_mono, styles)

    def test_signal_routes_matching_and_fallback(self) -> None:
        routes = signal_bridge.parse_signal_routes(
            "alice@example.com=+15550101111|+15550103333, bob@example.com=+15550102222"
        )
        self.assertEqual(
            routes,
            {
                "alice@example.com": ["+15550101111", "+15550103333"],
                "bob@example.com": ["+15550102222"],
            },
        )
        # Exact match routes to all mapped recipients for that address.
        self.assertEqual(
            signal_bridge.resolve_signal_recipients(
                {"rcpt_to": ["ALICE@Example.com"]}, "+15550109999", routes
            ),
            ["+15550101111", "+15550103333"],
        )
        # Plus-addressed match routes to the base local-part recipients.
        self.assertEqual(
            signal_bridge.resolve_signal_recipients(
                {"rcpt_to": ["alice+tag@example.com"]}, "+15550109999", routes
            ),
            ["+15550101111", "+15550103333"],
        )
        # Unmapped address falls back to default recipient.
        self.assertEqual(
            signal_bridge.resolve_signal_recipients(
                {"rcpt_to": ["other@example.com"]}, "+15550109999", routes
            ),
            ["+15550109999"],
        )
        # Multi-recipient mail delivers to mapped + default recipients without duplicates.
        self.assertEqual(
            signal_bridge.resolve_signal_recipients(
                {"rcpt_to": ["alice@example.com", "other@example.com"]}, "+15550109999", routes
            ),
            ["+15550101111", "+15550103333", "+15550109999"],
        )

    def test_snooty_and_darcy_signal_routes(self) -> None:
        snoot = "snoot-id-test"
        vida = "vida-id-test"
        routes = signal_bridge.parse_signal_routes(
            ",".join(
                [
                    f"mgmt@snootyrecords.music={snoot}|{vida}",
                    f"mgmt@snooty.music={snoot}|{vida}",
                    f"press@snootyrecords.music={snoot}|{vida}",
                    f"press@snooty.music={snoot}|{vida}",
                    f"live@snootyrecords.music={snoot}|{vida}",
                    f"live@snooty.music={snoot}|{vida}",
                    f"support@snootyrecords.music={snoot}|{vida}",
                    f"support@snooty.music={snoot}|{vida}",
                    f"darcy@darcy.cat={vida}",
                    f"darcy@snootyrecords.music={vida}",
                    f"darcy@snooty.music={vida}",
                    f"jenny@snootyrecords.music={snoot}",
                    f"jenny@snooty.music={snoot}",
                ]
            )
        )
        for local in ("mgmt", "press", "live", "support"):
            for dom in ("snootyrecords.music", "snooty.music"):
                self.assertEqual(
                    signal_bridge.resolve_signal_recipients(
                        {"rcpt_to": [f"{local}@{dom}"]}, vida, routes
                    ),
                    [snoot, vida],
                )
        for addr in ("darcy@darcy.cat", "darcy@snootyrecords.music", "darcy@snooty.music"):
            self.assertEqual(
                signal_bridge.resolve_signal_recipients({"rcpt_to": [addr]}, vida, routes),
                [vida],
            )
        for addr in ("jenny@snootyrecords.music", "jenny@snooty.music"):
            self.assertEqual(
                signal_bridge.resolve_signal_recipients({"rcpt_to": [addr]}, vida, routes),
                [snoot],
            )


class TestAntiSpamAndAllowlist(unittest.TestCase):
    def test_recipient_allowlist_parsing_and_matching(self) -> None:
        allow_csv = spam.parse_allowed_recipients(
            "mgmt@snootyrecords.music,darcy@darcy.cat,jenny@snooty.music"
        )
        self.assertTrue(spam.is_recipient_allowed("mgmt@snootyrecords.music", allow_csv))
        self.assertTrue(spam.is_recipient_allowed("MGMT+booking@SnootyRecords.Music", allow_csv))
        self.assertTrue(spam.is_recipient_allowed("darcy@darcy.cat", allow_csv))
        self.assertFalse(spam.is_recipient_allowed("catchall@snootyrecords.music", allow_csv))
        self.assertFalse(spam.is_recipient_allowed("nobody@darcy.cat", allow_csv))

        allow_json = spam.parse_allowed_recipients(
            '{"snooty.music": ["mgmt", "press"], "example.org": ["*"]}'
        )
        self.assertTrue(spam.is_recipient_allowed("press@snooty.music", allow_json))
        self.assertFalse(spam.is_recipient_allowed("sales@snooty.music", allow_json))
        self.assertTrue(spam.is_recipient_allowed("anything@example.org", allow_json))

        # Empty allowlist disables strict filtering.
        self.assertTrue(spam.is_recipient_allowed("any@fracit.al", {}))

    def test_ip_rate_limiter_sliding_window(self) -> None:
        limiter = spam.IPRateLimiter(
            window_seconds=60.0,
            max_conns_per_window=2,
            max_msgs_per_window=2,
            exempt_ips=frozenset({"127.0.0.99"}),
        )
        self.assertTrue(limiter.allow_connection("203.0.113.10", now=100.0))
        self.assertTrue(limiter.allow_connection("203.0.113.10", now=110.0))
        self.assertFalse(limiter.allow_connection("203.0.113.10", now=120.0))
        # After window expires, connections are allowed again.
        self.assertTrue(limiter.allow_connection("203.0.113.10", now=161.0))

        self.assertTrue(limiter.allow_message("203.0.113.10", now=200.0))
        self.assertTrue(limiter.allow_message("203.0.113.10", now=205.0))
        self.assertFalse(limiter.allow_message("203.0.113.10", now=210.0))
        self.assertTrue(limiter.allow_message("203.0.113.10", now=261.0))

        # Exempt IP is never limited.
        for i in range(5):
            self.assertTrue(limiter.allow_connection("127.0.0.99", now=300.0 + i))
            self.assertTrue(limiter.allow_message("127.0.0.99", now=300.0 + i))

    def test_local_spam_scoring_allow_quarantine_reject(self) -> None:
        # Clean message -> allow
        clean = EmailMessage()
        clean["From"] = "booking@venue.example"
        clean["To"] = "live@snootyrecords.music"
        clean["Subject"] = "Autumn tour dates"
        clean["Date"] = "Sun, 20 Dec 2026 10:00:00 +0000"
        clean["Message-ID"] = "<tour-1@venue.example>"
        clean["Authentication-Results"] = "mx.example; spf=pass; dkim=pass; dmarc=pass"
        clean.set_content("Hi team, would love to book a show in October.")
        clean_payload = spam.build_check_payload(
            "198.51.100.5", "mail.venue.example", "booking@venue.example", ["live@snootyrecords.music"], clean.as_bytes()
        )
        clean_res = spam.score_local(clean_payload)
        self.assertEqual(clean_res.verdict, "allow")
        self.assertEqual(clean_res.score, 0)

        # Medium-score suspicious mail -> quarantine
        med = EmailMessage()
        med["From"] = "promo@growth.xyz"
        med["To"] = "press@snootyrecords.music"
        med["Subject"] = "Guest post opportunity for your site"
        med["Date"] = "Sun, 20 Dec 2026 10:05:00 +0000"
        med["Message-ID"] = "<seo-1@growth.xyz>"
        med.set_content("We offer SEO services and backlinks to grow your business fast.")
        med_payload = spam.build_check_payload(
            "198.51.100.6", "mail.growth.xyz", "promo@growth.xyz", ["press@snootyrecords.music"], med.as_bytes()
        )
        med_res = spam.score_local(med_payload)
        self.assertEqual(med_res.verdict, "quarantine")
        self.assertGreaterEqual(med_res.score, 35)
        self.assertLess(med_res.score, 70)

        # High-score phishing + failed SPF/DMARC + raw IP URL -> reject
        bad = EmailMessage()
        bad["From"] = "security@bank-alerts.xyz"
        bad["To"] = "support@snootyrecords.music"
        bad["Subject"] = "URGENT VERIFY YOUR ACCOUNT IMMEDIATELY!!!"
        bad["Authentication-Results"] = "mx.example; spf=fail; dkim=fail; dmarc=fail"
        bad.set_content(
            "Account suspended! Confirm your password and send wire transfer at http://198.51.100.99/login"
        )
        bad_payload = spam.build_check_payload(
            "198.51.100.99", "198.51.100.99", "bounce@evil.top", ["support@snootyrecords.music"], bad.as_bytes()
        )
        bad_res = spam.score_local(bad_payload)
        self.assertEqual(bad_res.verdict, "reject")
        self.assertGreaterEqual(bad_res.score, 70)
        self.assertIn("spf-fail", bad_res.reasons)
        self.assertIn("dmarc-fail", bad_res.reasons)
        self.assertIn("url-raw-ip", bad_res.reasons)

    def test_estrogen_webhook_contract_and_fail_open(self) -> None:
        captured: list[tuple[str, str, dict]] = []

        class MockEstrogenHandler(BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                return

            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0"))
                body = json.loads(self.rfile.read(length).decode("utf-8"))
                captured.append((self.path, self.headers.get("Authorization", ""), body))
                resp = json.dumps(
                    {"verdict": "reject", "score": 88, "reasons": ["estrogen-block"], "ttlSec": 300}
                ).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(resp)))
                self.end_headers()
                self.wfile.write(resp)

        srv = HTTPServer(("127.0.0.1", 0), MockEstrogenHandler)
        port = srv.server_address[1]
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
        try:
            msg = EmailMessage()
            msg["From"] = "sender@example.org"
            msg["To"] = "mgmt@snootyrecords.music"
            msg["Subject"] = "Hello"
            msg["Date"] = "Sun, 20 Dec 2026 10:00:00 +0000"
            msg["Message-ID"] = "<h1@example.org>"
            msg.set_content("Normal text")

            sf = spam.SpamFilter(
                spam.SpamConfig(
                    estrogen_url=f"http://127.0.0.1:{port}",
                    estrogen_token="est-tok",
                    estrogen_timeout=2.0,
                )
            )
            res = sf.evaluate(
                "203.0.113.5", "mail.example.org", "sender@example.org", ["mgmt@snootyrecords.music"], msg.as_bytes()
            )
            self.assertEqual(res.verdict, "reject")
            self.assertEqual(res.source, "estrogen")
            self.assertEqual(res.score, 88)
            self.assertEqual(res.reasons, ["estrogen-block"])
            self.assertEqual(len(captured), 1)
            path, auth, body = captured[0]
            self.assertEqual(path, "/api/email/check")
            self.assertEqual(auth, "Bearer est-tok")
            for key in (
                "remoteIp",
                "helo",
                "mailFrom",
                "rcptTo",
                "subject",
                "headers",
                "textExcerpt",
                "spfResult",
                "dkimResult",
                "dmarcResult",
            ):
                self.assertIn(key, body)
        finally:
            srv.shutdown()
            srv.server_close()

        # Unreachable webhook cleanly fails open to local scorer.
        sf_down = spam.SpamFilter(
            spam.SpamConfig(
                estrogen_url="http://127.0.0.1:1/api/email/check",
                estrogen_timeout=0.5,
            )
        )
        fallback_res = sf_down.evaluate(
            "203.0.113.5", "mail.example.org", "sender@example.org", ["mgmt@snootyrecords.music"], msg.as_bytes()
        )
        self.assertEqual(fallback_res.source, "local")
        self.assertEqual(fallback_res.verdict, "allow")

    def test_smtp_allowlist_spam_rejection_quarantine_and_rate_limit(self) -> None:
        delivered: list[dict] = []
        delivered_event = threading.Event()

        class MockBridgeHandler(BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                return

            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0"))
                body = json.loads(self.rfile.read(length).decode("utf-8"))
                delivered.append(body)
                delivered_event.set()
                resp = json.dumps({"ok": True}).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(resp)))
                self.end_headers()
                self.wfile.write(resp)

        mock_http = HTTPServer(("127.0.0.1", 0), MockBridgeHandler)
        http_port = mock_http.server_address[1]
        threading.Thread(target=mock_http.serve_forever, daemon=True).start()

        with tempfile.TemporaryDirectory() as tmpdir:
            spool_dir = Path(tmpdir) / "spool"
            quarantine_dir = Path(tmpdir) / "quarantine"
            allowlist = spam.parse_allowed_recipients(
                "mgmt@snootyrecords.music,darcy@darcy.cat,jenny@snooty.music"
            )
            cfg = smtp_server.ServerConfig(
                listen_host="127.0.0.1",
                listen_port=0,
                hostname="mail.fracit.al",
                allowed_domains=frozenset({"fracit.al", "snootyrecords.music", "snooty.music", "darcy.cat"}),
                allowed_recipients=allowlist,
                spool_dir=spool_dir,
                quarantine_dir=quarantine_dir,
                bridge_url=f"http://127.0.0.1:{http_port}/deliver",
                bridge_token="tok",
                rate_max_conns_per_window=20,
                rate_max_msgs_per_window=3,
                retry_interval=0.5,
            )

            loop = asyncio.new_event_loop()
            srv = smtp_server.EdgeMailServer(cfg)
            ready = threading.Event()
            bound: list[tuple[str, int]] = []

            def run_loop() -> None:
                asyncio.set_event_loop(loop)
                loop.run_until_complete(srv.start())
                bound.append(srv.bound_address)
                ready.set()
                loop.run_forever()

            srv_thread = threading.Thread(target=run_loop, daemon=True)
            srv_thread.start()
            self.assertTrue(ready.wait(timeout=5.0))
            smtp_host, smtp_port = bound[0]

            try:
                with smtplib.SMTP(smtp_host, smtp_port, timeout=5) as client:
                    client.ehlo("mail.sender.example")
                    # 1. Unlisted address on allowed domain -> 550 5.1.1 User unknown
                    client.mail("fan@sender.example")
                    code, resp = client.rcpt("catchall@snootyrecords.music")
                    self.assertEqual(code, 550)
                    self.assertIn(b"5.1.1", resp)
                    client.rset()

                    # 2. Listed address accepts RCPT, spam payload rejected with 550 5.7.1
                    spam_msg = EmailMessage()
                    spam_msg["From"] = "scam@evil.xyz"
                    spam_msg["To"] = "mgmt@snootyrecords.music"
                    spam_msg["Subject"] = "VERIFY YOUR ACCOUNT NOW!!!"
                    spam_msg["Authentication-Results"] = "mx; spf=fail; dmarc=fail"
                    spam_msg.set_content(
                        "Account suspended. Confirm your password at http://198.51.100.77/phish"
                    )
                    with self.assertRaises(smtplib.SMTPDataError) as ctx:
                        client.send_message(
                            spam_msg,
                            from_addr="scam@evil.xyz",
                            to_addrs=["mgmt@snootyrecords.music"],
                        )
                    self.assertEqual(ctx.exception.smtp_code, 550)
                    self.assertIn(b"5.7.1", ctx.exception.smtp_error)

                    # 3. Medium-score mail is quarantined and NOT delivered to bridge.
                    q_msg = EmailMessage()
                    q_msg["From"] = "seo@spammy.xyz"
                    q_msg["To"] = "darcy@darcy.cat"
                    q_msg["Subject"] = "Guest post opportunity"
                    q_msg["Date"] = "Sun, 20 Dec 2026 10:00:00 +0000"
                    q_msg["Message-ID"] = "<q1@spammy.xyz>"
                    q_msg.set_content("Buy backlinks and SEO services to grow your business fast.")
                    client.send_message(
                        q_msg, from_addr="seo@spammy.xyz", to_addrs=["darcy@darcy.cat"]
                    )
                    self.assertEqual(len(list(quarantine_dir.glob("*.json"))), 1)

                    # 4. Clean mail is accepted and delivered to bridge.
                    ok_msg = EmailMessage()
                    ok_msg["From"] = "friend@sender.example"
                    ok_msg["To"] = "jenny@snooty.music"
                    ok_msg["Subject"] = "Demo tape"
                    ok_msg["Date"] = "Sun, 20 Dec 2026 10:01:00 +0000"
                    ok_msg["Message-ID"] = "<ok1@sender.example>"
                    ok_msg.set_content("Hey Jenny, here is the tracklist.")
                    client.send_message(
                        ok_msg, from_addr="friend@sender.example", to_addrs=["jenny@snooty.music"]
                    )

                    # 5. Fourth message from same IP hits message rate limit -> 451
                    with self.assertRaises(smtplib.SMTPDataError) as rl_ctx:
                        client.send_message(
                            ok_msg, from_addr="friend@sender.example", to_addrs=["jenny@snooty.music"]
                        )
                    self.assertEqual(rl_ctx.exception.smtp_code, 451)

                self.assertTrue(delivered_event.wait(timeout=5.0))
                self.assertEqual(len(delivered), 1)
                self.assertIn("Demo tape", delivered[0]["message"])
            finally:
                fut = asyncio.run_coroutine_threadsafe(srv.stop(), loop)
                fut.result(timeout=5.0)
                loop.call_soon_threadsafe(loop.stop)
                srv_thread.join(timeout=5.0)
                loop.close()
                mock_http.shutdown()
                mock_http.server_close()

    def test_write_mailbox_atomic_and_mode(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            spool_dir = Path(tmp) / "spool"
            mailbox_dir = Path(tmp) / "mailbox"
            cfg = smtp_server.ServerConfig(
                listen_host="127.0.0.1",
                listen_port=0,
                allowed_domains=frozenset({"frvr.com"}),
                spool_dir=spool_dir,
                mailbox_dir=mailbox_dir,
                bridge_url="http://127.0.0.1:1/deliver",
            )
            srv = smtp_server.EdgeMailServer(cfg)
            raw = b"From: scott@cloudflare.com\r\nTo: darcy@frvr.com\r\nSubject: Hi\r\n\r\nHello\r\n"
            target = srv._write_mailbox("scott@cloudflare.com", ["darcy@frvr.com"], raw)
            self.assertIsNotNone(target)
            assert target is not None
            self.assertTrue(target.is_file())
            self.assertEqual(target.read_bytes(), raw)
            self.assertEqual(target.stat().st_mode & 0o777, 0o600)
            sidecar = target.with_suffix(".json")
            self.assertTrue(sidecar.is_file())
            self.assertEqual(sidecar.stat().st_mode & 0o777, 0o600)
            meta = json.loads(sidecar.read_text(encoding="utf-8"))
            self.assertEqual(meta["mail_from"], "scott@cloudflare.com")
            self.assertEqual(meta["rcpt_to"], ["darcy@frvr.com"])
            self.assertEqual(list(mailbox_dir.glob(".tmp-*")), [])

    def test_data_returns_451_and_skips_spool_when_mailbox_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            spool_dir = Path(tmp) / "spool"
            # A regular file at mailbox_dir forces mkdir/write to fail with OSError.
            mailbox_blocker = Path(tmp) / "mailbox-is-a-file"
            mailbox_blocker.write_text("block", encoding="utf-8")
            cfg = smtp_server.ServerConfig(
                listen_host="127.0.0.1",
                listen_port=0,
                allowed_domains=frozenset({"frvr.com"}),
                spool_dir=spool_dir,
                mailbox_dir=mailbox_blocker,
                bridge_url="http://127.0.0.1:1/deliver",
                spam_quarantine_score=100,
                spam_reject_score=200,
            )
            srv = smtp_server.EdgeMailServer(cfg)
            loop = asyncio.new_event_loop()
            started = threading.Event()

            def run_srv() -> None:
                asyncio.set_event_loop(loop)
                loop.run_until_complete(srv.start())
                started.set()
                loop.run_forever()

            srv_thread = threading.Thread(target=run_srv, daemon=True)
            srv_thread.start()
            self.assertTrue(started.wait(timeout=5.0))
            try:
                host, port = srv.bound_address
                with smtplib.SMTP(host, port, timeout=5) as client:
                    msg = EmailMessage()
                    msg["From"] = "scott@cloudflare.com"
                    msg["To"] = "darcy@frvr.com"
                    msg["Subject"] = "Auth"
                    msg["Date"] = "Sun, 20 Dec 2026 10:02:00 +0000"
                    msg["Message-ID"] = "<m1@cloudflare.com>"
                    msg.set_content("Test body")
                    with self.assertRaises(smtplib.SMTPDataError) as ctx:
                        client.send_message(
                            msg,
                            from_addr="scott@cloudflare.com",
                            to_addrs=["darcy@frvr.com"],
                        )
                    self.assertEqual(ctx.exception.smtp_code, 451)
                    self.assertEqual(list(spool_dir.glob("*.json")), [])
            finally:
                fut = asyncio.run_coroutine_threadsafe(srv.stop(), loop)
                fut.result(timeout=5.0)
                loop.call_soon_threadsafe(loop.stop)
                srv_thread.join(timeout=5.0)
                loop.close()

    def test_data_rolls_back_mailbox_when_spool_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            mailbox_dir = Path(tmp) / "mailbox"
            spool_dir = Path(tmp) / "spool"
            cfg = smtp_server.ServerConfig(
                listen_host="127.0.0.1",
                listen_port=0,
                allowed_domains=frozenset({"frvr.com"}),
                spool_dir=spool_dir,
                mailbox_dir=mailbox_dir,
                bridge_url="http://127.0.0.1:1/deliver",
                spam_quarantine_score=100,
                spam_reject_score=200,
            )
            srv = smtp_server.EdgeMailServer(cfg)

            def fail_spool(*_args: object, **_kwargs: object) -> Path:
                raise OSError("simulated spool failure")

            srv._write_spool = fail_spool  # type: ignore[method-assign]
            loop = asyncio.new_event_loop()
            started = threading.Event()

            def run_srv() -> None:
                asyncio.set_event_loop(loop)
                loop.run_until_complete(srv.start())
                started.set()
                loop.run_forever()

            srv_thread = threading.Thread(target=run_srv, daemon=True)
            srv_thread.start()
            self.assertTrue(started.wait(timeout=5.0))
            try:
                host, port = srv.bound_address
                with smtplib.SMTP(host, port, timeout=5) as client:
                    msg = EmailMessage()
                    msg["From"] = "scott@cloudflare.com"
                    msg["To"] = "darcy@frvr.com"
                    msg["Subject"] = "Rollback"
                    msg["Date"] = "Sun, 20 Dec 2026 10:03:00 +0000"
                    msg["Message-ID"] = "<m2@cloudflare.com>"
                    msg.set_content("Test body")
                    with self.assertRaises(smtplib.SMTPDataError) as ctx:
                        client.send_message(
                            msg,
                            from_addr="scott@cloudflare.com",
                            to_addrs=["darcy@frvr.com"],
                        )
                    self.assertEqual(ctx.exception.smtp_code, 451)
                    self.assertEqual(list(mailbox_dir.glob("*.eml")), [])
                    self.assertEqual(list(mailbox_dir.glob("*.json")), [])
            finally:
                fut = asyncio.run_coroutine_threadsafe(srv.stop(), loop)
                fut.result(timeout=5.0)
                loop.call_soon_threadsafe(loop.stop)
                srv_thread.join(timeout=5.0)
                loop.close()


if __name__ == "__main__":
    unittest.main()
