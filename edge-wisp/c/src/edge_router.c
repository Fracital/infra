/*
 * edge_router.c - Classifying SOCKS5 router, FamilyPins, NameGate, and config loader.
 */
#define _POSIX_C_SOURCE 200809L
#include "edgenetd.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void normalize_host(const char *host, char out[EN_MAX_HOST]) {
	size_t len = host ? strlen(host) : 0;
	if (len >= EN_MAX_HOST) len = EN_MAX_HOST - 1;
	for (size_t i = 0; i < len; i++) {
		out[i] = (char)tolower((unsigned char)host[i]);
	}
	while (len > 0 && out[len - 1] == '.') len--;
	out[len] = '\0';
}

static char *read_entire_file(const char *path, size_t *len_out) {
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	if (fseek(f, 0, SEEK_END) != 0) {
		fclose(f);
		return NULL;
	}
	long sz = ftell(f);
	if (sz < 0 || sz > 4 * 1024 * 1024) {
		fclose(f);
		return NULL;
	}
	rewind(f);
	char *buf = (char *)malloc((size_t)sz + 1);
	if (!buf) {
		fclose(f);
		return NULL;
	}
	size_t n = fread(buf, 1, (size_t)sz, f);
	fclose(f);
	buf[n] = '\0';
	if (len_out) *len_out = n;
	return buf;
}

/* ---- Classifier ----------------------------------------------------------------------------- */

void en_classifier_init(en_classifier *clf, size_t max_entries) {
	memset(clf, 0, sizeof(*clf));
	if (max_entries == 0) max_entries = 1024;
	clf->cap = max_entries;
	clf->entries = (en_classifier_entry *)calloc(clf->cap, sizeof(en_classifier_entry));
}

void en_classifier_free(en_classifier *clf) {
	if (!clf) return;
	free(clf->entries);
	memset(clf, 0, sizeof(*clf));
}

void en_classifier_put(en_classifier *clf, const char *host, en_verdict v, double now_sec, double ttl_sec) {
	if (!clf || !clf->entries || !host) return;
	char norm[EN_MAX_HOST];
	normalize_host(host, norm);

	/* Update existing slot if present. */
	size_t free_slot = clf->cap;
	for (size_t i = 0; i < clf->cap; i++) {
		if (clf->entries[i].used && strcmp(clf->entries[i].host, norm) == 0) {
			clf->entries[i].verdict = v;
			clf->entries[i].expires_at = now_sec + ttl_sec;
			return;
		}
		if (!clf->entries[i].used && free_slot == clf->cap) {
			free_slot = i;
		}
	}
	/* Cache full: clear just like edge-router.py. */
	if (free_slot == clf->cap) {
		memset(clf->entries, 0, clf->cap * sizeof(en_classifier_entry));
		clf->count = 0;
		free_slot = 0;
	}
	en_classifier_entry *e = &clf->entries[free_slot];
	snprintf(e->host, sizeof(e->host), "%s", norm);
	e->verdict = v;
	e->expires_at = now_sec + ttl_sec;
	e->used = true;
	clf->count++;
}

en_verdict en_classifier_verdict(en_classifier *clf, const char *host, double now_sec) {
	if (!clf || !host) return EN_VERDICT_CLEAN;
	char norm[EN_MAX_HOST];
	normalize_host(host, norm);

	if (clf->entries) {
		for (size_t i = 0; i < clf->cap; i++) {
			if (clf->entries[i].used && strcmp(clf->entries[i].host, norm) == 0) {
				if (clf->entries[i].expires_at > now_sec) {
					return clf->entries[i].verdict;
				}
				break;
			}
		}
	}

	bool is_err = false;
	en_verdict v = EN_VERDICT_CLEAN;
	if (clf->custom_fn) {
		v = clf->custom_fn(norm, clf->custom_ud, &is_err);
	} else {
		/* Without an external DoH TLS transport hooked in, fail open as CLEAN. */
		is_err = true;
		v = EN_VERDICT_CLEAN;
	}
	double ttl = is_err ? EN_NEGATIVE_TTL_SEC : EN_VERDICT_TTL_SEC;
	en_classifier_put(clf, norm, v, now_sec, ttl);
	return v;
}

