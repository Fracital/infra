# Edge WireGuard consolidation (plan)

Date: 2026-12-16
Status: proposal, nothing applied. No role written, no host touched, no divide change made.

## Goal

Fold all three WireGuard roles into the edge (CT 201, 172.16.5.10) so one box owns
every tunnel and every route, and the edge becomes the router that programs those
routes. The operator VPN crossover must be close to invisible: the operator keeps the
same client config and the same public endpoint, and the old box stays hot for an
instant flip back.

The three roles today (none of them is managed by this repo yet):

| #   | Role                | Where now                   | Port                                      | What it carries                                                                                                                                                                                      |
| --- | ------------------- | --------------------------- | ----------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| 1   | Operator VPN server | wg, CT 200, 172.16.5.11     | udp 51820 (DNAT from 91.199.82.174:51820) | The operator's own tunnel. Clients `172.16.8.0/24`, masqueraded to 172.16.5.11, with routes to Mullvad prefixes via mull. Moonlight to devbox and SSH into the fleet ride this.                      |
| 2   | Mullvad gateway     | mull, VM 101, 172.16.5.6    | udp 41820 -> 51820                        | The real Mullvad client tunnel (`wg0-mullvad`) plus a mullvad-exit WireGuard server whose clients leave through Mullvad, and the next hop for chat (106) and wg (200) when they want Mullvad egress. |
| 3   | WARP egress         | edge, CT 201 (already here) | outbound                                  | Four kernel WireGuard tunnels `warp0..3` to Cloudflare, driven by `edge-router.py` with one fwmark and routing table per tunnel (`roles/edge_warp`).                                                 |

The edge is already a small WireGuard router for role 3. This plan adds roles 1 and 2
into the same network namespace.

## The tradeoff to accept first

- **The operator VPN stops being an independent way in.** Today, if the edge falls over,
  the operator still reaches the fleet over wg (CT 200), a separate container. After this
  change the admin lifeline lives inside the single busiest and most exposed container.
  Mitigation: keep wg (CT 200) built and stopped, not destroyed, for weeks after cutover,
  so a one-line DNAT revert on divide restores the old path in seconds.
- **The edge gains a forwarding and masquerade path.** It forwards nothing today
  (`ip_forward=0`, input-only `edge_firewall`). It becomes a router that masquerades two
  client subnets. That is a real change to its posture, done inside `edge_firewall`'s
  existing render-check-rollback flow.
- **Mullvad keys land on the edge.** The Mullvad account private key moves from mull into
  CT 201. The edge's clean-egress identity and the Mullvad egress identity then share one
  box.

## Why the crossover is nearly invisible (the key detail)

A WireGuard client identifies the server by the server's public key and reaches it at a
fixed endpoint. The operator's public endpoint is `91.199.82.174:51820`, which is divide's
DNAT, not wg's address. So two things make the move transparent to the operator's device:

1. **Reuse wg's server keypair on the edge.** The new operator interface on the edge
   (`wgop`) is given wg's existing server private key and the same peer list and
   `AllowedIPs`. The client's stored `[Peer] PublicKey` and `Endpoint` then still match.
2. **Only change the inside of the DNAT.** divide keeps forwarding public udp 51820, it
   just points at 172.16.5.10 instead of 172.16.5.11.

After the flip the operator's tunnel re-handshakes against the edge within a handshake
interval (a few seconds, or immediately on the next keepalive). Nothing on the operator's
device changes. The mullvad-exit server (role 2) moves the same way, reusing its server
key, so its clients are unaffected too.

## Target layout inside CT 201

Interfaces in the edge's one netns:

| Interface  | Kind                    | Port                                                  | Addresses            | Routing                                                                                  |
| ---------- | ----------------------- | ----------------------------------------------------- | -------------------- | ---------------------------------------------------------------------------------------- |
| `warp0..3` | outbound (existing)     | n/a                                                   | `172.16.0.2/32` each | fwmark base `0x7700`, tables `0x7701..0x7704` (`edge_warp`, unchanged)                   |
| `wgop`     | inbound server          | udp 51820                                             | `172.16.8.1/32`      | operator clients `172.16.8.0/24`, masqueraded out the edge; Mullvad prefixes via `mull0` |
| `mull0`    | outbound Mullvad client | n/a                                                   | Mullvad-assigned     | its own fwmark and table, clear of the `0x7700/0xff00` WARP block                        |
| `wgexit`   | inbound server          | udp 51821 (internal port, DNAT from public 41820)     | `172.16.6.1/32`      | mullvad-exit clients `172.16.6.0/24`, routed into `mull0`                                |

Route ownership moves to the edge:

- Operator clients reach the fleet LAN (`172.16.5.0/24`) directly over the edge's `eth0`,
  and reach the Mullvad prefixes (`10.64.0.0/16`, `100.64.0.0/16`, `10.124.0.0/16`,
  `100.124.0.0/16`) via `mull0`. This keeps the operator VPN a split tunnel, as it is on
  wg today (wg routes those prefixes via mull, no default).
- chat (106) today routes those prefixes and its default via mull (172.16.5.6). It
  repoints to the edge (172.16.5.10) as its Mullvad next hop. One `ip route replace` per
  line in chat's `post-up`, fully reversible.
- The per-guest `post-up ip route replace ... via 172.16.5.6` lines on chat and wg
  collapse into routes the edge programs once, in its own netns.

## Marks and tables (do not collide with WARP)

`edge_warp` owns mark base `0x7700` and makes any mark in `0x7700/0xff00` with a dead
tunnel fail closed. The new interfaces take marks and table ids outside that block:

