/*
 * warp.c - WARP kernel mode: site_key, rendezvous pick, slow-path tracking,
 *          warp_bypass, client_key, config validation, and atomic warp.json state.
 */
#define _POSIX_C_SOURCE 200809L
#include "edgenetd.h"

#include <ctype.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *const SLD_SUFFIXES[] = {
	"co", "com", "net", "org", "gov", "edu", "ac", "or", "ne", "go", "gob", "nic", "mil", "ltd", "plc"
};

static bool is_sld_suffix(const char *s, size_t len) {
	for (size_t i = 0; i < sizeof(SLD_SUFFIXES) / sizeof(SLD_SUFFIXES[0]); i++) {
		if (strlen(SLD_SUFFIXES[i]) == len && memcmp(SLD_SUFFIXES[i], s, len) == 0) {
			return true;
		}
	}
	return false;
}

void en_site_key(const char *host, char *out, size_t out_cap) {
	if (!out || out_cap == 0) return;
	out[0] = '\0';
	if (!host) return;

	/* Lowercase and strip trailing dots. */
	char norm[EN_MAX_HOST];
	size_t nlen = strlen(host);
	if (nlen >= sizeof(norm)) nlen = sizeof(norm) - 1;
	for (size_t i = 0; i < nlen; i++) {
		norm[i] = (char)tolower((unsigned char)host[i]);
	}
	while (nlen > 0 && norm[nlen - 1] == '.') {
		nlen--;
	}
	norm[nlen] = '\0';

	/* Split into labels (preserving empty labels just like Python's str.split(".")). */
	const char *starts[128];
	size_t lens[128];
	size_t count = 0;
	size_t pos = 0;
	while (count < 128) {
		starts[count] = norm + pos;
		size_t start = pos;
		while (pos < nlen && norm[pos] != '.') pos++;
		lens[count] = pos - start;
		count++;
		if (pos == nlen) break;
		pos++; /* skip '.' */
	}

	size_t keep = count;
	if (count > 2) {
		if (lens[count - 1] == 2 && is_sld_suffix(starts[count - 2], lens[count - 2])) {
			keep = 3;
		} else {
			keep = 2;
		}
	}
	size_t first = count - keep;
	size_t opos = 0;
	for (size_t i = first; i < count; i++) {
		if (i > first) {
			if (opos + 1 >= out_cap) break;
			out[opos++] = '.';
		}
		size_t cpy = lens[i];
		if (opos + cpy >= out_cap) cpy = out_cap - 1 - opos;
		memcpy(out + opos, starts[i], cpy);
		opos += cpy;
	}
	out[opos] = '\0';
}

bool en_client_key_valid(const uint8_t *uname, size_t ulen, char out[17]) {
	if (!uname || ulen != 16) return false;
	for (size_t i = 0; i < 16; i++) {
		uint8_t c = uname[i];
		bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
		if (!ok) return false;
	}
	if (out) {
		memcpy(out, uname, 16);
		out[16] = '\0';
	}
	return true;
}

void en_warp_key(const char *client, const char *site, char *out, size_t out_cap) {
	if (!out || out_cap == 0) return;
	if (!site) site = "";
	if (client && client[0] != '\0') {
		snprintf(out, out_cap, "%s/%s", client, site);
	} else {
		snprintf(out, out_cap, "%s", site);
	}
}

bool en_warp_endpoint_parse(const char *text, char host_out[64], uint16_t *port_out) {
	if (!text || !text[0]) return false;
	const char *colon = strrchr(text, ':');
	if (!colon || colon == text || colon[1] == '\0') return false;

	size_t hlen = (size_t)(colon - text);
	const char *hstart = text;
	if (hlen >= 2 && hstart[0] == '[' && hstart[hlen - 1] == ']') {
		hstart++;
		hlen -= 2;
	}
	if (hlen == 0 || hlen >= 64) return false;
	char hbuf[64];
	memcpy(hbuf, hstart, hlen);
	hbuf[hlen] = '\0';
	if (!en_is_loopback_ip(hbuf)) return false;

	const char *pstr = colon + 1;
	for (const char *p = pstr; *p; p++) {
		if (!isdigit((unsigned char)*p)) return false;
	}
	char *end = NULL;
	long port = strtol(pstr, &end, 10);
	if (!end || *end != '\0' || port <= 0 || port >= 65536) return false;

	if (host_out) {
		memcpy(host_out, hbuf, hlen + 1);
	}
	if (port_out) *port_out = (uint16_t)port;
	return true;
}

