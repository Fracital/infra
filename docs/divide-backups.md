# divide backups

`divide` (`91.199.82.174`) runs an incremental, deduplicated, AES-256 encrypted backup to Google Drive (`rclone:gdrive:divide-backups`) via `restic` and `rclone`. The script lives on the host at `/usr/local/sbin/divide-backup.sh` and runs nightly via `divide-backup.timer` (`divide-backup.service`). Retention keeps 14 daily, 8 weekly, and 6 monthly snapshots (`restic forget --keep-daily 14 --keep-weekly 8 --keep-monthly 6 --prune`).

This document describes what the backup covers (updated 2026-12-17), how to pair `rclone` with your own Google Cloud OAuth app, and how to inspect or restore snapshots on `divide` or on a replacement machine.

## What is backed up (and what `Fracital/infra` alone does not cover)

`Fracital/infra` is a public repository: it holds Ansible roles, templates, and host notes, and excludes secrets, private variables, databases, certificates, runtime state, non-Fracital apps, and logs. `divide-backup.sh` refreshes the `terp.db` logical dumps via `/usr/local/sbin/terpdb-pull.sh`, stages live files from every running LXC container into `/var/backups/divide-stage`, and backs up both the host and the staged guest trees into `restic`.

| Host / guest            | Live state, configs, scripts, and logs backed up by `divide-backup.sh`                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     | What `Fracital/infra` alone does not cover                                                                                                                                                                                                                                                                                                       |
| ----------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `divide` (Proxmox host) | `/etc/pve` (all guest configs, `firewall/*.fw`, `datacenter.cfg`, `priv/authorized_keys`), `/etc/network`, `/etc/nftables.conf`, `/etc/sysctl.d`, `/etc/modules-load.d`, `/etc/fail2ban`, `/etc/cron.d`, `/etc/hosts`, `/etc/systemd/system`, `/usr/local/sbin`, `/root/.ssh`, `/root/.config/rclone`, `/root/tidy-20261122`, `/root/devbox-cutover`, `/var/log/pve-firewall.log`, `/var/log/fail2ban.log`, `/var/backups/terp-db`                                                                                                                                                                                         | Live hand-edited Proxmox configs, host SSH keys (`id_rsa`, `terpdb-pull_ed25519`), `rclone.conf`, host firewall and fail2ban logs, nightly `terp.db` dumps                                                                                                                                                                                       |
| `edge` (CT 201)         | `/etc/holywisp`, `/etc/abulxt` (including `warp/` and `webtransport/`), `/etc/cloudflared`, `/etc/letsencrypt`, `/etc/nftables.conf`, `/etc/nftables.d`, `/etc/systemd/system`, `/usr/local/sbin`, `/var/lib/vaultwarden`, `/opt/kewl-bundles`, `/opt/edge-mail`, `/opt/poppytroppy`, `/opt/krunkbox`, `/opt/krunknative-brain`, `/opt/krunknative-svc`, `/root/.ssh`, `/var/log/{letsencrypt,holywisp,krunknative}`                                                                                                                                                                                                       | Vaultwarden SQLite database, RSA keys, and attachments; live Let's Encrypt certs and DNS hooks; Cloudflare tunnel credentials; `kewl`, `edge-mail`, `poppytroppy`, and KrunkNative runtime configs and secrets; edge logs                                                                                                                        |
| `amph` (CT 213)         | `/usr/local/openresty/nginx/conf` (the real directory behind `/etc/openresty`), `/etc/fail2ban`, `/etc/systemd/system`, `/usr/local/sbin`, `/opt/abulxt-main-site/{config.js,.env*}`, `/opt/abulxt-music/.env*`, `/opt/abstract/data` (excluding `deezer`), `/opt/abstract/.env*`, `/opt/holt-lab-data`, `/opt/holt/{.env*,config.js*}`, `/opt/mailcow-dockerized/{mailcow.conf,.env,data/conf,data/dkim}`, `/root/.ssh`, `/root/.terp-db-redis-password`, `/root/.claude.json`, `/home/deploy/.ssh`, `/var/log/fail2ban.log`, `/var/log/abstract-dashboard-deploy-check.log`, `/usr/local/openresty/nginx/logs/error.log` | `abstract` SQLite chat database and usage state; `holt-lab-data/state.json`; `abulxt`, `abstract`, `holt`, and Mailcow `.env` and DKIM files; custom deploy-gate scripts; OpenResty error log and fail2ban log                                                                                                                                   |
| `db` (CT 219)           | Nightly Postgres (`pg_dumpall`), MariaDB (`mysqldump --all-databases`), and Redis RDB dumps via `/usr/local/sbin/terpdb-pull.sh` into `/var/backups/terp-db`; plus `/etc/postgresql`, `/etc/redis`, `/etc/mysql`, `/etc/systemd/system`, `/root/.ssh`, `/var/log/{postgresql,redis,mysql}`                                                                                                                                                                                                                                                                                                                                 | All production SQL and Redis data, database roles and TLS certs, multi-instance Redis configs, and database logs                                                                                                                                                                                                                                 |
| `devbox` (CT 218)       | `/root/.ssh`, `/root/.local/share/signal-cli`, `/etc/edge-mail`, `/opt/edge-mail`, `/var/lib/lilxan`, `/etc/systemd/system`, `/usr/local/sbin`, `/home/dev/{.ssh,.gnupg,.abulxt-vault-pass,.cloudflared,.kewl,.etr,.npmrc,.gitconfig,.claude.json,.gemini/config,.config/gh,.config/rclone,.config/systemd/user,.config/chat-on-steroids,.local/state,.local/bin,bin}`, `/home/dev/src/infra/ansible/inventory/group_vars/all`, all `/home/dev/src/*/.env*` (up to depth 3), `/home/dev/{README-DEVBOX.md,COS-MIGRATION.md,REPO-MIGRATION.md}`, `/var/log`                                                                 | Gitignored Ansible vault and private vars files, `~/.abulxt-vault-pass`, Signal (`signal-cli`) cryptographic identity and message store, `lilxan` inbox state, `edge-mail` bridge config, `chat-on-steroids` config/sessions/plugins, untracked repo `.env` files, SSH/GPG/gh/cloudflared credentials, custom scripts, and loose migration notes |
| `wg` (CT 200)           | `/etc/wireguard`, `/etc/nftables.conf`, `/etc/network`, `/etc/systemd/system`, `/root/.ssh`, `/root/terp-temp-relay*`, `/var/log`                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          | WireGuard server and peer private keys, `wg0.conf`, `wg0-nat.nft`, custom Mullvad transit routes, and logs                                                                                                                                                                                                                                       |
| `ci` (CT 208)           | `/etc/systemd/system`, `/etc/hosts`, `/etc/docker`, `/usr/local/sbin`, `/root/.ssh`, `/root/{job-hook.sh,provision.sh,setup-runners.sh}`, `/var/log`                                                                                                                                                                                                                                                                                                                                                                                                                                                                       | Runner systemd units, provisioning and job-hook scripts, `chrome-match.sh`, Docker daemon config, and logs                                                                                                                                                                                                                                       |
| `snootbox` (CT 222)     | `/etc`, `/srv`, `/root/.ssh`, `/usr/local/bin`, `/usr/local/sbin`, `/home/dev/{.ssh,.gnupg,.config,bin,.xsession,.xsessionrc,.bashrc,.profile,Desktop}`, `/var/log`                                                                                                                                                                                                                                                                                                                                                                                                                                                        | Secondary devbox system config, VNC unit, SSH/GPG keys, user configs, and helper scripts                                                                                                                                                                                                                                                         |
| `splash` (CT 223)       | `/etc`, `/srv`, `/home`, `/root/.ssh`, `/root/.claude.json`, `/root/.config`, `/root/v3/.env`, `/root/v3/data` (excluding `cache`), `/var/log`                                                                                                                                                                                                                                                                                                                                                                                                                                                                             | SPLASH v3 `.env`, `splash.db` SQLite database, JSON state files, Anubis state, support logs, and SSH keys                                                                                                                                                                                                                                        |
| `mull` (VM 101)         | Proxmox VM config `/etc/pve/qemu-server/101.conf` and firewall `/etc/pve/firewall/101.fw` (via `divide:/etc/pve`)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          | Internal WireGuard/Mullvad guest config on `local:101/vm-101-disk-0.qcow2` is not staged live because VM 101 has no QEMU guest agent and no root SSH key from `divide`                                                                                                                                                                           |

