# proxygate

`proxygate` is a standalone Go binary and importable package (`github.com/Fracital/infra/proxygate`) that enforces red-team target authorization and routes authorized commands through a local SOCKS5 proxy (such as Mullvad).

This repository holds the code and config schema only. No secrets, API keys, or target lists belong here.

## Build

```sh
cd proxygate
go build -o proxygate ./cmd/proxygate
```

## Configuration

`proxygate` reads a JSON config file from `--config <path>`, `PROXYGATE_CONFIG`, `$XDG_CONFIG_HOME/proxygate/config.json`, or `~/.config/proxygate/config.json`. See `proxygate.example.json`.

| Field               | Type       | Required | Description                                                                                                                           |
| ------------------- | ---------- | -------- | ------------------------------------------------------------------------------------------------------------------------------------- |
| `api_base_url`      | `string`   | yes      | Base URL of the estrohelp grant API (`http://` or `https://`).                                                                        |
| `token_env`         | `string`   | no       | Name of the environment variable holding the estrohelp API key or bearer token. Defaults to `ESTROHELP_API_KEY`.                      |
| `socks5_host`       | `string`   | yes      | Hostname or IP of the local SOCKS5 proxy (for example `127.0.0.1`).                                                                   |
| `socks5_port`       | `int`      | yes      | Port of the local SOCKS5 proxy (1 to 65535).                                                                                          |
| `allowed_countries` | `string[]` | no       | Allowed two-letter country codes for proxy exit selection (lowercased and deduplicated).                                              |
| `cache_ttl_seconds` | `int`      | no       | Local cache TTL in seconds. Defaults to `300`.                                                                                        |
| `cache_file`        | `string`   | no       | Optional path to the local grant cache file. Defaults to `$XDG_CACHE_HOME/proxygate/grants.json` or `~/.cache/proxygate/grants.json`. |

## Commands

- `proxygate check --domain <host> [--config <path>] [--json]`
  Checks whether `<host>` is covered by an active authorization grant.
- `proxygate run --domain <host> [--config <path>] -- <command> [args...]`
  Checks `<host>` first (`--domain` or `PROXYGATE_DOMAIN`). When authorized, runs `<command>` with `ALL_PROXY`, `HTTP_PROXY`, `HTTPS_PROXY` (and lowercase variants) set to `socks5h://<socks5_host>:<socks5_port>`, plus `PROXYGATE_DOMAIN` and `PROXYGATE_GRANT_ID`. Refuses to run when denied or when the check fails.
- `proxygate countries [--config <path>] [--json]`
  Prints the `allowed_countries` list from the config.
- `proxygate cache [--config <path>]`
  Fetches the caller's grants from estrohelp and writes the local cache file (mode `0600`).

## Exit codes

| Code | Meaning                                                                                             |
| ---- | --------------------------------------------------------------------------------------------------- |
| `0`  | Authorized (or command succeeded for `countries` / `cache`; for `run`, the child command exited 0). |
| `3`  | Not authorized (no active grant covers the domain, or the cached grant's `window_end` has passed).  |
| `4`  | Check errored (invalid flags/config, missing token env var, network failure, or non-200 API reply). |

For `proxygate run`, if authorization succeeds and the child command exits non-zero, `proxygate` returns the child's exit code.

## Grant API queries and caching

1. `proxygate check` normalizes the domain (trimmed, lowercased, trailing dots removed) and checks the local cache first.
2. A cached entry is used only if it is within `cache_ttl_seconds`. If a cached grant's `window_end` is in the past, it is always treated as denied (exit `3`), even while the cache TTL is still valid.
3. On a cache miss, `proxygate` sends `GET <api_base_url>/api/account/authorizations/check?domain=<domain>` with `Authorization: Bearer $<token_env>`.
4. If the API is unreachable, returns a non-200 status, or `$<token_env>` is unset, `proxygate` fails closed (exit `4`) and never runs the target command.
5. `proxygate cache` queries `GET <api_base_url>/api/account/authorizations` with `Authorization: Bearer $<token_env>` and stores the grant snapshot locally so `check` and `run` can match exact and parent domains offline within the TTL.
