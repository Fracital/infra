#!/usr/bin/env bash
# divide: incremental AES-256 encrypted backup of host and guest state to
# Google Drive via restic + rclone. Also publishes sanitized backup status
# JSON to /var/backups/divide-backup-status.json and edge:/var/lib/holywisp/backup-status.json.
set -euo pipefail
umask 077

export HOME="/root"
export XDG_CACHE_HOME="/var/cache/restic"
export RESTIC_REPOSITORY="rclone:gdrive:divide-backups"
export RESTIC_PASSWORD_FILE="/root/.config/divide-backup/restic-password"
export RCLONE_CONFIG="/root/.config/rclone/rclone.conf"
export RCLONE_DRIVE_CHUNK_SIZE="64M"
STAGE="/var/backups/divide-stage"
LEDGER="/var/backups/divide-backup-cts.jsonl"
STATUS_JSON="/var/backups/divide-backup-status.json"
STARTED_AT="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
START_EPOCH="$(date -u +%s)"

install -d -m 0700 "$XDG_CACHE_HOME" /var/backups
: > "$LEDGER"

if [ ! -s "$RCLONE_CONFIG" ]; then
	echo "ERROR: $RCLONE_CONFIG not configured yet. Link Google Drive first." >&2
	exit 1
fi

record_ct_status() {
	local vmid="$1" name="$2" status="$3" bytes="$4" duration="$5" err="$6"
	python3 - "$LEDGER" "$vmid" "$name" "$status" "$bytes" "$duration" "$err" <<'PY'
import json, sys
ledger, vmid, name, status, b, dur, err = sys.argv[1:]
row = {
    "vmid": int(vmid),
    "name": name,
    "status": status,
    "stagedBytes": int(b),
    "durationSec": round(float(dur), 2),
    "error": err or None,
}
with open(ledger, "a", encoding="utf-8") as f:
    f.write(json.dumps(row) + "\n")
PY
}

# 1. Refresh CT 219 (terp.db) Postgres, MariaDB, and Redis dumps first.
TERPDB_STATUS="ok"
TERPDB_ERR=""
if ! /usr/local/sbin/terpdb-pull.sh; then
	TERPDB_STATUS="error"
	TERPDB_ERR="terpdb-pull.sh failed"
	echo "divide-backup: WARNING: terpdb-pull.sh failed" >&2
fi

# 2. Stage critical configs, secrets, app data, scripts, and logs from every
# running guest CT while excluding regenerable caches and bulky build/media dirs.
rm -rf "$STAGE"
install -d -m 0700 "$STAGE"/{edge,amph,db,ci,snootbox,splash,achroma,devbox}

