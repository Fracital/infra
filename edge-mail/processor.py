#!/usr/bin/env python3
"""MIME email parser, HTML-to-Markdown sanitizer, and attachment pruner.

Stdlib-only except for an optional ``pdftotext`` subprocess call for PDF
attachments. Designed to turn arbitrary inbound emails into compact Markdown
plus only the binary attachments that cannot be represented as text.
"""

from __future__ import annotations

import base64
import csv
import email
import email.policy
import io
import json
import os
import re
import subprocess
import xml.etree.ElementTree as ET
import zipfile
from html.parser import HTMLParser
from typing import Any

MAX_BODY_CHARS = 12000
MAX_CONVERTED_CHARS = 8000
MAX_KEEP_ATTACHMENT_BYTES = 20 * 1024 * 1024
MAX_TABLE_ROWS = 60
INLINE_NOISE_IMAGE_MAX_BYTES = 4096
PDF_MIN_TEXT_CHARS = 20
PDF_TIMEOUT_SECONDS = 15

ZERO_WIDTH_RE = re.compile(r"[\u200b\u200c\u200d\ufeff\u034f\u00ad\u2060]")
MULTI_BLANK_RE = re.compile(r"\n{3,}")
MULTI_SPACE_RE = re.compile(r"[ \t]+")
# font-size:0 is not here on purpose. MJML and react-email templates set
# font-size:0px on column wrappers to remove inline-block gaps and reset the
# size on the children. Skipping that subtree dropped whole transactional
# mails (the 2026-12-17 03:16 UTC Anthropic sign-in mail came out as
# "(empty body)"). FONT_SIZE_RE handles it per text node instead.
INVISIBLE_STYLE_RE = re.compile(
    r"(?:display\s*:\s*none"
    r"|visibility\s*:\s*hidden"
    r"|opacity\s*:\s*0(?:\.0+)?(?:\s*;|\s*$))",
    re.IGNORECASE,
)
FONT_SIZE_RE = re.compile(r"(?:^|;)\s*font-size\s*:\s*([0-9]*\.?[0-9]+)", re.IGNORECASE)
STYLE_DIM_RE = re.compile(
    r"(?:^|;)\s*(width|height)\s*:\s*([0-9]+(?:\.[0-9]+)?)\s*(?:px)?\s*(?:;|$)",
    re.IGNORECASE,
)
TRACKING_URL_RE = re.compile(
    r"(?:1x1|pixel|open\.php|/wf/open|/track/open|/track/click"
    r"|mailtrack|beacon|list-manage\.com/track|mandrillapp\.com/track"
    r"|sendgrid\.net/wf/open|mailchimp\.com/track|google-analytics\.com/collect)",
    re.IGNORECASE,
)

NOISE_FILENAMES = frozenset({"smime.p7s", "signature.asc", "winmail.dat"})
NOISE_CONTENT_TYPES = frozenset(
    {
        "application/pkcs7-signature",
        "application/x-pkcs7-signature",
        "application/pgp-signature",
        "application/ms-tnef",
    }
)

TEXT_PLAIN_EXTS = frozenset({".txt", ".md"})
TEXT_CODE_EXTS: dict[str, str] = {
    ".log": "text",
    ".xml": "xml",
    ".yaml": "yaml",
    ".yml": "yaml",
    ".ics": "ics",
    ".eml": "text",
}
HTML_EXTS = frozenset({".html", ".htm"})
CSV_EXTS = frozenset({".csv", ".tsv"})


def strip_zero_width(text: str) -> str:
    """Remove zero-width and soft-hyphen characters used as spam padding."""
    return ZERO_WIDTH_RE.sub("", text)


def clean_markdown(text: str) -> str:
    """Normalize line endings, strip zero-width spam, and collapse blank lines."""
    text = text.replace("\r\n", "\n").replace("\r", "\n")
    text = strip_zero_width(text)
    lines = [line.rstrip() for line in text.split("\n")]
    text = "\n".join(lines)
    text = MULTI_BLANK_RE.sub("\n\n", text)
    return text.strip()


def truncate_text(text: str, limit: int, marker: str = "\n\n[Truncated]") -> str:
    """Truncate text cleanly at a character limit."""
    if len(text) <= limit:
        return text
    cut = text[:limit].rstrip()
    return cut + marker


def format_size(size: int) -> str:
    """Format a byte count as a compact human-readable string."""
    if size < 1024:
        return f"{size} B"
    if size < 1024 * 1024:
        return f"{size / 1024:.1f} KB"
    return f"{size / (1024 * 1024):.1f} MB"


def _escape_md_cell(value: str) -> str:
    """Escape pipes and collapse newlines for a single Markdown table cell."""
    cleaned = MULTI_SPACE_RE.sub(" ", strip_zero_width(value).replace("\r", " ").replace("\n", " ")).strip()
    return cleaned.replace("|", "\\|")