bool en_tunnel_name_valid(const char *name) {
	if (!name) return false;
	size_t len = strlen(name);
	if (len < 1 || len > 15) return false;
	for (size_t i = 0; i < len; i++) {
		unsigned char c = (unsigned char)name[i];
		bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' ||
		          c == '-';
		if (!ok) return false;
	}
	return true;
}

bool en_slow_target_valid(const char *host) {
	if (!host) return false;
	size_t len = strlen(host);
	if (len < 1 || len > 253) return false;
	/* Match HOSTNAME_RE: ^([a-z0-9]([a-z0-9-]{0,61}[a-z0-9])?\.)+[a-z]{2,63}$ (case-insensitive) */
	size_t pos = 0;
	size_t labels = 0;
	size_t last_start = 0;
	size_t last_len = 0;

	while (pos < len) {
		size_t start = pos;
		while (pos < len && host[pos] != '.') pos++;
		size_t llen = pos - start;
		if (llen < 1 || llen > 63) return false;
		unsigned char first = (unsigned char)tolower((unsigned char)host[start]);
		unsigned char last = (unsigned char)tolower((unsigned char)host[start + llen - 1]);
		if (!isalnum(first) || !isalnum(last)) return false;
		for (size_t k = 0; k < llen; k++) {
			unsigned char c = (unsigned char)tolower((unsigned char)host[start + k]);
			if (!isalnum(c) && c != '-') return false;
		}
		last_start = start;
		last_len = llen;
		labels++;
		if (pos == len) break;
		pos++; /* skip '.' */
		if (pos == len) return false; /* trailing dot not matched by HOSTNAME_RE */
	}
	if (labels < 2) return false;
	if (last_len < 2 || last_len > 63) return false;
	for (size_t k = 0; k < last_len; k++) {
		unsigned char c = (unsigned char)tolower((unsigned char)host[last_start + k]);
		if (!(c >= 'a' && c <= 'z')) return false;
	}
	return true;
}

bool en_warp_bypass_load(const en_json *arr, en_warp_bypass *out, char *err, size_t err_cap) {
	memset(out, 0, sizeof(*out));
	if (!arr || arr->type == EN_JSON_NULL) return true;
	if (arr->type != EN_JSON_ARRAY) {
		if (err && err_cap) snprintf(err, err_cap, "warp_bypass must be a list");
		return false;
	}
	for (size_t i = 0; i < arr->v.arr.count; i++) {
		const char *entry = en_json_str(arr->v.arr.items[i]);
		if (!entry) {
			if (err && err_cap) snprintf(err, err_cap, "warp_bypass entries must be strings");
			return false;
		}
		/* strip whitespace, lowercase, rstrip('.') */
		const char *s = entry;
		while (*s && isspace((unsigned char)*s)) s++;
		size_t len = strlen(s);
		while (len > 0 && isspace((unsigned char)s[len - 1])) len--;
		char buf[EN_MAX_HOST];
		if (len >= sizeof(buf)) len = sizeof(buf) - 1;
		for (size_t k = 0; k < len; k++) buf[k] = (char)tolower((unsigned char)s[k]);
		while (len > 0 && buf[len - 1] == '.') len--;
		buf[len] = '\0';

		const char *p = buf;
		if (p[0] == '*' && p[1] == '.') {
			p++;
			len--;
		}
		if (strchr(p, '*') != NULL) {
			if (err && err_cap) snprintf(err, err_cap, "warp_bypass pattern %s: invalid wildcard", entry);
			return false;
		}
		if (p[0] == '.') {
			if (len < 2) {
				if (err && err_cap) snprintf(err, err_cap, "empty warp_bypass pattern %s", entry);
				return false;
			}
			if (out->suffix_count < EN_MAX_BYPASS) {
				snprintf(out->suffixes[out->suffix_count++], EN_MAX_HOST, "%s", p);
			}
		} else if (len > 0) {
			if (out->exact_count < EN_MAX_BYPASS) {
				snprintf(out->exact[out->exact_count++], EN_MAX_HOST, "%s", p);
			}
		} else {
			if (err && err_cap) snprintf(err, err_cap, "empty warp_bypass pattern %s", entry);
			return false;
		}
	}
	return true;
}