/* ---- FamilyPins ----------------------------------------------------------------------------- */

void en_pins_init(en_family_pins *pins, size_t max_entries) {
	memset(pins, 0, sizeof(*pins));
	if (max_entries == 0) max_entries = 1024;
	pins->cap = max_entries;
	pins->entries = (en_pin_entry *)calloc(pins->cap, sizeof(en_pin_entry));
	pins->next_seq = 1;
}

void en_pins_free(en_family_pins *pins) {
	if (!pins) return;
	free(pins->entries);
	memset(pins, 0, sizeof(*pins));
}

static en_pin_entry *pins_find(en_family_pins *pins, const char *norm) {
	if (!pins || !pins->entries) return NULL;
	for (size_t i = 0; i < pins->cap; i++) {
		if (pins->entries[i].used && strcmp(pins->entries[i].host, norm) == 0) {
			return &pins->entries[i];
		}
	}
	return NULL;
}

bool en_pins_hides_v6(en_family_pins *pins, const char *host, double now_sec) {
	if (!pins || !host) return false;
	char norm[EN_MAX_HOST];
	normalize_host(host, norm);
	en_pin_entry *e = pins_find(pins, norm);
	if (!e) return false;
	if (now_sec - e->pinned_at >= EN_PIN_TTL_SEC) {
		e->used = false;
		if (pins->count > 0) pins->count--;
		return false;
	}
	return true;
}

bool en_pins_v4_first(en_family_pins *pins, const char *host, double now_sec) {
	if (!pins || !host) return false;
	char norm[EN_MAX_HOST];
	normalize_host(host, norm);
	en_pin_entry *e = pins_find(pins, norm);
	if (!e) return false;
	if (now_sec < e->retry_at) return true;
	e->retry_at = now_sec + (double)EN_CONNECT_TIMEOUT_MS / 1000.0;
	return false;
}

void en_pins_landed(en_family_pins *pins, const char *host, int family, bool tried_v6, bool fell_back, double now_sec) {
	(void)fell_back;
	if (!pins || !pins->entries || !host) return;
	char norm[EN_MAX_HOST];
	normalize_host(host, norm);

	en_pin_entry *was = pins_find(pins, norm);
	double prev_retry = was ? was->retry_at : 0.0;
	bool had_was = (was != NULL);
	if (was) {
		was->used = false;
		if (pins->count > 0) pins->count--;
	}
	if (family != AF_INET) {
		return;
	}

	/* Evict oldest if full */
	size_t slot = pins->cap;
	if (pins->count >= pins->cap) {
		uint64_t oldest_seq = UINT64_MAX;
		for (size_t i = 0; i < pins->cap; i++) {
			if (pins->entries[i].used && pins->entries[i].seq < oldest_seq) {
				oldest_seq = pins->entries[i].seq;
				slot = i;
			}
		}
		if (slot < pins->cap) {
			pins->entries[slot].used = false;
			if (pins->count > 0) pins->count--;
		}
	}
	if (slot == pins->cap) {
		for (size_t i = 0; i < pins->cap; i++) {
			if (!pins->entries[i].used) {
				slot = i;
				break;
			}
		}
	}
	if (slot == pins->cap) return;

	en_pin_entry *e = &pins->entries[slot];
	snprintf(e->host, sizeof(e->host), "%s", norm);
	e->pinned_at = now_sec;
	e->retry_at = (!had_was || tried_v6) ? (now_sec + EN_PIN_RETRY_SEC) : prev_retry;
	e->seq = pins->next_seq++;
	e->used = true;
	pins->count++;
}

/* ---- Config Loader -------------------------------------------------------------------------- */