def render_markdown_table(rows: list[list[str]], max_rows: int | None = None) -> str:
    """Render a 2D list of strings as a GitHub-flavored Markdown table."""
    non_empty = [row for row in rows if any(cell.strip() for cell in row)]
    if not non_empty:
        return ""
    truncated = False
    if max_rows is not None and len(non_empty) > max_rows:
        non_empty = non_empty[:max_rows]
        truncated = True

    width = max(len(r) for r in non_empty)
    if width == 0:
        return ""

    normalized = [
        [_escape_md_cell(r[i] if i < len(r) else "") for i in range(width)]
        for r in non_empty
    ]
    header = normalized[0]
    sep = ["---"] * width
    lines = [
        "| " + " | ".join(header) + " |",
        "| " + " | ".join(sep) + " |",
    ]
    for row in normalized[1:]:
        lines.append("| " + " | ".join(row) + " |")
    if truncated:
        lines.append(f"\n[Table truncated at {max_rows} rows]")
    return "\n".join(lines)


def _is_tracking_pixel(attrs: dict[str, str]) -> bool:
    """Detect 1x1 / tiny tracking images and known tracking pixel URLs."""
    src = attrs.get("src", "").strip()
    if TRACKING_URL_RE.search(src):
        return True

    for dim_attr in ("width", "height"):
        raw = attrs.get(dim_attr, "").strip().lower().rstrip("px")
        if raw:
            try:
                if float(raw) <= 2.0:
                    return True
            except ValueError:
                pass

    style = attrs.get("style", "")
    if style:
        for _, val in STYLE_DIM_RE.findall(style):
            try:
                if float(val) <= 2.0:
                    return True
            except ValueError:
                pass
    return False


def _is_safe_url(url: str) -> bool:
    """Reject javascript:, data:, and vbscript: URLs."""
    cleaned = re.sub(r"[\x00-\x20]+", "", url).lower()
    if cleaned.startswith(("javascript:", "data:", "vbscript:")):
        return False
    return bool(cleaned)