# stage_ct <vmid> <name> [extra-exclude ...] -- <path-or-glob ...>
stage_ct() {
	local vmid="$1"
	local name="$2"
	shift 2

	local excludes=(
		"node_modules"
		"target"
		".cache"
		"Cache"
		"Code Cache"
		"GPUCache"
		"Dawn*"
		"Partitions"
		"updates"
		"journal"
		"*.vds"
		"*.ram"
		"*.iso"
		"*.img"
		"*.qcow2"
	)

	while [ "$#" -gt 0 ] && [ "$1" != "--" ]; do
		excludes+=("$1")
		shift
	done
	if [ "${1:-}" = "--" ]; then
		shift
	fi

	local t0
	t0="$(date +%s.%N)"

	if ! pct status "$vmid" 2>/dev/null | grep -q "status: running"; then
		local dur
		dur="$(python3 -c "import time,sys; print(max(0, time.time()-float(sys.argv[1])))" "$t0" 2>/dev/null || echo 0)"
		echo "divide-backup: skipping CT $vmid ($name): not running" >&2
		record_ct_status "$vmid" "$name" "skipped" 0 "$dur" "container not running"
		return 0
	fi

	local tar_args=()
	local ex
	for ex in "${excludes[@]}"; do
		tar_args+=(--exclude="$ex")
	done

	install -d -m 0700 "$STAGE/$name"
	local err_file
	err_file="$(mktemp)"
	local ok=1
	# shellcheck disable=SC2016
	if ! pct exec "$vmid" -- bash -c '
		shopt -s nullglob dotglob
		excludes=()
		while [ "$#" -gt 0 ] && [ "$1" != "--" ]; do
			excludes+=("$1")
			shift
		done
		shift || true
		existing=()
		for pat in "$@"; do
			# shellcheck disable=SC2206
			matches=($pat)
			if [ "${#matches[@]}" -gt 0 ]; then
				for m in "${matches[@]}"; do
					[ -e "$m" ] && existing+=("$m")
				done
			elif [ -e "$pat" ]; then
				existing+=("$pat")
			fi
		done
		if [ "${#existing[@]}" -gt 0 ]; then
			tar -cf - --ignore-failed-read "${excludes[@]}" "${existing[@]}" 2>/dev/null
		fi
	' _ "${tar_args[@]}" -- "$@" 2>"$err_file" | tar -xf - -C "$STAGE/$name" 2>>"$err_file"; then
		ok=0
	fi

	local bytes=0
	if [ -d "$STAGE/$name" ]; then
		bytes="$(du -sb "$STAGE/$name" | awk '{print $1}')"
	fi
	local dur
	dur="$(python3 -c "import time,sys; print(max(0, time.time()-float(sys.argv[1])))" "$t0" 2>/dev/null || echo 0)"
	local err_msg=""
	if [ "$ok" -eq 0 ]; then
		err_msg="$(tr '\n' ' ' < "$err_file" | head -c 240)"
		echo "divide-backup: WARNING: stage_ct $vmid ($name) error: $err_msg" >&2
		record_ct_status "$vmid" "$name" "warning" "$bytes" "$dur" "$err_msg"
	else
		record_ct_status "$vmid" "$name" "ok" "$bytes" "$dur" ""
	fi
	rm -f "$err_file"
}

# CT 201 (edge): holyWisp, Vaultwarden, cloudflared, certs, KrunkNative/kewl/poppytroppy/edge-mail state, logs
stage_ct 201 edge -- \
	/etc/holywisp \
	/etc/abulxt \
	/etc/cloudflared \
	/etc/letsencrypt \
	/etc/nftables.conf \
	/etc/nftables.d \
	/etc/systemd/network \
	/etc/systemd/system \
	/usr/local/sbin \
	/var/lib/vaultwarden \
	/var/lib/holywisp \
	/opt/kewl-bundles \
	/opt/edge-mail \
	/opt/poppytroppy \
	/opt/krunkbox \
	/opt/krunknative-brain \
	/opt/krunknative-svc \
	/root/.ssh \
	/var/log/letsencrypt \
	/var/log/holywisp \
	/var/log/krunknative

# CT 213 (amph): OpenResty real conf dir (/etc/openresty is a symlink), fail2ban,
# abulxt/abstract/holt/mailcow configs & state (excluding 19G deezer media cache), deploy gates, logs
stage_ct 213 amph "opt/abstract/data/deezer" "*/opt/abstract/data/deezer" -- \
	/usr/local/openresty/nginx/conf \
	/etc/fail2ban \
	/etc/systemd/system \
	/usr/local/sbin \
	/opt/abulxt-main-site/config.js \
	"/opt/abulxt-main-site/.env*" \
	"/opt/abulxt-music/.env*" \
	/opt/abstract/data \
	"/opt/abstract/.env*" \
	/opt/holt-lab-data \
	"/opt/holt/.env*" \
	"/opt/holt/config.js*" \
	/opt/mailcow-dockerized/mailcow.conf \
	/opt/mailcow-dockerized/.env \
	/opt/mailcow-dockerized/data/conf \
	/opt/mailcow-dockerized/data/dkim \
	/root/.ssh \
	/root/.terp-db-redis-password \
	/root/.claude.json \
	/home/deploy/.ssh \
	/var/log/fail2ban.log \
	/var/log/abstract-dashboard-deploy-check.log \
	/usr/local/openresty/nginx/logs/error.log

# CT 219 (db): database configs and logs (logical dumps come from terpdb-pull.sh)
stage_ct 219 db -- \
	/etc/postgresql \
	/etc/redis \
	/etc/mysql \
	/etc/systemd/system \
	/root/.ssh \
	/var/log/postgresql \
	/var/log/redis \
	/var/log/mysql