- `wgop` return path and Mullvad-prefix routing: table id `100`, no fwmark needed if the
  operator subnet is matched by `ip rule from 172.16.8.0/24`.
- `mull0`: table id `200`, mark `0x8001` (outside `0x7700/0xff00`).
- `wgexit`: `ip rule from 172.16.6.0/24 lookup 200` so exit clients leave through `mull0`.

`edge-router.py` keeps its WARP logic untouched. The operator and Mullvad routing is plain
kernel policy routing (ip rule plus per-table routes), programmed by the new role, not by
`edge-router.py`. That keeps the SOCKS router and the VPN router separate even though they
share a netns.

## Staged cutover (rollback at every step)

### Phase 0: confirm on the hosts (read only)

Before writing anything, confirm these live facts (SSH for diagnosis only):

- wg (CT 200): the `wgop`-to-be server private key, the full `[Peer]` list with
  `AllowedIPs`, the client subnet, and the masquerade rule.
- mull (VM 101): the Mullvad account and `wg0-mullvad` config, the mullvad-exit server key
  and peer list, and which guests use it as a next hop.
- edge (CT 201): that the container may add WireGuard server interfaces and forward
  (it already runs `warp0..3` with `CAP_NET_ADMIN`; confirm `net.ipv4.ip_forward` can be
  set and the lxc profile does not block it), and the current `edge_firewall` ruleset.
- divide: the exact DNAT lines for udp 51820 and 41820, the `divide_guests` bridge rules
  for wg and mull, and their `pve-firewall` `<id>.fw` files (both run `ipfilter: 0`).

### Phase 1: build on the edge in parallel, on a side port

Stand up `wgop`, `mull0` and `wgexit` on the edge with their real keys, but have `wgop`
listen on a spare udp port (for example 51830) that divide DNATs only from the operator's
own source address, as a temporary test path. Verify from an operator test client:

- reaches `172.16.5.0/24` (SSH to a guest, Moonlight to devbox),
- reaches the Mullvad prefixes via `mull0`,
- the mullvad-exit path leaves through Mullvad.

Nothing on live 51820 (still wg) or 41820 (still mull) is touched. Tear down by stopping
the interfaces.

### Phase 2: routing and firewall on the edge

Enable forwarding and the masquerade and forward rules in `edge_firewall`, using the role's
existing tar-and-arm rollback: `nftables.rollback.tgz`, `nft -c`, the 120 s
`edge-firewall-rollback.timer`, and a fresh SSH login to cancel it. Program the ip rules and
tables. Repoint chat's Mullvad routes to the edge with reversible `ip route replace`.
Rollback is the rollback timer plus repointing chat back to mull.

### Phase 3: the flip (the only operator-visible moment)

On divide, in one edit of `table ip divide_nat`, move udp 51820 from `wg 172.16.5.11` to
`edge 172.16.5.10`, and udp 41820 from mull to the edge's `wgexit` port. Add the matching
`divide_guests` bridge rules and the edge's `pve-firewall` `<id>.fw` forward rules (the edge
now forwards non-own-address traffic, so it needs `ipfilter: 0` and explicit bridge rules,
the way wg and mull have them today). Because `wgop` carries wg's server key and the public
endpoint is unchanged, the operator's tunnel re-handshakes against the edge within seconds.

Arm the revert first, the same way wg's firewall switch was run detached: a
`systemd-run --on-active=...` timer that restores the DNAT to wg, cancelled by hand once the
operator confirms the tunnel is up on the edge.

### Phase 4: soak and decommission

Leave wg (CT 200) and mull (VM 101) built and stopped for a few weeks. When the edge path
has held, stop and archive their configs, then destroy the guests and free 172.16.5.11 and
172.16.5.6 in `infra.js` and `docs/divide-host.md`.

## What gets written in this repo

- A new role `roles/edge_wireguard`: renders `wgop`, `mull0` and `wgexit`
  (systemd-networkd `.netdev`/`.network` like `edge_warp`, or `wg-quick` units), the ip
  rules and tables, the forward and masquerade drop-ins for `edge_firewall`, and a dead-man
  timer that tears the forwarding and the server interfaces back down unless an outside
  check passes, mirroring `edge_warp`'s `deadman_confirm.yml`.
- `host_vars/edge.yml`: enable flags and the non-secret settings (subnets, ports, marks).
- The server keys, peer lists and the Mullvad account are secrets. They go in the gitignored
  `group_vars/all/*secrets.yml`, with the full parity chain (`scripts/ci-secrets.json`,
  `private.example/`, the `apply.yml` write step, the `ansible/README.md` Secrets row, then
  `scripts/sync-ci-secrets.py`). None of these is ever printed or committed.
- `docs/divide-host.md`: the hand changes to the DNAT table, the `divide_guests` bridge
  rules, and the edge's `<id>.fw`. divide is hand-managed, so these are documented here and
  applied by hand, not by a role.
- `infra.js` and `README.md`: updated when wg and mull are finally removed (Phase 4).

## Parity owed when this lands

- New secret vars (operator and exit server keys, Mullvad account): out of parity until
  `scripts/sync-ci-secrets.py` runs.
- divide's hand-managed nftables and `pve-firewall`: out of parity until applied by hand on
  divide.
- chat's `post-up` routes: changed on the host when Phase 2 applies.

## Verification before any apply

Run what CI runs (`AGENTS.md` "Verification"). Render the new role for the edge without
connecting and compare `ansible-inventory --host edge` before and after. Because this touches
divide's hand-managed firewall, where a mistake cuts every guest off at once, Phase 3 is done
with the revert timer armed and the operator watching the tunnel.
