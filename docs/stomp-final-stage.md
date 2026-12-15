# Fleet and CI support for Stomp final stage

Date: 2026-12-14
Repository: `Fracital/infra` (`~/src/infra`)
Upstream spec: `~/src/powermouse/docs/stomp-final-stage.md`

## Edge requirements

1. **Cross-origin isolation for `SharedArrayBuffer`:**
   - Stomp's no-iframe `<stomp-viewport>` uses a `SharedArrayBuffer` mutation ring buffer when `window.crossOriginIsolated === true` (and falls back cleanly to transferable `ArrayBuffer` `postMessage` when not).
   - Edge site configs in `ansible/roles/edge_wisp/templates/etc-holywisp/sites-available/` that serve `powerMouse`, `Fracital`, `SystemYA`, `abstractv2`, and `vibeOS` should emit `Cross-Origin-Opener-Policy: same-origin` and `Cross-Origin-Embedder-Policy: credentialless` where compatible with third-party embeds.
2. **Real-time CI fan-out (`repository_dispatch`):**
   - `Fracital/powerMouse` dispatches `stomp-updated` and `powermouse-updated` on push to `main`.
   - `Fracital/infra`, `Fracital/Fracital`, `Fracital/SystemYA`, `Fracital/abstractv2`, and `Fracital/vibeOS` receive the dispatch and roll out updated `StompRealm` / `StompVDOM` / `StompCDP` bundles without polling.
3. **Zero extra daemons:**
   - No new edge daemons are required: `holyWisp` serves the static Stomp/powerMouse assets, terminates Wisp v2 / WebTransport streams, and relays CDP WebSocket debug sessions when enabled.