# CT 208 (ci): runner units, helper scripts, Docker config, SSH keys, logs
stage_ct 208 ci -- \
	/etc/systemd/system \
	/etc/hosts \
	/etc/docker \
	/usr/local/sbin \
	/root/.ssh \
	/root/job-hook.sh \
	/root/provision.sh \
	/root/setup-runners.sh \
	/var/log

# CT 222 (snootbox): system config, SSH/GPG/user configs, scripts, logs (excludes 14G dev caches/opt)
stage_ct 222 snootbox -- \
	/etc \
	/srv \
	/root/.ssh \
	/usr/local/bin \
	/usr/local/sbin \
	/home/dev/.ssh \
	/home/dev/.gnupg \
	/home/dev/.config \
	/home/dev/bin \
	/home/dev/.xsession \
	/home/dev/.xsessionrc \
	/home/dev/.bashrc \
	/home/dev/.profile \
	/home/dev/Desktop \
	/var/log

# CT 223 (splash): system config, SSH, splash v3 .env and SQLite/JSON state (excludes 22G data/cache), logs
stage_ct 223 splash "root/v3/data/cache" "*/root/v3/data/cache" -- \
	/etc \
	/srv \
	/home \
	/root/.ssh \
	/root/.claude.json \
	/root/.config \
	/root/v3/.env \
	/root/v3/data \
	/var/log

# CT 224 (achroma): system config, SSH, achroma and sweep configs/state (excludes caches/target/node_modules), logs
stage_ct 224 achroma -- \
	/etc \
	/srv \
	/home \
	/opt/achroma \
	/opt/sweep \
	/root/.ssh \
	/root/.config \
	/var/log

# CT 218 (devbox): SSH/GPG/vault/gh/cloudflared creds, Signal (signal-cli), lilxan state,
# edge-mail bridge, chat-on-steroids, custom scripts, infra private/secret vars, loose docs, logs
stage_ct 218 devbox \
	"home/dev/.local/bin/ipsw" \
	"home/dev/.local/bin/vibebox" \
	"home/dev/.local/bin/wasm-opt" \
	"home/dev/.local/bin/yt-dlp" -- \
	/root/.ssh \
	/root/.local/share/signal-cli \
	/etc/edge-mail \
	/opt/edge-mail \
	/var/lib/lilxan \
	/etc/systemd/system \
	/usr/local/sbin \
	/home/dev/.ssh \
	/home/dev/.gnupg \
	/home/dev/.abulxt-vault-pass \
	/home/dev/.cloudflared \
	/home/dev/.kewl \
	/home/dev/.etr \
	/home/dev/.npmrc \
	/home/dev/.gitconfig \
	/home/dev/.claude.json \
	/home/dev/.gemini/config \
	/home/dev/.config/gh \
	/home/dev/.config/rclone \
	/home/dev/.config/systemd/user \
	/home/dev/.config/chat-on-steroids \
	/home/dev/.local/state \
	/home/dev/.local/bin \
	/home/dev/bin \
	/home/dev/src/infra/ansible/inventory/group_vars/all \
	/home/dev/README-DEVBOX.md \
	/home/dev/COS-MIGRATION.md \
	/home/dev/REPO-MIGRATION.md \
	/var/log

# Also capture all untracked .env* files across /home/dev/src on devbox (maxdepth 3).
# shellcheck disable=SC2016
pct exec 218 -- bash -c '
	mapfile -t env_files < <(find /home/dev/src -maxdepth 3 -name ".env*" -not -path "*/node_modules/*" -not -path "*/.git/*" 2>/dev/null | sort)
	if [ "${#env_files[@]}" -gt 0 ]; then
		tar -cf - --ignore-failed-read "${env_files[@]}" 2>/dev/null
	fi
' | tar -xf - -C "$STAGE/devbox" || true

# 3. Initialize restic repo on Google Drive on first run.
if ! restic snapshots >/dev/null 2>&1; then
	restic init
fi

# 4. Incremental deduplicated encrypted backup of divide host + DB dumps + staged guests.
HOST_PATHS=(
	/etc/pve
	/etc/network
	/etc/nftables.conf
	/etc/sysctl.d
	/etc/modules-load.d
	/etc/fail2ban
	/etc/cron.d
	/etc/hosts
	/etc/systemd/system
	/usr/local/sbin
	/root/.ssh
	/root/.config/rclone
	/root/tidy-20261122
	/root/devbox-cutover
	/var/log/pve-firewall.log
	/var/log/fail2ban.log
	/var/backups/terp-db
	"$STAGE"
)