bool en_bypasses_warp(const en_warp_bypass *bp, const char *host) {
	if (!bp || !host || (bp->exact_count == 0 && bp->suffix_count == 0)) return false;
	if (en_is_ip_literal(host, NULL)) return false;

	char norm[EN_MAX_HOST];
	size_t len = strlen(host);
	if (len >= sizeof(norm)) len = sizeof(norm) - 1;
	for (size_t i = 0; i < len; i++) norm[i] = (char)tolower((unsigned char)host[i]);
	while (len > 0 && norm[len - 1] == '.') len--;
	norm[len] = '\0';

	for (size_t i = 0; i < bp->exact_count; i++) {
		if (strcmp(norm, bp->exact[i]) == 0) return true;
	}
	for (size_t i = 0; i < bp->suffix_count; i++) {
		size_t slen = strlen(bp->suffixes[i]);
		if (len >= slen && memcmp(norm + (len - slen), bp->suffixes[i], slen) == 0) {
			return true;
		}
	}
	return false;
}

bool en_warp_tunnels_load(const en_json *arr, en_warp_tunnels *wt, char *err, size_t err_cap) {
	memset(wt, 0, sizeof(*wt));
	snprintf(wt->probe_v4, sizeof(wt->probe_v4), "1.1.1.1");
	snprintf(wt->probe_v6, sizeof(wt->probe_v6), "2606:4700:4700::1111");
	snprintf(wt->state_path, sizeof(wt->state_path), "%s", EN_WARP_STATE_DEFAULT);

	if (!arr || arr->type == EN_JSON_NULL) return true;
	if (arr->type != EN_JSON_ARRAY) {
		if (err && err_cap) snprintf(err, err_cap, "warp_tunnels must be a list");
		return false;
	}
	if (arr->v.arr.count > EN_MAX_TUNNELS) {
		if (err && err_cap) snprintf(err, err_cap, "too many warp_tunnels");
		return false;
	}
	for (size_t i = 0; i < arr->v.arr.count; i++) {
		const en_json *entry = arr->v.arr.items[i];
		if (!entry || entry->type != EN_JSON_OBJECT) {
			if (err && err_cap) snprintf(err, err_cap, "warp_tunnels entry must be an object");
			return false;
		}
		const char *name = en_json_str(en_json_get(entry, "name"));
		if (!name || !en_tunnel_name_valid(name)) {
			if (err && err_cap) snprintf(err, err_cap, "invalid warp_tunnels name");
			return false;
		}
		int64_t mark = 0;
		const en_json *jm = en_json_get(entry, "mark");
		if (!en_json_is_int(jm, &mark) || mark <= 0 || mark > 0xFFFFFFFFLL) {
			if (err && err_cap) snprintf(err, err_cap, "invalid warp_tunnels mark");
			return false;
		}
		for (size_t k = 0; k < wt->count; k++) {
			if (strcmp(wt->tunnels[k].name, name) == 0) {
				if (err && err_cap) snprintf(err, err_cap, "duplicate warp_tunnels name %s", name);
				return false;
			}
			if (wt->tunnels[k].mark == (uint32_t)mark) {
				if (err && err_cap) snprintf(err, err_cap, "duplicate warp_tunnels mark 0x%x", (uint32_t)mark);
				return false;
			}
		}
		en_warp_tunnel *t = &wt->tunnels[wt->count++];
		snprintf(t->name, sizeof(t->name), "%s", name);
		t->mark = (uint32_t)mark;
	}
	return true;
}

bool en_trace_says_warp(const uint8_t *data, size_t len) {
	if (!data || len == 0) return false;
	size_t pos = 0;
	while (pos < len) {
		size_t start = pos;
		while (pos < len && data[pos] != '\n') pos++;
		size_t end = pos;
		while (start < end && isspace((unsigned char)data[start])) start++;
		while (end > start && isspace((unsigned char)data[end - 1])) end--;
		size_t llen = end - start;
		if ((llen == 7 && memcmp(data + start, "warp=on", 7) == 0) ||
		    (llen == 9 && memcmp(data + start, "warp=plus", 9) == 0)) {
			return true;
		}
		if (pos < len) pos++; /* skip '\n' */
	}
	return false;
}

