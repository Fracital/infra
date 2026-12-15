/*
 * hw_module.c - holyWisp First-Party App Integration ABI (v1) adapter for edgenetd.
 *
 * Exports: const hw_app_module *hw_app_module_v1(void);
 */
#include "edgenetd.h"
#include "holywisp/app.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct en_hw_state {
	pthread_mutex_t mu;
	char cfg_path[256];
	bool has_router_cfg;
	en_edge_router_cfg router_cfg;
	en_classifier clf;
	en_family_pins pins;
	en_mullvad_pool pool;
	const hw_app_host_ctx *host;
} en_hw_state;

static int set_json_resp(hw_app_http_resp *resp, int status, const char *json) {
	if (!resp || !json) return -1;
	size_t len = strlen(json);
	if (len > resp->body_cap) {
		uint8_t *nb = (uint8_t *)realloc(resp->body, len + 1);
		if (!nb) return -1;
		resp->body = nb;
		resp->body_cap = len + 1;
	}
	memcpy(resp->body, json, len);
	resp->body[len] = '\0';
	resp->body_len = len;
	resp->status = status;
	snprintf(resp->content_type, sizeof(resp->content_type), "application/json");
	return 1;
}

static const char *verdict_name(en_verdict v) {
	switch (v) {
	case EN_VERDICT_ADULT:
		return "adult";
	case EN_VERDICT_SHADY:
		return "shady";
	default:
		return "clean";
	}
}

static bool query_param(const char *query, const char *key, char *out, size_t cap) {
	if (!query || !key || !out || cap == 0) return false;
	size_t klen = strlen(key);
	const char *p = query;
	while (*p) {
		const char *amp = strchr(p, '&');
		size_t seg_len = amp ? (size_t)(amp - p) : strlen(p);
		if (seg_len > klen && memcmp(p, key, klen) == 0 && p[klen] == '=') {
			size_t vlen = seg_len - klen - 1;
			if (vlen >= cap) vlen = cap - 1;
			memcpy(out, p + klen + 1, vlen);
			out[vlen] = '\0';
			return true;
		}
		if (!amp) break;
		p = amp + 1;
	}
	return false;
}

static void *hw_edgenetd_init(const hw_app_host_ctx *host, char *err, size_t err_cap) {
	if (!host || host->abi_version != HW_APP_ABI_VERSION) {
		if (err && err_cap) snprintf(err, err_cap, "ABI version mismatch");
		return NULL;
	}
	en_hw_state *st = (en_hw_state *)calloc(1, sizeof(*st));
	if (!st) {
		if (err && err_cap) snprintf(err, err_cap, "out of memory");
		return NULL;
	}
	pthread_mutex_init(&st->mu, NULL);
	st->host = host;
	en_classifier_init(&st->clf, 4096);
	en_pins_init(&st->pins, 2048);
	en_mullvad_pool_init(&st->pool);

	if (host->arg && host->arg[0]) {
		snprintf(st->cfg_path, sizeof(st->cfg_path), "%s", host->arg);
		if (en_edge_router_load_file(st->cfg_path, &st->router_cfg, err, err_cap)) {
			st->has_router_cfg = true;
		} else {
			/* Try loading as mullvad-pool.json if not edge-router.json. */
			if (!en_mullvad_pool_load_file(st->cfg_path, &st->pool, err, err_cap)) {
				en_classifier_free(&st->clf);
				en_pins_free(&st->pins);
				pthread_mutex_destroy(&st->mu);
				free(st);
				return NULL;
			}
			if (err && err_cap) err[0] = '\0';
		}
	}
	return st;
}