### Intentional exclusions

To keep snapshots fast and compact, `divide-backup.sh` excludes regenerable caches, build directories, and large media or disk images:

- Global excludes inside staged CTs: `node_modules`, `target`, `.cache`, `Cache`, `Code Cache`, `GPUCache`, `Dawn*`, `Partitions`, `updates`, `journal`, `*.vds`, `*.ram`, `*.iso`, `*.img`, `*.qcow2`.
- `amph`: `/opt/abstract/data/deezer` (19 GB cached audio) and OpenResty's unrotated `access.log` (578 MB).
- `splash`: `/root/v3/data/cache` (22 GB regenerable cache).
- `devbox`: large downloadable/compiled binaries in `/home/dev/.local/bin` (`ipsw`, `vibebox`, `wasm-opt`, `yt-dlp`) and full git working trees under `/home/dev/src` (git repos live on GitHub; untracked `.env*` files and `infra` private/secret vars are backed up).

## Own Google Cloud OAuth app for `rclone` (avoiding `oauth@rclone.com` rate limits)

`rclone`'s built-in Google Drive client ID (`oauth@rclone.com`) is shared by every `rclone` user and hits Google API rate limits during large uploads or restores. Create a dedicated OAuth client in your own Google Cloud project instead.

1. Open [Google Cloud Console](https://console.cloud.google.com/) and create a new project (for example, `divide-backups`) or select an existing one.
2. Enable the Google Drive API: open **APIs & Services -> Library**, search for **Google Drive API**, and click **Enable**.
3. Configure the OAuth consent screen: open **APIs & Services -> OAuth consent screen** (or **Google Auth Platform -> Overview**), choose **External**, enter an app name and your email for support/developer contact, and save.
4. Add your own Gmail address under **Test users** (in **Audience** or the **Test users** step).
   - While the app stays in **Testing** mode, Google expires refresh tokens after 7 days. To avoid weekly re-authorization on a personal backup app, click **Publish app** (Move to **In production**) on the Audience page. You do not need to submit for Google verification to authorize your own account: click **Advanced -> Go to \<app name\> (unsafe)** once during `rclone authorize`.
5. Create the OAuth client credentials: open **APIs & Services -> Credentials -> Create Credentials -> OAuth client ID**, choose **Desktop app**, give it a name (for example, `divide-rclone`), and click **Create**. Copy the **Client ID** and **Client Secret**.
6. On any machine with a web browser and `rclone` installed, authorize Drive access with your own client ID and secret:

```sh
rclone authorize "drive" "<CLIENT_ID>" "<CLIENT_SECRET>"
```

Sign in with the Google account that holds the backup Drive and grant access. `rclone` prints a JSON token block between `--->` and `<---`.

7. On `divide`, create `/root/.config/rclone/rclone.conf` (`chmod 600`) with those values:

```ini
[gdrive]
type = drive
client_id = <CLIENT_ID>
client_secret = <CLIENT_SECRET>
scope = drive
token = <PASTE_JSON_TOKEN_HERE>
chunk_size = 64M
```

`divide-backup.sh` also exports `RCLONE_DRIVE_CHUNK_SIZE=64M` for fast uploads. Test the remote before running a backup:

```sh
ssh root@91.199.82.174 'rclone lsd gdrive:'
```

## Useful backup, decrypt, and disaster-recovery commands

`divide` installs `/usr/local/sbin/divide-restore`, and this repository keeps a portable copy at `scripts/divide-restore.sh` that runs on any machine with `restic` and `rclone`.

### Run or inspect backups on `divide`

```sh
# Run a full incremental backup immediately
ssh root@91.199.82.174 '/usr/local/sbin/divide-backup.sh'

# Check the nightly timer and last run logs
ssh root@91.199.82.174 'systemctl status divide-backup.timer --no-pager'
ssh root@91.199.82.174 'journalctl -u divide-backup.service -n 100 --no-pager'

# List snapshots
ssh root@91.199.82.174 'divide-restore snapshots'

# Browse files inside the latest snapshot (or pass a specific snapshot ID)
ssh root@91.199.82.174 'divide-restore ls latest'
ssh root@91.199.82.174 'divide-restore ls latest /var/backups/divide-stage/edge/var/lib/vaultwarden'

# Restore a full snapshot into a directory
ssh root@91.199.82.174 'divide-restore pull latest /tmp/restore-full'

# Restore a single file or directory (example: Vaultwarden DB or signal-cli identity)
ssh root@91.199.82.174 'divide-restore pull latest /tmp/restore-vw --include /var/backups/divide-stage/edge/var/lib/vaultwarden'
ssh root@91.199.82.174 'divide-restore pull latest /tmp/restore-signal --include /var/backups/divide-stage/devbox/root/.local/share/signal-cli'

# FUSE-mount the entire encrypted repo read-only to browse snapshots like normal directories
ssh root@91.199.82.174 'divide-restore mount /mnt/divide-backups'

# Verify repository structure and pack integrity (add --read-data-subset=5% for periodic data reads)
ssh root@91.199.82.174 'divide-restore check'
```

### Verify and protect the restic password file

Every block on Google Drive is encrypted with the passphrase in `divide:/root/.config/divide-backup/restic-password`. Without that passphrase, the Google Drive repository cannot be decrypted.

```sh
# Verify the password file exists, is non-empty, and has mode 600
ssh root@91.199.82.174 'stat -c "%a %s %n" /root/.config/divide-backup/restic-password'

# Verify the password unlocks the remote repository
ssh root@91.199.82.174 'divide-restore snapshots >/dev/null && echo "restic key OK"'
```

Store a copy of the contents of `/root/.config/divide-backup/restic-password` offline (for example, in a password manager or encrypted USB drive) outside `divide`.

### Restore on a brand-new machine from scratch

If `divide` is lost completely, you can decrypt and restore everything from any Linux or macOS machine:

1. Install `restic` and `rclone` (for example, `apt install restic rclone` or `brew install restic rclone`).
2. Create a local `rclone.conf` (for example, `~/.config/rclone/rclone.conf`) pointing `[gdrive]` at the Google Drive account that holds `divide-backups` (using the OAuth setup above or your saved `rclone.conf`).
3. Put the saved restic passphrase into a local file with `chmod 600` (for example, `~/.config/divide-backup/restic-password`).
4. Export the overrides and run `scripts/divide-restore.sh` from a clone of `Fracital/infra` (or download the script directly):

```sh
export RESTIC_REPOSITORY="rclone:gdrive:divide-backups"
export RESTIC_PASSWORD_FILE="$HOME/.config/divide-backup/restic-password"
export RCLONE_CONFIG="$HOME/.config/rclone/rclone.conf"
export RCLONE_DRIVE_CHUNK_SIZE="64M"

./scripts/divide-restore.sh snapshots
./scripts/divide-restore.sh check
./scripts/divide-restore.sh pull latest "$HOME/divide-recovery"
```

After `pull` completes, `$HOME/divide-recovery` contains:

- `etc/pve/`, `etc/nftables.conf`, `etc/network/`, `usr/local/sbin/`, `root/.ssh/`: the `divide` host configs and scripts.
- `var/backups/terp-db/{postgres,mariadb,redis}/`: the nightly `terp.db` logical dumps.
- `var/backups/divide-stage/<guest>/`: the staged filesystem trees for `edge`, `amph`, `db`, `devbox`, `wg`, `ci`, `snootbox`, and `splash`.