size_t en_warp_healthy(const en_warp_tunnels *wt, int fam_idx, size_t *out_indices, size_t max_out) {
	if (!wt || (fam_idx != 0 && fam_idx != 1)) return 0;
	size_t fast_count = 0;
	for (size_t i = 0; i < wt->count; i++) {
		if (wt->tunnels[i].up[fam_idx] && !wt->tunnels[i].slow_out[fam_idx]) {
			if (out_indices && fast_count < max_out) out_indices[fast_count] = i;
			fast_count++;
		}
	}
	if (fast_count > 0) return fast_count;

	/* Fallback to up-but-slow tunnels if all up tunnels are slow_out. */
	size_t up_count = 0;
	for (size_t i = 0; i < wt->count; i++) {
		if (wt->tunnels[i].up[fam_idx]) {
			if (out_indices && up_count < max_out) out_indices[up_count] = i;
			up_count++;
		}
	}
	return up_count;
}

const en_warp_tunnel *en_warp_pick(const en_warp_tunnels *wt, const char *key, int fam_idx) {
	size_t indices[EN_MAX_TUNNELS];
	size_t n = en_warp_healthy(wt, fam_idx, indices, EN_MAX_TUNNELS);
	if (n == 0) return NULL;

	const en_warp_tunnel *best = NULL;
	uint64_t best_score = 0;
	for (size_t i = 0; i < n; i++) {
		const en_warp_tunnel *t = &wt->tunnels[indices[i]];
		uint64_t sc = en_rendezvous_score(key, t->name);
		if (!best || sc > best_score || (sc == best_score && strcmp(t->name, best->name) > 0)) {
			best = t;
			best_score = sc;
		}
	}
	return best;
}

void en_warp_record(en_warp_tunnels *wt, const char *name, int fam_idx, bool ok) {
	if (!wt || !name || (fam_idx != 0 && fam_idx != 1)) return;
	for (size_t i = 0; i < wt->count; i++) {
		en_warp_tunnel *t = &wt->tunnels[i];
		if (strcmp(t->name, name) != 0) continue;
		bool was_probed = t->probed[fam_idx];
		bool was_up = t->up[fam_idx];
		t->fails[fam_idx] = ok ? 0 : (t->fails[fam_idx] + 1);
		if (!was_probed || ok) {
			t->up[fam_idx] = ok;
		} else {
			t->up[fam_idx] = was_up && (t->fails[fam_idx] < EN_PROBE_DEAD_AFTER);
		}
		t->probed[fam_idx] = true;
		return;
	}
}

void en_slow_verdict(const double *times, size_t count, bool *slow_out_mask) {
	if (!times || !slow_out_mask) return;
	for (size_t i = 0; i < count; i++) slow_out_mask[i] = false;

	for (size_t i = 0; i < count; i++) {
		if (isnan(times[i])) continue; /* not judged */
		double min_other = 0.0;
		bool has_other = false;
		for (size_t j = 0; j < count; j++) {
			if (i == j || isnan(times[j]) || times[j] < 0.0) continue;
			if (!has_other || times[j] < min_other) {
				min_other = times[j];
				has_other = true;
			}
		}
		if (!has_other) continue;
		if (times[i] < 0.0 || (times[i] > EN_SLOW_FLOOR_SEC && times[i] > EN_SLOW_FACTOR * min_other)) {
			slow_out_mask[i] = true;
		}
	}
}

typedef struct slow_cand {
	size_t idx;
	bool already_out;
	int slow_rounds;
	const char *name;
} slow_cand;

static int cmp_slow_cand(const void *a, const void *b) {
	const slow_cand *ca = (const slow_cand *)a;
	const slow_cand *cb = (const slow_cand *)b;
	/* Already out first */
	if (ca->already_out != cb->already_out) {
		return ca->already_out ? -1 : 1;
	}
	/* Longest slow streak first */
	if (ca->slow_rounds != cb->slow_rounds) {
		return (cb->slow_rounds > ca->slow_rounds) ? 1 : -1;
	}
	/* Name ascending */
	return strcmp(ca->name, cb->name);
}