class _HTMLToMarkdownParser(HTMLParser):
    """State-machine HTML parser that strips noise and emits clean Markdown."""

    SKIP_TAGS = frozenset({"script", "style", "noscript", "svg", "iframe", "head"})
    VOID_TAGS = frozenset(
        {"area", "base", "br", "col", "embed", "hr", "img", "input", "link", "meta", "param", "source", "track", "wbr"}
    )

    def __init__(self, honor_hidden_styles: bool = True) -> None:
        super().__init__(convert_charrefs=True)
        self._honor_hidden_styles = honor_hidden_styles
        # (tag, text suppressed by an inherited font-size of 0)
        self._font_stack: list[tuple[str, bool]] = []
        self._out: list[str] = []
        self._skip_depth: int = 0
        self._invisible_stack: list[bool] = []
        self._pre_depth: int = 0
        self._code_depth: int = 0
        self._blockquote_depth: int = 0
        self._list_stack: list[tuple[str, int]] = []  # ("ul"|"ol", counter)
        self._link_stack: list[tuple[str, list[str]]] = []
        self._table_stack: list[dict[str, Any]] = []
        self._cell_buf: list[str] | None = None

    def _emit(self, text: str) -> None:
        if not text:
            return
        if self._link_stack:
            self._link_stack[-1][1].append(text)
            return
        if self._cell_buf is not None:
            self._cell_buf.append(text)
            return
        self._out.append(text)

    def _ensure_blank_line(self) -> None:
        if self._cell_buf is not None or self._link_stack:
            return
        if not self._out:
            return
        tail = "".join(self._out[-3:])
        if tail.endswith("\n\n"):
            return
        if tail.endswith("\n"):
            self._out.append("\n")
        else:
            self._out.append("\n\n")

    def _ensure_newline(self) -> None:
        if self._cell_buf is not None or self._link_stack:
            return
        if not self._out:
            return
        tail = self._out[-1]
        if not tail.endswith("\n"):
            self._out.append("\n")

    def _bq_prefix(self) -> str:
        return "> " * self._blockquote_depth

    def handle_starttag(self, tag: str, attrs_list: list[tuple[str, str | None]]) -> None:
        tag = tag.lower()
        attrs = {k.lower(): (v or "") for k, v in attrs_list}

        is_void = tag in self.VOID_TAGS
        is_hidden = False
        if self._skip_depth > 0:
            if not is_void:
                self._skip_depth += 1
            return

        style = attrs.get("style", "")
        style_hidden = bool(style and INVISIBLE_STYLE_RE.search(style))
        if self._honor_hidden_styles:
            style_hidden = style_hidden or "hidden" in attrs
        else:
            style_hidden = False
        if tag in self.SKIP_TAGS or style_hidden:
            is_hidden = True
            if not is_void:
                self._skip_depth += 1
                self._invisible_stack.append(True)
            return

        if not is_void:
            self._invisible_stack.append(is_hidden)
            zero_font = self._font_stack[-1][1] if self._font_stack else False
            size_match = FONT_SIZE_RE.search(style) if style else None
            if size_match:
                try:
                    zero_font = float(size_match.group(1)) == 0.0
                except ValueError:
                    pass
            self._font_stack.append((tag, zero_font and self._honor_hidden_styles))

        if tag == "img":
            if _is_tracking_pixel(attrs):
                return
            alt = attrs.get("alt", "").strip()
            src = attrs.get("src", "").strip()
            if alt and src and _is_safe_url(src) and src.lower().startswith(("http://", "https://")):
                self._emit(f"![{alt}]({src})")
            elif alt:
                self._emit(alt)
            return

        if tag == "br":
            if self._cell_buf is not None:
                self._emit(" ")
            else:
                self._emit("\n" + self._bq_prefix())
            return

        if tag == "hr":
            self._ensure_blank_line()
            self._emit("---\n\n")
            return

        if tag in ("h1", "h2", "h3", "h4", "h5", "h6"):
            level = int(tag[1])
            self._ensure_blank_line()
            self._emit(self._bq_prefix() + "#" * level + " ")
            return

        if tag in ("p", "div", "section", "article", "header", "footer"):
            if self._cell_buf is not None:
                if self._cell_buf and not self._cell_buf[-1].endswith(" "):
                    self._cell_buf.append(" ")
            else:
                self._ensure_blank_line()
                if self._blockquote_depth:
                    self._emit(self._bq_prefix())
            return

        if tag in ("strong", "b"):
            self._emit("**")
            return

        if tag in ("em", "i"):
            self._emit("*")
            return

        if tag == "pre":
            self._pre_depth += 1
            self._ensure_blank_line()
            self._emit("```\n")
            return

        if tag == "code":
            self._code_depth += 1
            if self._pre_depth == 0:
                self._emit("`")
            return

        if tag == "blockquote":
            self._blockquote_depth += 1
            self._ensure_blank_line()
            return

        if tag == "ul":
            if not self._list_stack:
                self._ensure_blank_line()
            else:
                self._ensure_newline()
            self._list_stack.append(("ul", 0))
            return

        if tag == "ol":
            if not self._list_stack:
                self._ensure_blank_line()
            else:
                self._ensure_newline()
            start = 1
            try:
                start = int(attrs.get("start", "1"))
            except ValueError:
                start = 1
            self._list_stack.append(("ol", start - 1))
            return

        if tag == "li":
            self._ensure_newline()
            indent = "  " * max(0, len(self._list_stack) - 1)
            if self._list_stack:
                kind, count = self._list_stack[-1]
                if kind == "ol":
                    count += 1
                    self._list_stack[-1] = (kind, count)
                    bullet = f"{count}. "
                else:
                    bullet = "- "
            else:
                bullet = "- "
            self._emit(self._bq_prefix() + indent + bullet)
            return

        if tag == "a":
            href = attrs.get("href", "").strip()
            self._link_stack.append((href, []))
            return

        if tag == "table":
            self._table_stack.append({"rows": [], "current_row": None})
            return

        if tag == "tr" and self._table_stack:
            self._table_stack[-1]["current_row"] = []
            return

        if tag in ("td", "th") and self._table_stack:
            if self._table_stack[-1]["current_row"] is None:
                self._table_stack[-1]["current_row"] = []
            self._cell_buf = []
            return

    def handle_endtag(self, tag: str) -> None:
        tag = tag.lower()
        if tag in self.VOID_TAGS:
            return

        if self._skip_depth > 0:
            self._skip_depth -= 1
            if self._skip_depth == 0 and self._invisible_stack and self._invisible_stack[-1]:
                self._invisible_stack.pop()
            return

        if self._invisible_stack:
            self._invisible_stack.pop()

        # Unclosed <p>/<td>/<li> are common in mail HTML. Pop back to the
        # matching tag so one omitted end tag does not shift every later
        # font-size state.
        for idx in range(len(self._font_stack) - 1, -1, -1):
            if self._font_stack[idx][0] == tag:
                del self._font_stack[idx:]
                break

        if tag in ("h1", "h2", "h3", "h4", "h5", "h6", "p", "div", "section", "article", "header", "footer"):
            if self._cell_buf is not None:
                if self._cell_buf and not self._cell_buf[-1].endswith(" "):
                    self._cell_buf.append(" ")
            else:
                self._ensure_blank_line()
            return

        if tag in ("strong", "b"):
            self._emit("**")
            return

        if tag in ("em", "i"):
            self._emit("*")
            return

        if tag == "code":
            if self._pre_depth == 0 and self._code_depth > 0:
                self._emit("`")
            self._code_depth = max(0, self._code_depth - 1)
            return

        if tag == "pre":
            self._pre_depth = max(0, self._pre_depth - 1)
            self._ensure_newline()
            self._emit("```\n\n")
            return

        if tag == "blockquote":
            self._blockquote_depth = max(0, self._blockquote_depth - 1)
            self._ensure_blank_line()
            return

        if tag in ("ul", "ol"):
            if self._list_stack:
                self._list_stack.pop()
            if not self._list_stack:
                self._ensure_blank_line()
            return

        if tag == "li":
            self._ensure_newline()
            return

        if tag == "a" and self._link_stack:
            href, buf = self._link_stack.pop()
            text = MULTI_SPACE_RE.sub(" ", "".join(buf)).strip()
            if href and _is_safe_url(href):
                if not text:
                    self._emit(href)
                elif text == href or text.rstrip("/") == href.rstrip("/"):
                    self._emit(href)
                else:
                    self._emit(f"[{text}]({href})")
            elif text:
                self._emit(text)
            return

        if tag in ("td", "th") and self._table_stack:
            cell_text = "".join(self._cell_buf or []).strip()
            self._cell_buf = None
            if self._table_stack[-1]["current_row"] is not None:
                self._table_stack[-1]["current_row"].append(cell_text)
            return

        if tag == "tr" and self._table_stack:
            row = self._table_stack[-1]["current_row"]
            self._table_stack[-1]["current_row"] = None
            if row is not None and any(c.strip() for c in row):
                self._table_stack[-1]["rows"].append(row)
            return

        if tag == "table" and self._table_stack:
            table_state = self._table_stack.pop()
            rows = table_state["rows"]
            if rows:
                md_table = render_markdown_table(rows)
                if md_table:
                    self._ensure_blank_line()
                    self._emit(md_table + "\n\n")
            return

    def handle_data(self, data: str) -> None:
        if self._skip_depth > 0:
            return
        if self._font_stack and self._font_stack[-1][1]:
            return
        if self._pre_depth > 0:
            self._emit(data)
            return
        cleaned = MULTI_SPACE_RE.sub(" ", data.replace("\r", " ").replace("\n", " "))
        if not cleaned or cleaned == " ":
            if self._cell_buf is not None:
                if self._cell_buf and not self._cell_buf[-1].endswith(" "):
                    self._cell_buf.append(" ")
                return
            if self._link_stack:
                if self._link_stack[-1][1] and not self._link_stack[-1][1][-1].endswith(" "):
                    self._link_stack[-1][1].append(" ")
                return
            if self._out and not self._out[-1].endswith((" ", "\n")):
                self._out.append(" ")
            return
        if (
            self._blockquote_depth > 0
            and self._cell_buf is None
            and not self._link_stack
            and (not self._out or self._out[-1].endswith("\n"))
        ):
            self._out.append(self._bq_prefix())
        self._emit(cleaned)

    def handle_comment(self, data: str) -> None:
        # Strip all HTML comments.
        return

    def get_markdown(self) -> str:
        raw = "".join(self._out)
        # Clean empty bold/italic wrappers caused by empty tags.
        raw = re.sub(r"\*\*[ \t]*\*\*", "", raw)
        raw = re.sub(r"(?<!\*)\*[ \t]+\*(?!\*)", "", raw)
        return clean_markdown(raw)


