/*
 * mullvad_pool.c - Health-checked round-robin Mullvad SOCKS5 pool (replaces byod/mullvad-pool.py).
 */
#include "edgenetd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void en_mullvad_pool_init(en_mullvad_pool *pool) {
	memset(pool, 0, sizeof(*pool));
	snprintf(pool->dns_server, sizeof(pool->dns_server), "100.64.0.3");
	pool->dns_port = 53;
	snprintf(pool->listen_host, sizeof(pool->listen_host), "127.0.0.1");
	pool->listen_port = 1080;
	snprintf(pool->cities[0], sizeof(pool->cities[0]), "was");
	snprintf(pool->cities[1], sizeof(pool->cities[1]), "qas");
	snprintf(pool->cities[2], sizeof(pool->cities[2]), "nyc");
	pool->city_count = 3;
}

bool en_mullvad_pool_load_config(const char *json_str, size_t len, en_mullvad_pool *pool, char *err, size_t err_cap) {
	en_mullvad_pool_init(pool);
	en_json *root = en_json_parse(json_str, len, err, err_cap);
	if (!root || root->type != EN_JSON_OBJECT) {
		en_json_free(root);
		if (err && err_cap && !err[0]) snprintf(err, err_cap, "mullvad-pool.json root must be object");
		return false;
	}

	const en_json *jc = en_json_get(root, "cities");
	if (jc && jc->type == EN_JSON_ARRAY) {
		pool->city_count = 0;
		for (size_t i = 0; i < jc->v.arr.count && pool->city_count < EN_MAX_CITIES; i++) {
			const char *c = en_json_str(jc->v.arr.items[i]);
			if (c && c[0]) {
				snprintf(pool->cities[pool->city_count++], sizeof(pool->cities[0]), "%s", c);
			}
		}
	}

	const en_json *ju = en_json_get(root, "upstreams");
	if (ju && ju->type == EN_JSON_ARRAY) {
		pool->count = 0;
		for (size_t i = 0; i < ju->v.arr.count && pool->count < EN_MAX_UPSTREAMS; i++) {
			const en_json *u = ju->v.arr.items[i];
			if (!u || u->type != EN_JSON_OBJECT) continue;
			const char *host = en_json_str(en_json_get(u, "host"));
			if (!host || !host[0]) continue;
			int64_t port = 1080;
			(void)en_json_is_int(en_json_get(u, "port"), &port);
			if (port <= 0 || port >= 65536) port = 1080;
			const char *city = en_json_str(en_json_get(u, "city"));
			const char *addr = en_json_str(en_json_get(u, "addr"));

			en_mullvad_upstream *dst = &pool->upstreams[pool->count++];
			memset(dst, 0, sizeof(*dst));
			snprintf(dst->name, sizeof(dst->name), "%s", host);
			dst->port = (uint16_t)port;
			snprintf(dst->city, sizeof(dst->city), "%s", city ? city : "?");
			dst->healthy = true;
			if (addr && addr[0]) {
				snprintf(dst->addr, sizeof(dst->addr), "%s", addr);
				dst->has_addr = true;
			} else if (en_is_ip_literal(host, NULL)) {
				snprintf(dst->addr, sizeof(dst->addr), "%s", host);
				dst->has_addr = true;
			}
		}
	}

	en_json_free(root);
	return true;
}

bool en_mullvad_pool_load_file(const char *path, en_mullvad_pool *pool, char *err, size_t err_cap) {
	FILE *f = fopen(path, "rb");
	if (!f) {
		if (err && err_cap) snprintf(err, err_cap, "cannot open %s", path ? path : "(null)");
		return false;
	}
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	if (sz < 0 || sz > 2 * 1024 * 1024) {
		fclose(f);
		return false;
	}
	rewind(f);
	char *buf = (char *)malloc((size_t)sz + 1);
	if (!buf) {
		fclose(f);
		return false;
	}
	size_t n = fread(buf, 1, (size_t)sz, f);
	fclose(f);
	buf[n] = '\0';
	bool ok = en_mullvad_pool_load_config(buf, n, pool, err, err_cap);
	free(buf);
	return ok;
}