static bool parse_dns_upstream(const char *entry, char host_out[64], uint16_t *port_out) {
	if (!entry || !entry[0]) return false;
	*port_out = 53;
	if (entry[0] == '[') {
		const char *rb = strchr(entry, ']');
		if (!rb || rb == entry + 1) return false;
		size_t hlen = (size_t)(rb - (entry + 1));
		if (hlen >= 64) return false;
		memcpy(host_out, entry + 1, hlen);
		host_out[hlen] = '\0';
		if (rb[1] == ':') {
			long p = strtol(rb + 2, NULL, 10);
			if (p <= 0 || p >= 65536) return false;
			*port_out = (uint16_t)p;
		}
		return true;
	}
	const char *c1 = strchr(entry, ':');
	const char *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
	if (c1 && !c2) {
		size_t hlen = (size_t)(c1 - entry);
		if (hlen == 0 || hlen >= 64) return false;
		memcpy(host_out, entry, hlen);
		host_out[hlen] = '\0';
		long p = strtol(c1 + 1, NULL, 10);
		if (p <= 0 || p >= 65536) return false;
		*port_out = (uint16_t)p;
		return true;
	}
	if (strlen(entry) >= 64) return false;
	snprintf(host_out, 64, "%s", entry);
	return true;
}

bool en_edge_router_load_config(const char *json_str, size_t len, en_edge_router_cfg *cfg, char *err, size_t err_cap) {
	memset(cfg, 0, sizeof(*cfg));
	if (err && err_cap) err[0] = '\0';

	en_json *root = en_json_parse(json_str, len, err, err_cap);
	if (!root || root->type != EN_JSON_OBJECT) {
		en_json_free(root);
		if (err && err_cap && !err[0]) snprintf(err, err_cap, "config root must be JSON object");
		return false;
	}

	const char *doh_a = en_json_str(en_json_get(root, "doh_adult"));
	const char *doh_s = en_json_str(en_json_get(root, "doh_shady"));
	const char *doh_p = en_json_str(en_json_get(root, "doh_plain"));
	const char *rhost = en_json_str(en_json_get(root, "relay_host"));
	const char *ruser = en_json_str(en_json_get(root, "relay_user"));
	const char *rpass = en_json_str(en_json_get(root, "relay_pass"));
	int64_t rport = 0;

	if (!doh_a || !doh_s || !doh_p || !rhost || !ruser || !rpass || !en_json_is_int(en_json_get(root, "relay_port"), &rport) ||
	    rport <= 0 || rport >= 65536) {
		en_json_free(root);
		if (err && err_cap) snprintf(err, err_cap, "missing required edge-router.json key");
		return false;
	}

	snprintf(cfg->doh_adult, sizeof(cfg->doh_adult), "%s", doh_a);
	snprintf(cfg->doh_shady, sizeof(cfg->doh_shady), "%s", doh_s);
	snprintf(cfg->doh_plain, sizeof(cfg->doh_plain), "%s", doh_p);
	snprintf(cfg->relay_host, sizeof(cfg->relay_host), "%s", rhost);
	cfg->relay_port = (uint16_t)rport;
	snprintf(cfg->relay_user, sizeof(cfg->relay_user), "%s", ruser);
	snprintf(cfg->relay_pass, sizeof(cfg->relay_pass), "%s", rpass);

	bool fb = false;
	if (en_json_is_bool(en_json_get(root, "warp_fallback_direct"), &fb)) {
		cfg->warp_fallback_direct = fb;
	}

	/* warp_proxy */
	const en_json *jwp = en_json_get(root, "warp_proxy");
	if (jwp && jwp->type != EN_JSON_NULL) {
		const char *wp = en_json_str(jwp);
		if (!wp) {
			en_json_free(root);
			if (err && err_cap) snprintf(err, err_cap, "warp_proxy must be string");
			return false;
		}
		if (wp[0] != '\0') {
			if (!en_warp_endpoint_parse(wp, cfg->warp_proxy_host, &cfg->warp_proxy_port)) {
				en_json_free(root);
				if (err && err_cap) snprintf(err, err_cap, "warp_proxy must be loopback host:port");
				return false;
			}
			cfg->has_warp_proxy = true;
		}
	}

	/* warp_bypass */
	if (!en_warp_bypass_load(en_json_get(root, "warp_bypass"), &cfg->warp_bypass, err, err_cap)) {
		en_json_free(root);
		return false;
	}

	/* warp_tunnels */
	if (!en_warp_tunnels_load(en_json_get(root, "warp_tunnels"), &cfg->warp_kernel, err, err_cap)) {
		en_json_free(root);
		return false;
	}
	if (cfg->warp_kernel.count > 0) {
		cfg->has_warp_kernel = true;
	}

	if (cfg->has_warp_kernel && cfg->has_warp_proxy) {
		en_json_free(root);
		if (err && err_cap) snprintf(err, err_cap, "warp_proxy and warp_tunnels cannot both be set");
		return false;
	}

	if (cfg->has_warp_kernel) {
		const en_json *jp4 = en_json_get(root, "warp_probe_v4");
		if (jp4 && jp4->type != EN_JSON_NULL) {
			const char *s = en_json_str(jp4);
			struct in_addr a4;
			if (!s || inet_pton(AF_INET, s, &a4) != 1) {
				en_json_free(root);
				if (err && err_cap) snprintf(err, err_cap, "warp_probe_v4 must be IPv4");
				return false;
			}
			snprintf(cfg->warp_kernel.probe_v4, sizeof(cfg->warp_kernel.probe_v4), "%s", s);
		}
		const en_json *jp6 = en_json_get(root, "warp_probe_v6");
		if (jp6 && jp6->type != EN_JSON_NULL) {
			const char *s = en_json_str(jp6);
			struct in6_addr a6;
			if (!s || inet_pton(AF_INET6, s, &a6) != 1) {
				en_json_free(root);
				if (err && err_cap) snprintf(err, err_cap, "warp_probe_v6 must be IPv6");
				return false;
			}
			snprintf(cfg->warp_kernel.probe_v6, sizeof(cfg->warp_kernel.probe_v6), "%s", s);
		}
		const en_json *jws = en_json_get(root, "warp_state");
		if (jws) {
			if (jws->type == EN_JSON_NULL) {
				cfg->warp_kernel.state_path[0] = '\0';
			} else {
				const char *s = en_json_str(jws);
				if (!s) {
					en_json_free(root);
					if (err && err_cap) snprintf(err, err_cap, "warp_state must be string");
					return false;
				}
				snprintf(cfg->warp_kernel.state_path, sizeof(cfg->warp_kernel.state_path), "%s", s);
			}
		}
		const en_json *jst = en_json_get(root, "warp_slow_targets");
		if (jst && jst->type != EN_JSON_NULL) {
			if (jst->type != EN_JSON_ARRAY) {
				en_json_free(root);
				if (err && err_cap) snprintf(err, err_cap, "warp_slow_targets must be a list");
				return false;
			}
			for (size_t i = 0; i < jst->v.arr.count; i++) {
				const char *h = en_json_str(jst->v.arr.items[i]);
				if (!h || !en_slow_target_valid(h)) {
					en_json_free(root);
					if (err && err_cap) snprintf(err, err_cap, "invalid warp_slow_targets entry");
					return false;
				}
				char low[EN_MAX_HOST];
				size_t hl = strlen(h);
				if (hl >= sizeof(low)) hl = sizeof(low) - 1;
				for (size_t k = 0; k < hl; k++) low[k] = (char)tolower((unsigned char)h[k]);
				low[hl] = '\0';
				bool dup = false;
				for (size_t k = 0; k < cfg->warp_kernel.slow_target_count; k++) {
					if (strcmp(cfg->warp_kernel.slow_targets[k], low) == 0) {
						dup = true;
						break;
					}
				}
				if (!dup && cfg->warp_kernel.slow_target_count < EN_MAX_SLOW_TARGETS) {
					snprintf(cfg->warp_kernel.slow_targets[cfg->warp_kernel.slow_target_count++], EN_MAX_HOST, "%s",
					         low);
				}
			}
		}
	}

	int64_t dp = 0;
	if (en_json_is_int(en_json_get(root, "dns_port"), &dp) && dp > 0 && dp < 65536) {
		cfg->dns_port = (uint16_t)dp;
	}
	bool ga = false;
	if (en_json_is_bool(en_json_get(root, "gate_adult"), &ga)) {
		cfg->gate_adult = ga;
	}

	const en_json *jdu = en_json_get(root, "dns_upstreams");
	if (jdu && jdu->type == EN_JSON_ARRAY && jdu->v.arr.count > 0) {
		for (size_t i = 0; i < jdu->v.arr.count && cfg->dns_upstream_count < EN_MAX_DNS_UPSTREAMS; i++) {
			const char *u = en_json_str(jdu->v.arr.items[i]);
			if (u && parse_dns_upstream(u, cfg->dns_upstreams[cfg->dns_upstream_count],
			                            &cfg->dns_upstream_ports[cfg->dns_upstream_count])) {
				cfg->dns_upstream_count++;
			}
		}
	} else {
		snprintf(cfg->dns_upstreams[0], 64, "1.1.1.1");
		cfg->dns_upstream_ports[0] = 53;
		snprintf(cfg->dns_upstreams[1], 64, "1.0.0.1");
		cfg->dns_upstream_ports[1] = 53;
		cfg->dns_upstream_count = 2;
	}

	en_json_free(root);
	return true;
}