def html_to_markdown(html_text: str, honor_hidden_styles: bool = True) -> str:
    """Sanitize HTML and convert it to clean Markdown.

    honor_hidden_styles=False keeps text under display:none, visibility,
    opacity and font-size:0 styles. process_email uses it as a second pass
    when the strict pass returns nothing, so a template that hides its
    wrapper still reaches Signal.
    """
    parser = _HTMLToMarkdownParser(honor_hidden_styles=honor_hidden_styles)
    parser.feed(html_text)
    parser.close()
    return parser.get_markdown()


def _decode_text_bytes(payload: bytes, charset: str | None = None) -> str:
    """Decode bytes with a preferred charset, falling back to utf-8 and latin-1."""
    encodings = [charset] if charset else []
    encodings.extend(["utf-8", "latin-1"])
    for enc in encodings:
        if not enc:
            continue
        try:
            return payload.decode(enc)
        except (LookupError, UnicodeDecodeError):
            continue
    return payload.decode("utf-8", errors="replace")


def _convert_pdf(payload: bytes) -> str | None:
    """Extract text from a PDF using pdftotext. Return None if scanned or failed."""
    try:
        proc = subprocess.run(
            ["pdftotext", "-layout", "-", "-"],
            input=payload,
            capture_output=True,
            timeout=PDF_TIMEOUT_SECONDS,
            check=False,
        )
    except (FileNotFoundError, subprocess.TimeoutExpired, OSError):
        return None

    if proc.returncode != 0:
        return None
    text = clean_markdown(_decode_text_bytes(proc.stdout))
    non_ws = re.sub(r"\s+", "", text)
    if len(non_ws) < PDF_MIN_TEXT_CHARS:
        return None
    return truncate_text(text, MAX_CONVERTED_CHARS)