static int hw_edgenetd_on_http(void *state, const hw_app_http_req *req, hw_app_http_resp *resp) {
	if (!state || !req || !req->path || !resp) return 0;
	en_hw_state *st = (en_hw_state *)state;

	if (strcmp(req->path, "/_netd/health") == 0) {
		char buf[256];
		pthread_mutex_lock(&st->mu);
		size_t ntun = st->has_router_cfg && st->router_cfg.has_warp_kernel ? st->router_cfg.warp_kernel.count : 0;
		size_t npool = st->pool.count;
		pthread_mutex_unlock(&st->mu);
		snprintf(buf, sizeof(buf), "{\"ok\":true,\"module\":\"edgenetd\",\"tunnels\":%zu,\"pool_upstreams\":%zu}",
		         ntun, npool);
		return set_json_resp(resp, 200, buf);
	}

	if (strcmp(req->path, "/_netd/warp") == 0) {
		char buf[4096];
		size_t pos = 0;
		pthread_mutex_lock(&st->mu);
		pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "{\"v4\":[");
		if (st->has_router_cfg && st->router_cfg.has_warp_kernel) {
			size_t idx[EN_MAX_TUNNELS];
			size_t n4 = en_warp_healthy(&st->router_cfg.warp_kernel, 0, idx, EN_MAX_TUNNELS);
			for (size_t i = 0; i < n4 && pos + 64 < sizeof(buf); i++) {
				const en_warp_tunnel *t = &st->router_cfg.warp_kernel.tunnels[idx[i]];
				pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "%s{\"name\":\"%s\",\"mark\":%u}",
				                        i ? "," : "", t->name, t->mark);
			}
			pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "],\"v6\":[");
			size_t n6 = en_warp_healthy(&st->router_cfg.warp_kernel, 1, idx, EN_MAX_TUNNELS);
			for (size_t i = 0; i < n6 && pos + 64 < sizeof(buf); i++) {
				const en_warp_tunnel *t = &st->router_cfg.warp_kernel.tunnels[idx[i]];
				pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "%s{\"name\":\"%s\",\"mark\":%u}",
				                        i ? "," : "", t->name, t->mark);
			}
		} else {
			pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "],\"v6\":[");
		}
		pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "]}");
		pthread_mutex_unlock(&st->mu);
		return set_json_resp(resp, 200, buf);
	}

	if (strcmp(req->path, "/_netd/pool") == 0) {
		char buf[4096];
		size_t pos = 0;
		double now = en_now_monotonic();
		pthread_mutex_lock(&st->mu);
		pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "{\"count\":%zu,\"upstreams\":[", st->pool.count);
		for (size_t i = 0; i < st->pool.count && pos + 160 < sizeof(buf); i++) {
			const en_mullvad_upstream *u = &st->pool.upstreams[i];
			bool avail = en_mullvad_upstream_available(u, now);
			pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos,
			                        "%s{\"name\":\"%s\",\"city\":\"%s\",\"port\":%u,\"available\":%s}",
			                        i ? "," : "", u->name, u->city, (unsigned)u->port, avail ? "true" : "false");
		}
		pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "]}");
		pthread_mutex_unlock(&st->mu);
		return set_json_resp(resp, 200, buf);
	}

	if (strcmp(req->path, "/_netd/classify") == 0) {
		char host[EN_MAX_HOST] = {0};
		if (!query_param(req->query, "host", host, sizeof(host)) || !host[0]) {
			return set_json_resp(resp, 400, "{\"error\":\"missing host query parameter\"}");
		}
		char skey[EN_MAX_HOST];
		en_site_key(host, skey, sizeof(skey));
		bool pub = en_public_address(host);
		pthread_mutex_lock(&st->mu);
		en_verdict v = en_classifier_verdict(&st->clf, host, en_now_monotonic());
		pthread_mutex_unlock(&st->mu);
		char buf[640];
		snprintf(buf, sizeof(buf), "{\"host\":\"%s\",\"verdict\":\"%s\",\"site_key\":\"%s\",\"public_ip\":%s}",
		         host, verdict_name(v), skey, pub ? "true" : "false");
		return set_json_resp(resp, 200, buf);
	}

	return 0;
}

static int hw_edgenetd_allow_domain(void *state, const char *domain) {
	if (!state || !domain || !domain[0]) return -1;
	en_hw_state *st = (en_hw_state *)state;
	pthread_mutex_lock(&st->mu);
	en_verdict v = en_classifier_verdict(&st->clf, domain, en_now_monotonic());
	pthread_mutex_unlock(&st->mu);
	return (v == EN_VERDICT_ADULT) ? 0 : -1;
}

static int hw_edgenetd_on_reload(void *state, char *err, size_t err_cap) {
	if (!state) return 0;
	en_hw_state *st = (en_hw_state *)state;
	if (!st->cfg_path[0]) return 0;
	pthread_mutex_lock(&st->mu);
	bool ok = true;
	if (st->has_router_cfg) {
		en_edge_router_cfg fresh;
		ok = en_edge_router_load_file(st->cfg_path, &fresh, err, err_cap);
		if (ok) st->router_cfg = fresh;
	} else {
		en_mullvad_pool fresh;
		ok = en_mullvad_pool_load_file(st->cfg_path, &fresh, err, err_cap);
		if (ok) st->pool = fresh;
	}
	pthread_mutex_unlock(&st->mu);
	return ok ? 0 : -1;
}

static void hw_edgenetd_destroy(void *state) {
	if (!state) return;
	en_hw_state *st = (en_hw_state *)state;
	en_classifier_free(&st->clf);
	en_pins_free(&st->pins);
	pthread_mutex_destroy(&st->mu);
	free(st);
}

static const hw_app_module EDGENETD_MODULE = {
	.abi_version = HW_APP_ABI_VERSION,
	.name = "edgenetd",
	.default_mounts = {"/_netd/"},
	.default_mount_count = 1,
	.init = hw_edgenetd_init,
	.on_http = hw_edgenetd_on_http,
	.on_ws = NULL,
	.allow_domain = hw_edgenetd_allow_domain,
	.on_reload = hw_edgenetd_on_reload,
	.destroy = hw_edgenetd_destroy,
};

const hw_app_module *hw_app_module_v1(void) {
	return &EDGENETD_MODULE;
}
