# holyWisp unified C11 edge consolidation

Date: 2026-12-14
Pinned commit: `Fracital/holyWisp` `43a9d74fdc6a77c003178b77dbc255405b8a1556` (`holywisp 0.5.6`)

## Overview

With `holyWisp` `43a9d74` (all 14+ edge/security/config tests passing under ASan+UBSan+`-Werror`), a single C11 process replaces the multi-daemon edge stack (OpenResty/Nginx, `lua-resty-auto-ssl`, `link_routes.lua`, `abulxt-wisp-wt-certs.timer`, Go `net-bridge/wt` and `net-bridge/rtc`, standalone Holt and Flying Gorilla daemons, and standalone proxy-asset hosting) on every edge host. `playbooks/edges.yml` and `playbooks/wisp.yml` no longer attach the legacy `openresty` or `edge_relay` roles to edges, and `group_vars/edge.yml` disables `holywisp_webtransport_host_certs` and retires `abulxt-wisp-wt-certs.timer`, `abulxt-wisp-wt-certs.service`, `kn-net-bridge-wt.service`, and `kn-net-bridge-rtc.service`.

## Standardized filesystem layout

`ansible/roles/edge_wisp` (`holywisp_edge_layout: true` in `ansible/inventory/group_vars/edge.yml`) installs the OpenResty-mirror layout on every edge:

| Path                                   | Purpose                                                                                             |
| -------------------------------------- | --------------------------------------------------------------------------------------------------- |
| `/usr/local/bin/holywisp`              | Symlink to `/opt/abulxt-wisp/holywisp` (`43a9d74`) for CLI ops and `ExecReload`                     |
| `/etc/holywisp/holywisp.conf`          | Main OpenResty-compatible entry point (`include conf.d/*.conf;` and `include sites-enabled/*.conf`) |
| `/etc/holywisp/conf.d/redis-ssl.conf`  | Global `redis_ssl` pointing at `terp.db:6380` (DB 0, `auto-ssl:`, `acme on;`, `linkroute:v1`)       |
| `/etc/holywisp/conf.d/security.conf`   | Global rate-limit zones and `client_max_body_size 32m`                                              |
| `/etc/holywisp/conf.d/upstreams.conf`  | Shared upstream pools (`fracital_api`, `krunk_brain`, `abstract_api`, `bare_pool`)                  |
| `/etc/holywisp/snippets/*.conf`        | Reusable `coop-coep.conf`, `safari-headers.conf`, and `wisp-defaults.conf`                          |
| `/etc/holywisp/sites-available/*.conf` | All 6 edge site configs (`krunk.io`, `fracital`, `holyunblocker`, `wisp.baby`, `abstract`, `fg`)    |
| `/etc/holywisp/sites-enabled/*.conf`   | Active symlinks managed by Ansible and `holywisp enable` / `holywisp disable`                       |
| `/etc/holywisp/edge.env`               | Systemd `EnvironmentFile` (`0640 root:abulxt-wisp`) injecting `KN_EDGE_NAME` and `KN_EDGE_TOKEN`    |
| `/var/log/holywisp/`                   | Access/error logs rotated daily by `/etc/logrotate.d/holywisp` (`USR1` via PID file)                |
| `/var/cache/holywisp/`                 | Prebaked site roots and L1/L2 asset cache                                                           |
| `/var/lib/holywisp/vendor/`            | Vendored Scramjet, Epoxy, Bare-Mux, and Libcurl runtimes refreshed by `holywisp-vendor-update`      |
| `/run/holywisp/holywisp.pid`           | PID file for `holywisp -s reload`, `enable`/`disable`, `vendor-update`, and logrotate               |

## Retired infrastructure inventory

### Retired daemons (7 -> 1 unified C11 process)