def _convert_docx(payload: bytes) -> str | None:
    """Extract paragraphs and tables from a .docx archive to Markdown."""
    w_ns = "{http://schemas.openxmlformats.org/wordprocessingml/2006/main}"
    try:
        with zipfile.ZipFile(io.BytesIO(payload)) as zf:
            xml_bytes = zf.read("word/document.xml")
        root = ET.fromstring(xml_bytes)
    except (zipfile.BadZipFile, KeyError, ET.ParseError, OSError):
        return None

    body = root.find(f"{w_ns}body")
    if body is None:
        return None

    blocks: list[str] = []
    for child in body:
        if child.tag == f"{w_ns}p":
            style_el = child.find(f"{w_ns}pPr/{w_ns}pStyle")
            style_val = style_el.attrib.get(f"{w_ns}val", "") if style_el is not None else ""
            texts = [t.text for t in child.iter(f"{w_ns}t") if t.text]
            para = "".join(texts).strip()
            if not para:
                continue
            m = re.match(r"Heading([1-6])", style_val, re.IGNORECASE)
            if m:
                blocks.append("#" * int(m.group(1)) + " " + para)
            else:
                blocks.append(para)
        elif child.tag == f"{w_ns}tbl":
            rows: list[list[str]] = []
            for tr in child.findall(f"{w_ns}tr"):
                row_cells: list[str] = []
                for tc in tr.findall(f"{w_ns}tc"):
                    cell_parts = [t.text for t in tc.iter(f"{w_ns}t") if t.text]
                    row_cells.append("".join(cell_parts).strip())
                rows.append(row_cells)
            md_table = render_markdown_table(rows, max_rows=MAX_TABLE_ROWS)
            if md_table:
                blocks.append(md_table)

    result = clean_markdown("\n\n".join(blocks))
    return truncate_text(result, MAX_CONVERTED_CHARS)


def _convert_odt(payload: bytes) -> str | None:
    """Extract headings, paragraphs, and tables from an .odt archive to Markdown."""
    text_ns = "{urn:oasis:names:tc:opendocument:xmlns:text:1.0}"
    table_ns = "{urn:oasis:names:tc:opendocument:xmlns:table:1.0}"
    office_ns = "{urn:oasis:names:tc:opendocument:xmlns:office:1.0}"
    try:
        with zipfile.ZipFile(io.BytesIO(payload)) as zf:
            xml_bytes = zf.read("content.xml")
        root = ET.fromstring(xml_bytes)
    except (zipfile.BadZipFile, KeyError, ET.ParseError, OSError):
        return None

    body = root.find(f".//{office_ns}text")
    if body is None:
        return None

    blocks: list[str] = []
    for child in body:
        if child.tag == f"{text_ns}h":
            level_raw = child.attrib.get(f"{text_ns}outline-level", "1")
            try:
                level = max(1, min(6, int(level_raw)))
            except ValueError:
                level = 1
            txt = "".join(child.itertext()).strip()
            if txt:
                blocks.append("#" * level + " " + txt)
        elif child.tag == f"{text_ns}p":
            txt = "".join(child.itertext()).strip()
            if txt:
                blocks.append(txt)
        elif child.tag == f"{table_ns}table":
            rows: list[list[str]] = []
            for tr in child.findall(f"{table_ns}table-row"):
                row_cells: list[str] = []
                for tc in tr.findall(f"{table_ns}table-cell"):
                    row_cells.append("".join(tc.itertext()).strip())
                rows.append(row_cells)
            md_table = render_markdown_table(rows, max_rows=MAX_TABLE_ROWS)
            if md_table:
                blocks.append(md_table)

    result = clean_markdown("\n\n".join(blocks))
    return truncate_text(result, MAX_CONVERTED_CHARS)


def _col_letters_to_index(cell_ref: str) -> int | None:
    """Convert an Excel cell reference like 'B3' to a 0-based column index."""
    m = re.match(r"([A-Za-z]+)", cell_ref)
    if not m:
        return None
    idx = 0
    for ch in m.group(1).upper():
        idx = idx * 26 + (ord(ch) - ord("A") + 1)
    return idx - 1