bool en_edge_router_load_file(const char *path, en_edge_router_cfg *cfg, char *err, size_t err_cap) {
	size_t len = 0;
	char *data = read_entire_file(path, &len);
	if (!data) {
		if (err && err_cap) snprintf(err, err_cap, "cannot read %s", path ? path : "(null)");
		return false;
	}
	bool ok = en_edge_router_load_config(data, len, cfg, err, err_cap);
	free(data);
	return ok;
}

/* ---- NameGate ------------------------------------------------------------------------------- */

size_t en_namegate_handle_query(en_classifier *clf, en_family_pins *pins, const en_edge_router_cfg *cfg,
                                const uint8_t *query, size_t qlen, uint8_t *resp_out, size_t resp_cap, double now_sec,
                                bool *handled_locally) {
	if (handled_locally) *handled_locally = false;
	if (!cfg || !query || !resp_out) return 0;

	en_dns_question_t q;
	if (!en_dns_parse_question(query, qlen, &q)) return 0;

	if (q.qtype == 1 || q.qtype == 28) {
		en_verdict v = en_classifier_verdict(clf, q.name, now_sec);
		bool routed = (v == EN_VERDICT_SHADY) || (cfg->gate_adult && v == EN_VERDICT_ADULT);
		if (routed) {
			uint8_t sink_addr[16];
			uint16_t sink_rtype = 0;
			size_t sink_len = 0;
			struct in_addr a4;
			struct in6_addr a6;
			if (inet_pton(AF_INET, cfg->relay_host, &a4) == 1) {
				memcpy(sink_addr, &a4, 4);
				sink_rtype = 1;
				sink_len = 4;
			} else if (inet_pton(AF_INET6, cfg->relay_host, &a6) == 1) {
				memcpy(sink_addr, &a6, 16);
				sink_rtype = 28;
				sink_len = 16;
			} else {
				return 0;
			}
			if (handled_locally) *handled_locally = true;
			return en_dns_build_sink_answer(query, qlen, q.qend, q.qtype, sink_rtype, sink_addr, sink_len, resp_out,
			                                resp_cap);
		}
	}
	if (q.qtype == 28 && pins && en_pins_hides_v6(pins, q.name, now_sec)) {
		if (handled_locally) *handled_locally = true;
		return en_dns_build_answer(query, qlen, q.qend, NULL, 0, resp_out, resp_cap);
	}
	return 0;
}