| Retired component              | Replaced by in `holywisp` `43a9d74`                                                    |
| ------------------------------ | -------------------------------------------------------------------------------------- |
| `openresty.service` (Nginx)    | Native C11 HTTP/1.1, HTTP/2, HTTP/3 (QUIC), TLS 1.3, and `nginx_conf.c`                |
| `lua-resty-auto-ssl`           | Native C11 `redis_ssl` (`redis_cert.c`, `auto-ssl:<domain>:latest` on DB 0)            |
| Go `net-bridge/wt`             | Native `krunk_raw_udp /knet/ 127.0.0.1:21015-21064;` (0-byte overhead) + `wisp /wisp/` |
| Go `net-bridge/rtc`            | Retired completely (zero `/rtc` or `/native` bridge routes in `krunk.io.conf`)         |
| Standalone Holt daemon         | In-process routing and `hw_app_module_v1` integration                                  |
| Standalone Flying Gorilla app  | One-line `use flyinggorilla;` in `flyinggorilla.conf` (shared Redis/PG)                |
| Standalone proxy-asset hosting | `/var/lib/holywisp/vendor/` + `holywisp vendor-update` (SIGHUP hot reload)             |

### Retired systemd timers (2 cert timers retired; 1 runtime refresh timer added)

- Retired `abulxt-wisp-wt-certs.timer` and `abulxt-wisp-wt-certs.service` (Python script polling Redis every 60 seconds, 1,440 spawns/day, to mirror `auto-ssl` PEM files onto disk for WebTransport).
- Retired `certbot.timer` (separate HTTP-01 renewal pipeline for `holywisp.fracit.al`).
- Added `holywisp-vendor-update.timer` (daily `holywisp vendor-update` to refresh vendored Scramjet, Epoxy, Bare-Mux, and Libcurl runtimes and hot-reload live via `SIGHUP`).

### Retired Lua scripts (4 edge Lua scripts + `lua-resty-auto-ssl`)

- `ansible/roles/edge_relay/files/link_routes.lua` (replaced by native C11 `byod_router.c` reading `linkroute:v1` from `terp.db:6380`).
- `ansible/roles/edge_relay/files/wispstats.lua` (replaced by native `/stats`).
- `ansible/roles/edge_static/files/listing-header.lua` and `listing-body.lua` (replaced by native static site serving).
- All `lua-resty-auto-ssl` LuaJIT callbacks and `dehydrated` hooks.

## Measured resource savings on `edge` (CT 201)

Baseline measured live on `edge` (CT 201 on `divide`, 6 vCPUs, 8 GiB RAM) on 2026-12-14 before OpenResty retirement:

- **OpenResty memory:** 496 MiB RSS across 8 nginx processes (3 active workers at 112 MiB, 105 MiB, and 98 MiB; 3 draining workers at 54 MiB, 49 MiB, and 47 MiB; cache manager at 17 MiB; master at 14 MiB).
- **OpenResty CPU allocation:** 3 of CT 201's 6 cores pinned to `edge_openresty_workers: 3`, forcing `holywisp_workers: 3` and double-buffering every Wisp frame through a loopback TCP hop (`nginx :443 -> holywisp :6001`).
- **Companion Go/Node daemons (`net-bridge/wt`, `net-bridge/rtc`, Holt, Flying Gorilla):** 150 to 300 MiB RSS and separate runtime heaps retired per host.
- **Timer churn:** 1,440 Python process spawns/day removed from `abulxt-wisp-wt-certs.timer`.
- **Total per-edge savings:** roughly 650 to 800 MiB RSS, 3 freed CPU cores (all 6 cores available to one `holywisp` event loop), zero loopback proxy hops for TLS-to-Wisp, and 6 fewer daemons to patch and monitor.

## CI and pre-deploy validation

- `.github/workflows/ci.yml` (`holywisp-config` job) runs `scripts/check-holywisp-configs.sh` on every push and pull request: it builds the pinned `holywisp_ref`, renders every edge's `/etc/holywisp/` tree with placeholder credentials, and runs `holywisp -T` and `holywisp -t --nginx-config`.
- `ansible/roles/edge_wisp/tasks/verify.yml` runs the same `-T` and `-t` checks on the controller before any host is touched.
- `ansible/roles/edge_wisp/tasks/edge_layout.yml` stages candidate `sites-enabled/` symlinks in a temporary directory and runs `holywisp -T` and `holywisp -t` on the target host before swapping `/etc/holywisp/sites-enabled/`.
- Zero-downtime reloads use `ExecReload=/usr/local/bin/holywisp -s reload` (`SIGHUP` to `/run/holywisp/holywisp.pid`) and `holywisp enable <site>` / `holywisp disable <site>`.