static bool pool_wants_city(const en_mullvad_pool *pool, const char *city) {
	if (!city) return false;
	for (size_t i = 0; i < pool->city_count; i++) {
		if (strcmp(pool->cities[i], city) == 0) return true;
	}
	return false;
}

bool en_mullvad_pool_sync_directory(en_mullvad_pool *pool, const char *dir_json, size_t len) {
	if (!pool || !dir_json) return false;
	en_json *arr = en_json_parse(dir_json, len, NULL, 0);
	if (!arr || arr->type != EN_JSON_ARRAY) {
		en_json_free(arr);
		return false;
	}

	en_mullvad_upstream merged[EN_MAX_UPSTREAMS];
	size_t mcount = 0;

	for (size_t i = 0; i < arr->v.arr.count && mcount < EN_MAX_UPSTREAMS; i++) {
		const en_json *r = arr->v.arr.items[i];
		if (!r || r->type != EN_JSON_OBJECT) continue;
		bool active = false;
		if (!en_json_is_bool(en_json_get(r, "active"), &active) || !active) continue;
		const char *socks = en_json_str(en_json_get(r, "socks_name"));
		const char *city = en_json_str(en_json_get(r, "city_code"));
		if (!socks || !socks[0] || !pool_wants_city(pool, city)) continue;
		int64_t port = 1080;
		(void)en_json_is_int(en_json_get(r, "socks_port"), &port);
		if (port <= 0 || port >= 65536) port = 1080;

		en_mullvad_upstream *u = &merged[mcount++];
		memset(u, 0, sizeof(*u));
		snprintf(u->name, sizeof(u->name), "%s", socks);
		u->port = (uint16_t)port;
		snprintf(u->city, sizeof(u->city), "%s", city);
		u->healthy = true;

		/* Preserve resolved address and health state from existing pool entry. */
		for (size_t k = 0; k < pool->count; k++) {
			if (strcmp(pool->upstreams[k].name, socks) == 0) {
				u->has_addr = pool->upstreams[k].has_addr;
				snprintf(u->addr, sizeof(u->addr), "%s", pool->upstreams[k].addr);
				u->healthy = pool->upstreams[k].healthy;
				u->down_until = pool->upstreams[k].down_until;
				break;
			}
		}
	}
	en_json_free(arr);

	if (mcount == 0) return false;
	memcpy(pool->upstreams, merged, mcount * sizeof(en_mullvad_upstream));
	pool->count = mcount;
	if (pool->idx >= pool->count) pool->idx = 0;
	return true;
}

bool en_mullvad_upstream_available(const en_mullvad_upstream *up, double now_sec) {
	if (!up || !up->has_addr) return false;
	return up->healthy || (now_sec >= up->down_until);
}

void en_mullvad_upstream_mark_down(en_mullvad_upstream *up, double now_sec) {
	if (!up) return;
	up->healthy = false;
	up->down_until = now_sec + EN_POOL_FAIL_COOLDOWN;
}

en_mullvad_upstream *en_mullvad_pool_next(en_mullvad_pool *pool, double now_sec) {
	if (!pool || pool->count == 0) return NULL;
	size_t n = pool->count;
	for (size_t i = 0; i < n; i++) {
		size_t pos = (pool->idx + i) % n;
		if (en_mullvad_upstream_available(&pool->upstreams[pos], now_sec)) {
			pool->idx = (pos + 1) % n;
			return &pool->upstreams[pos];
		}
	}
	/* All down: fall back to current slot (probe may be lagging recovery). */
	return &pool->upstreams[pool->idx % n];
}