def _convert_xlsx(payload: bytes) -> str | None:
    """Extract sheets from an .xlsx archive into Markdown tables."""
    main_ns = "{http://schemas.openxmlformats.org/spreadsheetml/2006/main}"
    try:
        with zipfile.ZipFile(io.BytesIO(payload)) as zf:
            names = zf.namelist()
            shared_strings: list[str] = []
            if "xl/sharedStrings.xml" in names:
                ss_root = ET.fromstring(zf.read("xl/sharedStrings.xml"))
                for si in ss_root.findall(f"{main_ns}si"):
                    parts = [t.text or "" for t in si.iter(f"{main_ns}t")]
                    shared_strings.append("".join(parts))

            sheet_names = sorted(
                n for n in names if re.match(r"^xl/worksheets/sheet\d+\.xml$", n)
            )
            if not sheet_names:
                return None

            sections: list[str] = []
            for sheet_path in sheet_names:
                sheet_root = ET.fromstring(zf.read(sheet_path))
                rows: list[list[str]] = []
                for row_el in sheet_root.findall(f".//{main_ns}sheetData/{main_ns}row"):
                    row_vals: list[str] = []
                    for cell in row_el.findall(f"{main_ns}c"):
                        col_idx = _col_letters_to_index(cell.attrib.get("r", ""))
                        if col_idx is None:
                            col_idx = len(row_vals)
                        while len(row_vals) <= col_idx:
                            row_vals.append("")
                        cell_type = cell.attrib.get("t", "")
                        if cell_type == "s":
                            v_el = cell.find(f"{main_ns}v")
                            if v_el is not None and v_el.text is not None:
                                try:
                                    row_vals[col_idx] = shared_strings[int(v_el.text)]
                                except (ValueError, IndexError):
                                    row_vals[col_idx] = v_el.text
                        elif cell_type == "inlineStr":
                            parts = [t.text or "" for t in cell.iter(f"{main_ns}t")]
                            row_vals[col_idx] = "".join(parts)
                        elif cell_type == "b":
                            v_el = cell.find(f"{main_ns}v")
                            row_vals[col_idx] = "TRUE" if (v_el is not None and v_el.text == "1") else "FALSE"
                        else:
                            v_el = cell.find(f"{main_ns}v")
                            row_vals[col_idx] = v_el.text if (v_el is not None and v_el.text) else ""
                    if any(v.strip() for v in row_vals):
                        rows.append(row_vals)

                md_table = render_markdown_table(rows, max_rows=MAX_TABLE_ROWS)
                if md_table:
                    label = os.path.splitext(os.path.basename(sheet_path))[0]
                    if len(sheet_names) > 1:
                        sections.append(f"#### {label}\n\n{md_table}")
                    else:
                        sections.append(md_table)
    except (zipfile.BadZipFile, KeyError, ET.ParseError, OSError):
        return None

    result = clean_markdown("\n\n".join(sections))
    return truncate_text(result, MAX_CONVERTED_CHARS)


def _convert_csv(payload: bytes, delimiter: str = ",") -> str:
    """Convert CSV or TSV bytes into a Markdown table (up to MAX_TABLE_ROWS)."""
    text = strip_zero_width(_decode_text_bytes(payload))
    reader = csv.reader(io.StringIO(text), delimiter=delimiter)
    rows: list[list[str]] = []
    for row in reader:
        rows.append(row)
        if len(rows) > MAX_TABLE_ROWS + 1:
            break
    table = render_markdown_table(rows, max_rows=MAX_TABLE_ROWS)
    return truncate_text(table, MAX_CONVERTED_CHARS)


def _convert_json(payload: bytes) -> str:
    """Pretty-print JSON into a fenced Markdown code block."""
    raw_text = strip_zero_width(_decode_text_bytes(payload))
    try:
        parsed = json.loads(raw_text)
        formatted = json.dumps(parsed, indent=2, ensure_ascii=False)
    except json.JSONDecodeError:
        formatted = raw_text.strip()
    body = truncate_text(formatted, MAX_CONVERTED_CHARS - 20, marker="\n[Truncated]")
    return f"```json\n{body}\n```"


def _convert_rtf(payload: bytes) -> str:
    """Strip RTF control words and destination groups to plain text."""
    text = _decode_text_bytes(payload, "latin-1")
    # Remove known metadata groups that do not contain body text.
    # Replace with a space so adjacent control words do not merge with body text.
    text = re.sub(
        r"\{\\\*\\[a-z]+[^\{\}]*\}",
        " ",
        text,
        flags=re.IGNORECASE,
    )
    for group in ("fonttbl", "colortbl", "stylesheet", "info", "pict"):
        text = re.sub(
            r"\{\\" + group + r"[^\{\}]*\}",
            " ",
            text,
            flags=re.IGNORECASE,
        )
    text = re.sub(r"\\par\b\s?", "\n", text)
    text = re.sub(r"\\line\b\s?", "\n", text)
    text = re.sub(r"\\tab\b\s?", "\t", text)
    # Decode hex escapes like \'e9
    text = re.sub(
        r"\\'([0-9a-fA-F]{2})",
        lambda m: bytes.fromhex(m.group(1)).decode("latin-1"),
        text,
    )
    # Strip remaining control words and braces.
    text = re.sub(r"\\[a-zA-Z]+-?\d* ?", "", text)
    text = text.replace("{", "").replace("}", "")
    return truncate_text(clean_markdown(text), MAX_CONVERTED_CHARS)