/* ---- Clean connect + SOCKS5 handler --------------------------------------------------------- */

static int open_clean(const en_edge_router_cfg *cfg, const char *ip, uint16_t port, int family, const char *key,
                      bool bypass, int timeout_ms) {
	if (bypass) {
		return en_tcp_connect(ip, port, family, 0, timeout_ms);
	}
	if (cfg->has_warp_kernel) {
		int fam_idx = (family == AF_INET6) ? 1 : 0;
		const en_warp_tunnel *t = en_warp_pick(&cfg->warp_kernel, key ? key : ip, fam_idx);
		if (t) {
			return en_tcp_connect(ip, port, family, t->mark, timeout_ms);
		}
		if (!cfg->warp_fallback_direct) {
			return -ENETUNREACH;
		}
		return en_tcp_connect(ip, port, family, 0, timeout_ms);
	}
	if (cfg->has_warp_proxy) {
		int wfd = en_tcp_connect(cfg->warp_proxy_host, cfg->warp_proxy_port, 0, 0, timeout_ms);
		if (wfd < 0) {
			if (!cfg->warp_fallback_direct) return wfd;
			return en_tcp_connect(ip, port, family, 0, timeout_ms);
		}
		uint8_t raw[16];
		uint8_t atyp = (family == AF_INET6) ? EN_SOCKS_ATYP_IPV6 : EN_SOCKS_ATYP_IPV4;
		size_t rlen = (family == AF_INET6) ? 16 : 4;
		if (inet_pton(family, ip, raw) != 1) {
			close(wfd);
			return -EINVAL;
		}
		uint8_t port_raw[2] = {(uint8_t)(port >> 8), (uint8_t)(port & 0xffu)};
		if (en_socks_client_connect_noauth(wfd, atyp, raw, rlen, port_raw, NULL, timeout_ms) < 0) {
			close(wfd);
			return -ECONNREFUSED;
		}
		return wfd;
	}
	return en_tcp_connect(ip, port, family, 0, timeout_ms);
}