void en_warp_slow_round(en_warp_tunnels *wt, int fam_idx, const double *const *host_times, size_t num_hosts) {
	if (!wt || (fam_idx != 0 && fam_idx != 1)) return;
	bool slow_now[EN_MAX_TUNNELS] = {false};
	bool judged[EN_MAX_TUNNELS] = {false};

	for (size_t h = 0; h < num_hosts; h++) {
		if (!host_times[h]) continue;
		bool mask[EN_MAX_TUNNELS] = {false};
		en_slow_verdict(host_times[h], wt->count, mask);
		for (size_t i = 0; i < wt->count; i++) {
			if (!isnan(host_times[h][i])) judged[i] = true;
			if (mask[i]) slow_now[i] = true;
		}
	}

	for (size_t i = 0; i < wt->count; i++) {
		if (!judged[i]) continue;
		en_warp_tunnel *t = &wt->tunnels[i];
		if (slow_now[i]) {
			t->slow_rounds[fam_idx]++;
			t->clean_rounds[fam_idx] = 0;
		} else {
			t->slow_rounds[fam_idx] = 0;
			t->clean_rounds[fam_idx]++;
		}
	}

	size_t up_count = 0;
	slow_cand cands[EN_MAX_TUNNELS];
	size_t cand_count = 0;
	for (size_t i = 0; i < wt->count; i++) {
		const en_warp_tunnel *t = &wt->tunnels[i];
		if (!t->up[fam_idx]) continue;
		up_count++;
		bool keep = t->slow_out[fam_idx] ? (t->clean_rounds[fam_idx] < EN_SLOW_CLEAR_ROUNDS)
		                                 : (t->slow_rounds[fam_idx] >= EN_SLOW_ROUNDS);
		if (keep) {
			cands[cand_count++] = (slow_cand){
				.idx = i,
				.already_out = t->slow_out[fam_idx],
				.slow_rounds = t->slow_rounds[fam_idx],
				.name = t->name
			};
		}
	}

	qsort(cands, cand_count, sizeof(cands[0]), cmp_slow_cand);
	size_t max_out = up_count / 2;
	if (cand_count > max_out) cand_count = max_out;

	bool want[EN_MAX_TUNNELS] = {false};
	for (size_t i = 0; i < cand_count; i++) {
		want[cands[i].idx] = true;
	}
	for (size_t i = 0; i < wt->count; i++) {
		wt->tunnels[i].slow_out[fam_idx] = want[i];
	}
}

bool en_warp_write_state(const en_warp_tunnels *wt) {
	if (!wt || wt->state_path[0] == '\0') return true;
	char tmp[320];
	snprintf(tmp, sizeof(tmp), "%s.%d.tmp", wt->state_path, (int)getpid());

	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0640);
	if (fd < 0) return false;
	(void)fchmod(fd, 0640);

	char buf[8192];
	size_t pos = 0;
	pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "{\"v4\":[");
	size_t indices[EN_MAX_TUNNELS];
	size_t n4 = en_warp_healthy(wt, 0, indices, EN_MAX_TUNNELS);
	for (size_t i = 0; i < n4 && pos + 64 < sizeof(buf); i++) {
		const en_warp_tunnel *t = &wt->tunnels[indices[i]];
		pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "%s{\"name\":\"%s\",\"mark\":%u}",
		                        i ? "," : "", t->name, t->mark);
	}
	pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "],\"v6\":[");
	size_t n6 = en_warp_healthy(wt, 1, indices, EN_MAX_TUNNELS);
	for (size_t i = 0; i < n6 && pos + 64 < sizeof(buf); i++) {
		const en_warp_tunnel *t = &wt->tunnels[indices[i]];
		pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "%s{\"name\":\"%s\",\"mark\":%u}",
		                        i ? "," : "", t->name, t->mark);
	}
	pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "]}\n");

	ssize_t w = write(fd, buf, pos);
	close(fd);
	if (w != (ssize_t)pos || rename(tmp, wt->state_path) != 0) {
		unlink(tmp);
		return false;
	}
	return true;
}
