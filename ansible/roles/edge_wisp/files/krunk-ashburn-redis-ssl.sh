#!/usr/bin/env python3
"""Certbot deploy hook: push ashburn.krunk.io SAN cert into holyWisp Redis auto-ssl store."""
import json
import os
import re
import socket
import subprocess
import sys
import urllib.parse
from datetime import datetime, timezone

LINEAGE = os.environ.get("RENEWED_LINEAGE", "")
if LINEAGE != "/etc/letsencrypt/live/ashburn.krunk.io":
    sys.exit(0)

domains = [d.strip().lower() for d in os.environ.get("RENEWED_DOMAINS", "").split() if d.strip()]
if not domains:
    domains = [f"ashburn-{i}.krunk.io" for i in range(1, 10)]

conf_path = "/etc/holywisp/conf.d/redis-ssl.conf"
with open(conf_path, "r", encoding="utf-8") as f:
    conf = f.read()

m_url = re.search(r"url\s+\"([^\"]+)\"", conf)
m_prefix = re.search(r"key_prefix\s+\"([^\"]+)\"", conf)
m_pubsub = re.search(r"pubsub\s+\"([^\"]+)\"", conf)
if not m_url:
    print("ERROR: redis url not found in", conf_path, file=sys.stderr)
    sys.exit(1)

url = urllib.parse.urlparse(m_url.group(1))
host = url.hostname or "127.0.0.1"
port = url.port or 6379
password = url.password or ""
db = (url.path or "/0").lstrip("/") or "0"
key_prefix = m_prefix.group(1) if m_prefix else "auto-ssl:"
pubsub_ch = m_pubsub.group(1) if m_pubsub else "auto-ssl:invalidate"

def read_file(name):
    with open(os.path.join(LINEAGE, name), "r", encoding="utf-8") as f:
        return f.read()

cert_pem = read_file("cert.pem")
fullchain_pem = read_file("fullchain.pem")
privkey_pem = read_file("privkey.pem")

enddate_out = subprocess.check_output(
    ["openssl", "x509", "-in", os.path.join(LINEAGE, "cert.pem"), "-noout", "-enddate"],
    text=True,
).strip()
# Format: notAfter=Mar 24 01:05:01 2027 GMT
dt_str = enddate_out.split("=", 1)[1]
expiry = int(datetime.strptime(dt_str, "%b %d %H:%M:%S %Y %Z").replace(tzinfo=timezone.utc).timestamp())

payload = json.dumps({
    "cert_pem": cert_pem,
    "expiry": expiry,
    "fullchain_pem": fullchain_pem,
    "privkey_pem": privkey_pem,
})

ss = socket.create_connection((host, port), timeout=10)
def cmd(*args):
    out = f"*{len(args)}\r\n".encode()
    for a in args:
        b = a.encode("utf-8")
        out += f"${len(b)}\r\n".encode() + b + b"\r\n"
    ss.sendall(out)

def readline():
    buf = b""
    while not buf.endswith(b"\r\n"):
        c = ss.recv(1)
        if not c:
            break
        buf += c
    return buf[:-2]

def readresp():
    line = readline()
    t, r = line[:1], line[1:]
    if t in (b"+", b"-", b":"):
        return (t, r)
    if t == b"$":
        n = int(r)
        if n < 0:
            return None
        data = b""
        while len(data) < n + 2:
            data += ss.recv(n + 2 - len(data))
        return data[:-2]
    if t == b"*":
        return [readresp() for _ in range(int(r))]
    return line

if password:
    cmd("AUTH", password)
    resp = readresp()
    if resp[0] != b"+":
        raise RuntimeError(f"Redis AUTH failed: {resp}")
cmd("SELECT", db)
resp = readresp()
if resp[0] != b"+":
    raise RuntimeError(f"Redis SELECT failed: {resp}")

for d in domains:
    key = f"{key_prefix}{d}:latest"
    cmd("SET", key, payload)
    r1 = readresp()
    cmd("PUBLISH", pubsub_ch, d)
    r2 = readresp()
    print(f"updated {key}: SET={r1[1].decode()} PUBLISH={r2[1].decode()} subscribers")

ss.close()