def _convert_attachment(filename: str, content_type: str, payload: bytes) -> tuple[bool, str]:
    """Try to convert an attachment to inline Markdown.

    Returns ``(converted, markdown_text)``. When ``converted`` is False, the
    caller should keep the raw attachment instead of pruning it.
    """
    ext = os.path.splitext(filename.lower())[1]

    if ext == ".pdf" or content_type == "application/pdf":
        converted = _convert_pdf(payload)
        if converted is None:
            return False, ""
        return True, converted

    if ext == ".docx" or content_type == "application/vnd.openxmlformats-officedocument.wordprocessingml.document":
        converted = _convert_docx(payload)
        if converted is None:
            return False, ""
        return True, converted

    if ext == ".odt" or content_type == "application/vnd.oasis.opendocument.text":
        converted = _convert_odt(payload)
        if converted is None:
            return False, ""
        return True, converted

    if ext == ".xlsx" or content_type == "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet":
        converted = _convert_xlsx(payload)
        if converted is None:
            return False, ""
        return True, converted

    if ext in CSV_EXTS or content_type in ("text/csv", "text/tab-separated-values"):
        delim = "\t" if (ext == ".tsv" or content_type == "text/tab-separated-values") else ","
        return True, _convert_csv(payload, delimiter=delim)

    if ext == ".json" or content_type == "application/json":
        return True, _convert_json(payload)

    if ext in HTML_EXTS or content_type == "text/html":
        md = html_to_markdown(_decode_text_bytes(payload))
        return True, truncate_text(md, MAX_CONVERTED_CHARS)

    if ext == ".rtf" or content_type in ("application/rtf", "text/rtf"):
        return True, _convert_rtf(payload)

    if ext in TEXT_PLAIN_EXTS:
        md = clean_markdown(_decode_text_bytes(payload))
        return True, truncate_text(md, MAX_CONVERTED_CHARS)

    if ext in TEXT_CODE_EXTS:
        lang = TEXT_CODE_EXTS[ext]
        raw_text = clean_markdown(_decode_text_bytes(payload))
        body = truncate_text(raw_text, MAX_CONVERTED_CHARS - 20, marker="\n[Truncated]")
        return True, f"```{lang}\n{body}\n```"

    return False, ""


def _default_filename(content_type: str, index: int) -> str:
    subtype = content_type.split("/", 1)[1] if "/" in content_type else "bin"
    subtype = re.sub(r"[^a-zA-Z0-9._-]+", "", subtype) or "bin"
    return f"attachment-{index}.{subtype}"