EXISTING_HOST_PATHS=()
for hp in "${HOST_PATHS[@]}"; do
	if [ -e "$hp" ]; then
		EXISTING_HOST_PATHS+=("$hp")
	fi
done

BACKUP_OUT="$(mktemp)"
restic backup \
	--tag divide-infra \
	--exclude-caches \
	--json \
	"${EXISTING_HOST_PATHS[@]}" | tee "$BACKUP_OUT"

# 5. Retention policy: 14 daily, 8 weekly, 6 monthly.
restic forget --keep-daily 14 --keep-weekly 8 --keep-monthly 6 --prune

SNAP_COUNT="$(restic snapshots --json 2>/dev/null | python3 -c 'import json,sys; d=json.load(sys.stdin); print(len(d) if isinstance(d,list) else 0)' 2>/dev/null || echo 0)"
FINISHED_AT="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
END_EPOCH="$(date -u +%s)"
DURATION_SEC="$((END_EPOCH - START_EPOCH))"
TERPDB_BYTES="$(du -sb /var/backups/terp-db 2>/dev/null | awk '{print $1}' || echo 0)"

python3 - "$STATUS_JSON" "$LEDGER" "$BACKUP_OUT" "$STARTED_AT" "$FINISHED_AT" "$DURATION_SEC" "$TERPDB_STATUS" "$TERPDB_ERR" "$TERPDB_BYTES" "$SNAP_COUNT" <<'PY'
import json, os, sys
out_path, ledger_path, backup_out, started, finished, dur_sec, db_status, db_err, db_bytes, snap_count = sys.argv[1:]

cts = {}
ct_list = []
with open(ledger_path, "r", encoding="utf-8") as f:
    for line in f:
        line = line.strip()
        if not line:
            continue
        row = json.loads(line)
        ct_list.append(row)
        cts[str(row["vmid"])] = row

summary = {}
with open(backup_out, "r", encoding="utf-8") as f:
    for line in f:
        line = line.strip()
        if not line:
            continue
        try:
            obj = json.loads(line)
        except Exception:
            continue
        if obj.get("message_type") == "summary":
            summary = obj

overall_ok = (db_status == "ok") and all(r["status"] == "ok" for r in ct_list)
payload = {
    "schemaVersion": 1,
    "host": "divide",
    "repository": "gdrive:divide-backups (restic AES-256)",
    "status": "ok" if overall_ok else "warning",
    "startedAt": started,
    "finishedAt": finished,
    "durationSec": int(dur_sec),
    "snapshotId": summary.get("snapshot_id"),
    "snapshotCount": int(snap_count),
    "filesNew": summary.get("files_new"),
    "filesChanged": summary.get("files_changed"),
    "filesUnmodified": summary.get("files_unmodified"),
    "dataAddedBytes": summary.get("data_added"),
    "dataAddedPackedBytes": summary.get("data_added_packed"),
    "totalBytesProcessed": summary.get("total_bytes_processed"),
    "terpdb": {
        "status": db_status,
        "bytes": int(db_bytes),
        "error": db_err or None,
    },
    "containers": cts,
    "containerList": ct_list,
    "nextRunHint": "nightly 03:45 UTC (divide-backup.timer)",
}

tmp = out_path + ".tmp"
fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
try:
    os.write(fd, (json.dumps(payload, indent=2) + "\n").encode("utf-8"))
finally:
    os.close(fd)
os.replace(tmp, out_path)
PY
rm -f "$BACKUP_OUT"

# Push sanitized backup status to edge (CT 201) for holywisp list / hw_list.
if pct status 201 2>/dev/null | grep -q "status: running"; then
	pct exec 201 -- install -d -m 0755 /var/lib/holywisp
	pct push 201 "$STATUS_JSON" /var/lib/holywisp/backup-status.json.tmp --perms 0644
	pct exec 201 -- mv -f /var/lib/holywisp/backup-status.json.tmp /var/lib/holywisp/backup-status.json
fi

rm -rf "$STAGE"
echo "divide-backup: completed OK at $FINISHED_AT"