static int dial_clean_host(const en_edge_router_cfg *cfg, en_family_pins *pins, const char *host, uint16_t port,
                           const char *client, bool *no_public_out) {
	*no_public_out = false;
	struct addrinfo hints;
	memset(&hints, 0, sizeof(hints));
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_family = AF_UNSPEC;

	char pstr[16];
	snprintf(pstr, sizeof(pstr), "%u", (unsigned)port);
	struct addrinfo *res = NULL;
	if (getaddrinfo(host, pstr, &hints, &res) != 0 || !res) {
		return -EHOSTUNREACH;
	}

	typedef struct cand_addr {
		int family;
		char ip[64];
	} cand_addr;
	cand_addr cands[32];
	size_t ncand = 0;

	for (struct addrinfo *ai = res; ai && ncand < 32; ai = ai->ai_next) {
		char ip[64];
		if (ai->ai_family == AF_INET) {
			const struct sockaddr_in *s4 = (const struct sockaddr_in *)ai->ai_addr;
			if (!inet_ntop(AF_INET, &s4->sin_addr, ip, sizeof(ip))) continue;
		} else if (ai->ai_family == AF_INET6) {
			const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)ai->ai_addr;
			if (!inet_ntop(AF_INET6, &s6->sin6_addr, ip, sizeof(ip))) continue;
		} else {
			continue;
		}
		if (!en_public_address(ip)) continue;
		cands[ncand].family = ai->ai_family;
		snprintf(cands[ncand].ip, sizeof(cands[ncand].ip), "%s", ip);
		ncand++;
	}
	freeaddrinfo(res);

	if (ncand == 0) {
		*no_public_out = true;
		return -EACCES;
	}

	double now = en_now_monotonic();
	bool v4_first = pins ? en_pins_v4_first(pins, host, now) : false;
	if (v4_first) {
		cand_addr ordered[32];
		size_t o = 0;
		for (size_t i = 0; i < ncand; i++) {
			if (cands[i].family == AF_INET) ordered[o++] = cands[i];
		}
		for (size_t i = 0; i < ncand; i++) {
			if (cands[i].family != AF_INET) ordered[o++] = cands[i];
		}
		memcpy(cands, ordered, ncand * sizeof(cand_addr));
	}

	char skey[EN_MAX_HOST];
	char wkey[EN_MAX_HOST + 32];
	en_site_key(host, skey, sizeof(skey));
	en_warp_key(client, skey, wkey, sizeof(wkey));
	bool bypass = en_bypasses_warp(&cfg->warp_bypass, host);

	double deadline = now + (double)EN_CONNECT_TIMEOUT_MS / 1000.0;
	double v6_until = now + (double)EN_V6_WAIT_MS / 1000.0;
	bool v6_failed = false;

	for (size_t i = 0; i < ncand; i++) {
		double tnow = en_now_monotonic();
		double rem_ms = (deadline - tnow) * 1000.0;
		if (rem_ms <= 0.0) break;

		bool has_later_v4 = false;
		if (cands[i].family == AF_INET6) {
			for (size_t j = i + 1; j < ncand; j++) {
				if (cands[j].family == AF_INET) {
					has_later_v4 = true;
					break;
				}
			}
		}
		int wait_ms = (int)rem_ms;
		if (has_later_v4) {
			double v6_rem = (v6_until - tnow) * 1000.0;
			if (v6_rem <= 0.0) continue;
			if (v6_rem < (double)wait_ms) wait_ms = (int)v6_rem;
		}
		int fd = open_clean(cfg, cands[i].ip, port, cands[i].family, wkey, bypass, wait_ms);
		if (fd >= 0) {
			if (pins) en_pins_landed(pins, host, cands[i].family, !v4_first, v6_failed, en_now_monotonic());
			return fd;
		}
		if (cands[i].family == AF_INET6) v6_failed = true;
	}
	return -EHOSTUNREACH;
}