def process_email(
    raw_bytes: bytes,
    rcpt_to: list[str] | None = None,
    mail_from: str = "",
) -> dict[str, Any]:
    """Parse raw RFC 5322 email bytes into clean Markdown plus pruned attachments."""
    msg = email.message_from_bytes(raw_bytes, policy=email.policy.default)

    from_hdr = str(msg.get("From", "") or "").strip() or mail_from
    to_hdr = str(msg.get("To", "") or "").strip()
    if not to_hdr and rcpt_to:
        to_hdr = ", ".join(rcpt_to)
    subject = str(msg.get("Subject", "") or "").strip() or "(no subject)"
    date_hdr = str(msg.get("Date", "") or "").strip()
    reply_to = str(msg.get("Reply-To", "") or "").strip()
    message_id = str(msg.get("Message-ID", "") or "").strip()

    html_parts: list[str] = []
    plain_parts: list[str] = []
    attachment_parts: list[Any] = []
    fallback_text_parts: list[tuple[Any, str, str]] = []

    if msg.is_multipart():
        for part in msg.walk():
            if part.is_multipart():
                continue
            ctype = part.get_content_type().lower()
            disp = (part.get_content_disposition() or "").lower()
            filename = part.get_filename()

            # MIME multipart/related roots sometimes have an inline filename.
            # They are message bodies even though get_filename() is populated.
            # Only a named part without an inline disposition is an attachment.
            is_body = (
                ctype in ("text/html", "text/plain")
                and disp != "attachment"
                and (not filename or disp == "inline")
            )
            if is_body:
                payload = part.get_payload(decode=True) or b""
                decoded = _decode_text_bytes(payload, part.get_content_charset())
                if ctype == "text/html":
                    html_parts.append(decoded)
                else:
                    plain_parts.append(decoded)
            else:
                attachment_parts.append(part)
                # Nonstandard transactional MIME often names a root text part
                # without marking it as an attachment. Retain it as a fallback
                # only if no ordinary body is usable.
                if disp != "attachment" and ctype in (
                    "text/html",
                    "text/plain",
                    "text/x-amp-html",
                    "application/xhtml+xml",
                ):
                    payload = part.get_payload(decode=True) or b""
                    fallback_text_parts.append(
                        (part, ctype, _decode_text_bytes(payload, part.get_content_charset()))
                    )
    else:
        ctype = msg.get_content_type().lower()
        payload = msg.get_payload(decode=True) or b""
        decoded = _decode_text_bytes(payload, msg.get_content_charset())
        if ctype == "text/html":
            html_parts.append(decoded)
        elif ctype == "text/plain":
            plain_parts.append(decoded)
        else:
            attachment_parts.append(msg)

    body_md = ""
    body_source = "empty"
    if html_parts:
        joined_html = "\n\n".join(html_parts)
        body_md = html_to_markdown(joined_html)
        if body_md:
            body_source = "html"
        elif not plain_parts:
            body_md = html_to_markdown(joined_html, honor_hidden_styles=False)
            if body_md:
                body_source = "html-lenient"
    if not body_md and plain_parts:
        body_md = clean_markdown("\n\n".join(plain_parts))
        if body_md:
            body_source = "plain"
    if not body_md and fallback_text_parts:
        ordered_candidates = sorted(
            fallback_text_parts,
            key=lambda entry: 0 if entry[1] in ("text/html", "application/xhtml+xml")
            else 1 if entry[1] == "text/plain" else 2,
        )
        for part, ctype, decoded in ordered_candidates:
            candidate = (
                clean_markdown(decoded)
                if ctype == "text/plain"
                else html_to_markdown(decoded) or html_to_markdown(decoded, honor_hidden_styles=False)
            )
            if candidate:
                body_md = candidate
                body_source = "fallback"
                attachment_parts.remove(part)
                break
    if not body_md:
        body_md = "(empty body)"
    body_md = truncate_text(body_md, MAX_BODY_CHARS, marker="\n\n[Body truncated]")

    kept_attachments: list[dict[str, Any]] = []
    converted_pruned: list[str] = []
    converted_sections: list[tuple[str, str]] = []
    pruned_noise: list[str] = []
    skipped_oversized: list[dict[str, Any]] = []

    for idx, part in enumerate(attachment_parts, start=1):
        ctype = part.get_content_type().lower()
        filename = (part.get_filename() or "").strip() or _default_filename(ctype, idx)
        payload = part.get_payload(decode=True) or b""
        size = len(payload)
        cid = (part.get("Content-ID") or "").strip()

        # Prune pure noise: tiny inline CID images and signature/TNEF blobs.
        if (
            filename.lower() in NOISE_FILENAMES
            or ctype in NOISE_CONTENT_TYPES
            or (cid and ctype.startswith("image/") and size < INLINE_NOISE_IMAGE_MAX_BYTES)
        ):
            pruned_noise.append(filename)
            continue

        converted, md_content = _convert_attachment(filename, ctype, payload)
        if converted:
            converted_pruned.append(filename)
            converted_sections.append((filename, md_content or "(empty)"))
            continue

        if size > MAX_KEEP_ATTACHMENT_BYTES:
            skipped_oversized.append({"filename": filename, "size": size})
            continue

        kept_attachments.append(
            {
                "filename": filename,
                "content_type": ctype,
                "size": size,
                "data_b64": base64.b64encode(payload).decode("ascii"),
            }
        )

    header_lines = [
        f"**From:** {from_hdr}",
        f"**To:** {to_hdr}",
        f"**Subject:** {subject}",
    ]
    if date_hdr:
        header_lines.append(f"**Date:** {date_hdr}")
    if reply_to and reply_to != from_hdr:
        header_lines.append(f"**Reply-To:** {reply_to}")

    sections: list[str] = ["\n".join(header_lines), body_md]

    for att_name, att_md in converted_sections:
        sections.append(f"### Attachment (converted & pruned): {att_name}\n\n{att_md}")

    footer_parts: list[str] = []
    if kept_attachments:
        kept_desc = ", ".join(
            f"{a['filename']} ({format_size(a['size'])})" for a in kept_attachments
        )
        footer_parts.append(f"Attachments forwarded: {kept_desc}")
    if pruned_noise:
        footer_parts.append(f"Pruned noise items: {len(pruned_noise)}")
    if skipped_oversized:
        over_desc = ", ".join(
            f"{s['filename']} ({format_size(s['size'])})" for s in skipped_oversized
        )
        footer_parts.append(f"Skipped oversized (>20 MB): {over_desc}")

    if footer_parts:
        sections.append("---\n" + "\n".join(footer_parts))

    final_message = clean_markdown("\n\n".join(sections))

    return {
        "message": final_message,
        "attachments": kept_attachments,
        "converted_pruned": converted_pruned,
        "pruned_noise": pruned_noise,
        "skipped_oversized": skipped_oversized,
        "meta": {
            "from": from_hdr,
            "to": to_hdr,
            "subject": subject,
            "date": date_hdr,
            "reply_to": reply_to,
            "message_id": message_id,
            "mail_from": mail_from,
            "rcpt_to": list(rcpt_to or []),
            "body_source": body_source,
            "html_part_count": len(html_parts),
            "plain_part_count": len(plain_parts),
            "fallback_part_count": len(fallback_text_parts),
        },
    }
