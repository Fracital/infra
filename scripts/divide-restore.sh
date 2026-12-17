#!/usr/bin/env bash
# Portable helper to list, browse, mount, verify, or restore divide's
# encrypted restic backups from Google Drive via rclone.
# Works on divide directly or from any machine with restic, rclone,
# a configured rclone.conf, and the restic password file.
set -euo pipefail

export RESTIC_REPOSITORY="${RESTIC_REPOSITORY:-rclone:gdrive:divide-backups}"
export RESTIC_PASSWORD_FILE="${RESTIC_PASSWORD_FILE:-/root/.config/divide-backup/restic-password}"
export RCLONE_CONFIG="${RCLONE_CONFIG:-/root/.config/rclone/rclone.conf}"
export RCLONE_DRIVE_CHUNK_SIZE="${RCLONE_DRIVE_CHUNK_SIZE:-64M}"

usage() {
	cat <<'EOF'
Usage: divide-restore.sh <command> [args...]

Commands:
  snapshots [restic-args...]              List available snapshots
  ls [snap] [path...]                     List files in a snapshot (default: latest)
  pull [snap] [dest] [--include path...]  Restore a snapshot or subset into dest
  mount [dir]                             FUSE-mount the backup repository (default: /mnt/divide-backups)
  check [restic-args...]                  Verify repository integrity
  help                                    Show this message

Environment overrides (for restoring from another machine):
  RESTIC_REPOSITORY       Default: rclone:gdrive:divide-backups
  RESTIC_PASSWORD_FILE    Default: /root/.config/divide-backup/restic-password
  RCLONE_CONFIG           Default: /root/.config/rclone/rclone.conf
  RCLONE_DRIVE_CHUNK_SIZE Default: 64M
EOF
}

cmd="${1:-help}"
if [ "$#" -gt 0 ]; then
	shift
fi

case "$cmd" in
	snapshots)
		exec restic snapshots "$@"
		;;
	ls)
		snap="${1:-latest}"
		if [ "$#" -gt 0 ]; then
			shift
		fi
		exec restic ls "$snap" "$@"
		;;
	pull)
		snap="${1:-latest}"
		dest="${2:-/tmp/divide-restore-$(date +%s)}"
		if [ "$#" -ge 2 ]; then
			shift 2
		elif [ "$#" -eq 1 ]; then
			shift 1
		fi
		mkdir -p "$dest"
		exec restic restore "$snap" --target "$dest" "$@"
		;;
	mount)
		mnt="${1:-/mnt/divide-backups}"
		if [ "$#" -gt 0 ]; then
			shift
		fi
		mkdir -p "$mnt"
		exec restic mount "$mnt" "$@"
		;;
	check)
		exec restic check "$@"
		;;
	help | -h | --help)
		usage
		;;
	*)
		usage >&2
		exit 1
		;;
esac