void en_edge_router_handle_conn(const en_edge_router_cfg *cfg, en_classifier *clf, en_family_pins *pins,
                                int client_fd) {
	if (client_fd < 0) return;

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

	bool has_noauth = false;
	bool has_userpass = false;
	for (uint8_t i = 0; i < nmeth; i++) {
		if (methods[i] == 0x00) has_noauth = true;
		if (methods[i] == 0x02) has_userpass = true;
	}

	if (ver != 0x05 || (!has_noauth && !has_userpass)) {
		static const uint8_t rej[2] = {0x05, 0xff};
		(void)en_write_all(client_fd, rej, 2, EN_HANDSHAKE_TIMEOUT_MS);
		close(client_fd);
		return;
	}

	char client_key[17] = {0};
	if (has_userpass) {
		static const uint8_t m2[2] = {0x05, 0x02};
		if (en_write_all(client_fd, m2, 2, EN_HANDSHAKE_TIMEOUT_MS) < 0) {
			close(client_fd);
			return;
		}
		uint8_t ah[2];
		if (en_read_exact(client_fd, ah, 2, EN_HANDSHAKE_TIMEOUT_MS) < 0) {
			close(client_fd);
			return;
		}
		uint8_t uname[255];
		if (ah[1] > 0 && en_read_exact(client_fd, uname, ah[1], EN_HANDSHAKE_TIMEOUT_MS) < 0) {
			close(client_fd);
			return;
		}
		uint8_t plen = 0;
		if (en_read_exact(client_fd, &plen, 1, EN_HANDSHAKE_TIMEOUT_MS) < 0) {
			close(client_fd);
			return;
		}
		uint8_t pw[255];
		if (plen > 0 && en_read_exact(client_fd, pw, plen, EN_HANDSHAKE_TIMEOUT_MS) < 0) {
			close(client_fd);
			return;
		}
		if (ah[0] != 0x01) {
			static const uint8_t bad[2] = {0x01, 0x01};
			(void)en_write_all(client_fd, bad, 2, EN_HANDSHAKE_TIMEOUT_MS);
			close(client_fd);
			return;
		}
		static const uint8_t ok[2] = {0x01, 0x00};
		if (en_write_all(client_fd, ok, 2, EN_HANDSHAKE_TIMEOUT_MS) < 0) {
			close(client_fd);
			return;
		}
		(void)en_client_key_valid(uname, ah[1], client_key);
	} else {
		static const uint8_t m0[2] = {0x05, 0x00};
		if (en_write_all(client_fd, m0, 2, EN_HANDSHAKE_TIMEOUT_MS) < 0) {
			close(client_fd);
			return;
		}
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

	if (req.atyp != EN_SOCKS_ATYP_DOMAIN && !en_public_address(req.host)) {
		(void)en_socks_send_reply(client_fd, EN_SOCKS_REP_NOT_ALLOWED, EN_HANDSHAKE_TIMEOUT_MS);
		close(client_fd);
		return;
	}

	en_verdict verdict = EN_VERDICT_CLEAN;
	if (req.atyp == EN_SOCKS_ATYP_DOMAIN && clf) {
		verdict = en_classifier_verdict(clf, req.host, en_now_monotonic());
	}
	if (verdict == EN_VERDICT_ADULT) {
		(void)en_socks_send_reply(client_fd, EN_SOCKS_REP_NOT_ALLOWED, EN_HANDSHAKE_TIMEOUT_MS);
		close(client_fd);
		return;
	}

	int remote_fd = -1;
	bool no_public = false;
	if (verdict == EN_VERDICT_SHADY) {
		remote_fd = en_tcp_connect(cfg->relay_host, cfg->relay_port, 0, 0, EN_RELAY_TIMEOUT_MS);
		if (remote_fd >= 0) {
			if (en_socks_client_connect_auth(remote_fd, cfg->relay_user, cfg->relay_pass, req.atyp, req.raw_addr,
			                                 req.raw_addr_len, req.port_raw, NULL, EN_RELAY_TIMEOUT_MS) < 0) {
				close(remote_fd);
				remote_fd = -1;
			}
		}
	} else if (req.atyp == EN_SOCKS_ATYP_DOMAIN) {
		remote_fd = dial_clean_host(cfg, pins, req.host, req.port, client_key[0] ? client_key : NULL, &no_public);
	} else {
		int family = (req.atyp == EN_SOCKS_ATYP_IPV6) ? AF_INET6 : AF_INET;
		char wkey[EN_MAX_HOST + 32];
		en_warp_key(client_key[0] ? client_key : NULL, req.host, wkey, sizeof(wkey));
		remote_fd = open_clean(cfg, req.host, req.port, family, wkey, false, EN_CONNECT_TIMEOUT_MS);
	}

	if (no_public) {
		(void)en_socks_send_reply(client_fd, EN_SOCKS_REP_NOT_ALLOWED, EN_HANDSHAKE_TIMEOUT_MS);
		close(client_fd);
		return;
	}
	if (remote_fd < 0) {
		(void)en_socks_send_reply(client_fd, EN_SOCKS_REP_UNREACH, EN_HANDSHAKE_TIMEOUT_MS);
		close(client_fd);
		return;
	}

	if (en_socks_send_reply(client_fd, EN_SOCKS_REP_OK, EN_HANDSHAKE_TIMEOUT_MS) == 0) {
		en_tcp_splice(client_fd, remote_fd);
	}
	close(remote_fd);
	close(client_fd);
}