bool en_mullvad_upstream_probe(en_mullvad_upstream *up, int timeout_ms, double now_sec) {
	if (!up || !up->has_addr) return false;
	int fd = en_tcp_connect(up->addr, up->port, 0, 0, timeout_ms > 0 ? timeout_ms : EN_POOL_HEALTH_TIMEOUT);
	if (fd >= 0) {
		close(fd);
		up->healthy = true;
		return true;
	}
	en_mullvad_upstream_mark_down(up, now_sec);
	return false;
}

void en_mullvad_pool_handle_conn(en_mullvad_pool *pool, int client_fd) {
	if (client_fd < 0 || !pool) return;

	uint8_t greet[2];
	if (en_read_exact(client_fd, greet, 2, EN_HANDSHAKE_TIMEOUT_MS) < 0) {
		close(client_fd);
		return;
	}
	uint8_t ver = greet[0];
	uint8_t nmeth = greet[1];
	uint8_t methods[255];
	if (nmeth > 0 && en_read_exact(client_fd, methods, nmeth, EN_HANDSHAKE_TIMEOUT_MS) < 0) {
		close(client_fd);
		return;
	}
	if (ver != 0x05) {
		close(client_fd);
		return;
	}
	bool has_noauth = false;
	for (uint8_t i = 0; i < nmeth; i++) {
		if (methods[i] == 0x00) has_noauth = true;
	}
	if (!has_noauth) {
		static const uint8_t rej[2] = {0x05, 0xff};
		(void)en_write_all(client_fd, rej, 2, EN_HANDSHAKE_TIMEOUT_MS);
		close(client_fd);
		return;
	}
	static const uint8_t ok0[2] = {0x05, 0x00};
	if (en_write_all(client_fd, ok0, 2, EN_HANDSHAKE_TIMEOUT_MS) < 0) {
		close(client_fd);
		return;
	}

	en_socks_req req;
	uint8_t rep_err = EN_SOCKS_REP_FAIL;
	if (en_socks_read_connect(client_fd, &req, &rep_err, EN_HANDSHAKE_TIMEOUT_MS) < 0) {
		if (rep_err == EN_SOCKS_REP_CMD || rep_err == EN_SOCKS_REP_ATYP) {
			(void)en_socks_send_reply(client_fd, rep_err, EN_HANDSHAKE_TIMEOUT_MS);
		}
		close(client_fd);
		return;
	}

	double now = en_now_monotonic();
	en_mullvad_upstream *up = en_mullvad_pool_next(pool, now);
	if (!up || !up->has_addr) {
		(void)en_socks_send_reply(client_fd, EN_SOCKS_REP_FAIL, EN_HANDSHAKE_TIMEOUT_MS);
		close(client_fd);
		return;
	}

	int remote_fd = en_tcp_connect(up->addr, up->port, 0, 0, EN_POOL_CONNECT_TIMEOUT);
	if (remote_fd < 0) {
		en_mullvad_upstream_mark_down(up, en_now_monotonic());
		(void)en_socks_send_reply(client_fd, EN_SOCKS_REP_REFUSED, EN_HANDSHAKE_TIMEOUT_MS);
		close(client_fd);
		return;
	}

	uint8_t remote_rep = EN_SOCKS_REP_FAIL;
	int rc = en_socks_client_connect_noauth(remote_fd, req.atyp, req.raw_addr, req.raw_addr_len, req.port_raw,
	                                        &remote_rep, EN_POOL_CONNECT_TIMEOUT);
	if (rc < 0) {
		(void)en_socks_send_reply(client_fd, remote_rep ? remote_rep : EN_SOCKS_REP_FAIL, EN_HANDSHAKE_TIMEOUT_MS);
		close(remote_fd);
		close(client_fd);
		return;
	}

	if (en_socks_send_reply(client_fd, EN_SOCKS_REP_OK, EN_HANDSHAKE_TIMEOUT_MS) == 0) {
		en_tcp_splice(client_fd, remote_fd);
	}
	close(remote_fd);
	close(client_fd);
}
