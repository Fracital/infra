#!/usr/bin/env bash
# Pre-deploy CI gate for unified holyWisp edge configs (96e3569+).
# Renders every edge host's /etc/holywisp/ config tree from Ansible templates
# with placeholder credentials and validates each with `holywisp -T` and
# `holywisp -t --nginx-config`.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DEFAULTS_FILE="$REPO_ROOT/ansible/roles/edge_wisp/defaults/main.yml"
TEMPLATES_DIR="$REPO_ROOT/ansible/roles/edge_wisp/templates/etc-holywisp"

HOLYWISP_REF="${HOLYWISP_REF:-$(awk '/^holywisp_ref:/ {print $2; exit}' "$DEFAULTS_FILE")}"
HOLYWISP_REPO="${HOLYWISP_REPO:-https://github.com/Fracital/holyWisp.git}"
CACHE_DIR="${HOLYWISP_CACHE_DIR:-$HOME/.cache/abulxt/holywisp-ci}"
HOLYWISP_BIN="${HOLYWISP_BIN:-$CACHE_DIR/holywisp-${HOLYWISP_REF:0:12}}"

if [ -z "$HOLYWISP_REF" ]; then
  echo "check-holywisp-configs: could not read holywisp_ref from $DEFAULTS_FILE" >&2
  exit 1
fi

if [ ! -x "$HOLYWISP_BIN" ]; then
  mkdir -p "$CACHE_DIR"
  SRC_DIR="${HOLYWISP_SRC_DIR:-$CACHE_DIR/src}"
  if [ ! -d "$SRC_DIR/.git" ]; then
    git clone --quiet "$HOLYWISP_REPO" "$SRC_DIR"
  fi
  git -C "$SRC_DIR" fetch --quiet origin
  git -C "$SRC_DIR" checkout --quiet --force "$HOLYWISP_REF"
  BUILD_TMP="$(mktemp -d)"
  trap 'rm -rf "$BUILD_TMP"' EXIT
  cmake -S "$SRC_DIR" -B "$BUILD_TMP" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_FLAGS="-include sys/types.h" \
    -DHW_BUILD_TESTS=OFF -DHW_TRANSPARENT_CURL=ON >&2
  cmake --build "$BUILD_TMP" --target holywisp-bin >&2
  cp "$BUILD_TMP/holywisp" "$HOLYWISP_BIN.tmp"
  chmod 0755 "$HOLYWISP_BIN.tmp"
  mv "$HOLYWISP_BIN.tmp" "$HOLYWISP_BIN"
fi

STAGE_DIR="$(mktemp -d)"
cleanup() {
  rm -rf "$STAGE_DIR"
}
trap cleanup EXIT

python3 - "$TEMPLATES_DIR" "$STAGE_DIR" <<'PY'
import os
import sys
from pathlib import Path
from jinja2 import Environment, FileSystemLoader

templates_dir = Path(sys.argv[1])
stage_dir = Path(sys.argv[2])
env = Environment(loader=FileSystemLoader(str(templates_dir)), keep_trailing_newline=True)

hosts = [
    {
        "name": "edge",
        "edge_redis_host": "172.16.5.65",
        "edge_redis_port": 6380,
        "fracital_origin_ip": "172.16.5.62",
        "abulxt_origin_ip": "172.16.5.3",
        "abulxt_origin_internal_port": 9080,
        "krunkio_origin_ip": "172.16.5.47",
    }
]

sites = [
    "krunk.io.conf",
    "fracital.conf",
    "holyunblocker.conf",
    "wisp.baby.conf",
    "abstract.conf",
    "splash.conf",
    "achroma.conf",
    "flyinggorilla.conf",
    "pages.eli.gift.conf",
    "vibeos.conf",
    "edge-services.conf",
]

for host in hosts:
    root = stage_dir / host["name"]
    for sub in ("conf.d", "snippets", "sites-available", "sites-enabled"):
        (root / sub).mkdir(parents=True, exist_ok=True)
    ctx = {
        **host,
        "holywisp_conf_dir": "/etc/holywisp",
        "holywisp_conf_dir_effective": str(root),
        "holywisp_cache_dir": "/var/cache/holywisp",
        "holywisp_redis_ssl_db": 0,
        "holywisp_redis_ssl_key_prefix": "auto-ssl:",
        "holywisp_redis_ssl_pubsub": "auto-ssl:invalidate",
        "holywisp_redis_ssl_password_effective": "ci-placeholder",
    }
    renders = [
        ("holywisp.conf.j2", root / "holywisp.conf"),
        ("conf.d/redis-ssl.conf.j2", root / "conf.d/redis-ssl.conf"),
        ("conf.d/security.conf.j2", root / "conf.d/security.conf"),
        ("conf.d/upstreams.conf.j2", root / "conf.d/upstreams.conf"),
        ("snippets/coop-coep.conf.j2", root / "snippets/coop-coep.conf"),
        ("snippets/safari-headers.conf.j2", root / "snippets/safari-headers.conf"),
        ("snippets/wisp-defaults.conf.j2", root / "snippets/wisp-defaults.conf"),
    ]
    for site in sites:
        renders.append((f"sites-available/{site}.j2", root / "sites-available" / site))
    for tmpl_name, dest in renders:
        dest.write_text(env.get_template(tmpl_name).render(**ctx))
    for site in sites:
        os.symlink(root / "sites-available" / site, root / "sites-enabled" / site)
PY

for host_dir in "$STAGE_DIR"/*; do
  host_name="$(basename "$host_dir")"
  cfg="$host_dir/holywisp.conf"
  echo "Checking rendered holyWisp config for $host_name..."
  dump="$("$HOLYWISP_BIN" -T "$cfg")"
  "$HOLYWISP_BIN" -t --nginx-config "$cfg"
  echo "$dump" | grep -q 'key_prefix "auto-ssl:"'
  echo "$dump" | grep -q ':6380/0'
  # shellcheck disable=SC2016
  grep -qF '${KN_EDGE_NAME}' "$host_dir/sites-available/krunk.io.conf"
  # shellcheck disable=SC2016
  grep -qF '${KN_EDGE_TOKEN}' "$host_dir/sites-available/krunk.io.conf"
  grep -qF 'krunk_raw_udp /knet/ 172.16.5.10:21015-21199;' "$host_dir/sites-available/krunk.io.conf"
  if grep -qE 'location /(rtc|native)\b' "$host_dir/sites-available/krunk.io.conf"; then
    echo "  $host_name: legacy /rtc or /native route found in krunk.io.conf" >&2
    exit 1
  fi
  echo "  $host_name: holywisp -T and holywisp -t passed"
done
