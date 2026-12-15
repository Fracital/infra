/*
 * test_edgenetd.c - Comprehensive C11 test suite for edgenetd (edge-router,
 *                   shady-relay, mullvad-pool, hw_app_module_v1, and fuzzing).
 */
#define _POSIX_C_SOURCE 200809L
#include "edgenetd.h"
#include "holywisp/app.h"

#include <arpa/inet.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, ...)                                                                             \
	do {                                                                                             \
		if (cond) {                                                                                  \
			g_pass++;                                                                                \
		} else {                                                                                     \
			g_fail++;                                                                                \
			fprintf(stderr, "FAIL [%s:%d]: ", __FILE__, __LINE__);                                   \
			fprintf(stderr, __VA_ARGS__);                                                            \
			fprintf(stderr, "\n");                                                                   \
		}                                                                                            \
	} while (0)

static char *read_file_all(const char *path, size_t *out_len) {
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	if (sz < 0) {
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
	if (out_len) *out_len = n;
	return buf;
}

/* ---- 1. Shared WARP Vectors (warp_vectors.json: 40 site_key + 468 score + 156 pick) --------- */

static void test_warp_vectors(void) {
	size_t len = 0;
	char *raw = read_file_all("/home/dev/src/infra/edge-wisp/warp_vectors.json", &len);
	CHECK(raw != NULL, "read warp_vectors.json");
	if (!raw) return;

	char err[256] = {0};
	en_json *v = en_json_parse(raw, len, err, sizeof(err));
	free(raw);
	CHECK(v != NULL, "parse warp_vectors.json: %s", err);
	if (!v) return;

	const en_json *sk = en_json_get(v, "site_key");
	const en_json *sc = en_json_get(v, "score");
	const en_json *pk = en_json_get(v, "pick");
	const en_json *ts = en_json_get(v, "tunnel_sets");
	CHECK(sk && sk->type == EN_JSON_ARRAY && sk->v.arr.count == 40, "site_key count == 40");
	CHECK(sc && sc->type == EN_JSON_ARRAY && sc->v.arr.count == 468, "score count == 468");
	CHECK(pk && pk->type == EN_JSON_ARRAY && pk->v.arr.count == 156, "pick count == 156");
	CHECK(ts && ts->type == EN_JSON_ARRAY && ts->v.arr.count > 0, "tunnel_sets non-empty");

	if (sk && sk->type == EN_JSON_ARRAY) {
		for (size_t i = 0; i < sk->v.arr.count; i++) {
			const en_json *pair = sk->v.arr.items[i];
			const char *host = en_json_str(pair->v.arr.items[0]);
			const char *want = en_json_str(pair->v.arr.items[1]);
			char got[EN_MAX_HOST];
			en_site_key(host, got, sizeof(got));
			CHECK(strcmp(got, want) == 0, "site_key(%s) got=%s want=%s", host, got, want);
		}
	}

	if (sc && sc->type == EN_JSON_ARRAY) {
		for (size_t i = 0; i < sc->v.arr.count; i++) {
			const en_json *row = sc->v.arr.items[i];
			const char *key = en_json_str(row->v.arr.items[0]);
			const char *name = en_json_str(row->v.arr.items[1]);
			int64_t raw_i = 0;
			en_json_is_int(row->v.arr.items[2], &raw_i);
			uint64_t want = (uint64_t)raw_i;
			uint64_t got = en_rendezvous_score(key, name);
			CHECK(got == want, "score(%s, %s) got=%llu want=%llu", key, name, (unsigned long long)got,
			      (unsigned long long)want);
		}
	}

	if (pk && pk->type == EN_JSON_ARRAY && ts && ts->type == EN_JSON_ARRAY) {
		for (size_t ti = 0; ti < ts->v.arr.count; ti++) {
			const en_json *tset = ts->v.arr.items[ti];
			en_warp_tunnels wt;
			memset(&wt, 0, sizeof(wt));
			for (size_t j = 0; j < tset->v.arr.count; j++) {
				const char *tn = en_json_str(tset->v.arr.items[j]);
				snprintf(wt.tunnels[wt.count].name, sizeof(wt.tunnels[0].name), "%s", tn);
				wt.tunnels[wt.count].mark = 0x7701u + (uint32_t)j;
				wt.tunnels[wt.count].up[0] = true;
				wt.tunnels[wt.count].probed[0] = true;
				wt.count++;
			}
			for (size_t i = 0; i < pk->v.arr.count; i++) {
				const en_json *row = pk->v.arr.items[i];
				int64_t set_idx = 0;
				en_json_is_int(row->v.arr.items[0], &set_idx);
				if ((size_t)set_idx != ti) continue;
				const char *key = en_json_str(row->v.arr.items[1]);
				const char *want = en_json_str(row->v.arr.items[2]);
				const en_warp_tunnel *got = en_warp_pick(&wt, key, 0);
				CHECK(got != NULL && strcmp(got->name, want) == 0, "pick(set=%zu, key=%s) got=%s want=%s", ti, key,
				      got ? got->name : "NULL", want);
			}
		}
	}

	en_json_free(v);
}

/* ---- 2. Public IP Address Filter ------------------------------------------------------------ */

static void test_public_address(void) {
	const char *pub[] = {"1.1.1.1", "93.184.216.34", "2606:4700:4700::1111", "::ffff:1.1.1.1", "64:ff9b::101:101",
	                     "2002:101:101::1"};
	for (size_t i = 0; i < sizeof(pub) / sizeof(pub[0]); i++) {
		CHECK(en_public_address(pub[i]), "public_address(%s) should be true", pub[i]);
	}

	const char *priv[] = {"127.0.0.1", "10.1.2.3", "172.16.0.1", "192.168.1.1", "169.254.169.254", "100.64.0.1",
	                      "0.0.0.0", "224.0.0.1", "255.255.255.255", "240.0.0.1", "::1", "::", "fe80::1%eth0",
	                      "fc00::1", "fd12::1", "ff02::1", "::ffff:127.0.0.1", "::ffff:10.0.0.1", "64:ff9b::7f00:1",
	                      "64:ff9b::a00:1", "2002:7f00:1::1", "2001:0:4136:e378:8000:63bf:3fff:fdd2", "not an ip", ""};
	for (size_t i = 0; i < sizeof(priv) / sizeof(priv[0]); i++) {
		CHECK(!en_public_address(priv[i]), "public_address(%s) should be false", priv[i]);
	}
}

/* ---- 3. Client Key, WARP Config, Health, Slow Paths, Bypass, Atomic State ------------------- */

static void test_client_key_and_warp_config(void) {
	/* holyWisp client key vector */
	uint8_t msg[19 + 4];
	memcpy(msg, "namespace-secret-0\0", 19);
	msg[19] = 127;
	msg[20] = 0;
	msg[21] = 0;
	msg[22] = 1;
	uint8_t dig[8];
	en_blake2b(dig, 8, msg, sizeof(msg));
	char hex[17];
	for (int i = 0; i < 8; i++) snprintf(hex + i * 2, 3, "%02x", dig[i]);
	CHECK(strcmp(hex, "91a987e9ff5ccbd5") == 0, "client key blake2b vector got=%s", hex);

	char out[17];
	CHECK(en_client_key_valid((const uint8_t *)"91a987e9ff5ccbd5", 16, out) && strcmp(out, "91a987e9ff5ccbd5") == 0,
	      "valid client key");
	const char *bad_keys[] = {"", "91A987E9FF5CCBD5", "91a987e9ff5ccbd", "91a987e9ff5ccbd5a", "91a987e9ff5ccbdg",
	                          "91a987e9ff5ccbd5\n", "../../etc/passwd", "91a987e9 f5ccbd5"};
	for (size_t i = 0; i < sizeof(bad_keys) / sizeof(bad_keys[0]); i++) {
		CHECK(!en_client_key_valid((const uint8_t *)bad_keys[i], strlen(bad_keys[i]), NULL), "reject bad key %s",
		      bad_keys[i]);
	}

	/* Shared pick vector with client key */
	en_warp_tunnels wt;
	memset(&wt, 0, sizeof(wt));
	for (int i = 0; i < 4; i++) {
		snprintf(wt.tunnels[i].name, sizeof(wt.tunnels[i].name), "warp%d", i);
		wt.tunnels[i].mark = 0x7701u + (uint32_t)i;
		wt.tunnels[i].up[0] = true;
		wt.tunnels[i].probed[0] = true;
	}
	wt.count = 4;
	const en_warp_tunnel *p1 = en_warp_pick(&wt, "127.0.0.1", 0);
	char wk[64];
	en_warp_key("91a987e9ff5ccbd5", "127.0.0.1", wk, sizeof(wk));
	const en_warp_tunnel *p2 = en_warp_pick(&wt, wk, 0);
	CHECK(p1 && strcmp(p1->name, "warp0") == 0, "pick 127.0.0.1 -> warp0");
	CHECK(p2 && strcmp(p2->name, "warp2") == 0, "pick key/127.0.0.1 -> warp2");

	/* warp_endpoint */
	char h[64];
	uint16_t port = 0;
	CHECK(en_warp_endpoint_parse("127.0.0.1:40000", h, &port) && strcmp(h, "127.0.0.1") == 0 && port == 40000,
	      "warp_endpoint v4");
	CHECK(en_warp_endpoint_parse("[::1]:40000", h, &port) && strcmp(h, "::1") == 0 && port == 40000, "warp_endpoint v6");
	const char *bad_ep[] = {"1.1.1.1:40000", "localhost:40000", "127.0.0.1", "127.0.0.1:0", "127.0.0.1:x", ""};
	for (size_t i = 0; i < sizeof(bad_ep) / sizeof(bad_ep[0]); i++) {
		CHECK(!en_warp_endpoint_parse(bad_ep[i], h, &port), "reject warp_endpoint %s", bad_ep[i]);
	}

	/* edge-router config validation */
	char err[256];
	en_edge_router_cfg cfg;
	const char *good_cfg =
	    "{\"doh_adult\":\"a\",\"doh_shady\":\"s\",\"doh_plain\":\"p\",\"relay_host\":\"10.0.0.1\","
	    "\"relay_port\":1082,\"relay_user\":\"u\",\"relay_pass\":\"x\","
	    "\"warp_tunnels\":[{\"name\":\"warp0\",\"mark\":1},{\"name\":\"b.c-d_e\",\"mark\":4294967295}],"
	    "\"warp_slow_targets\":[\"Proof.OVH.net\",\"fsn1-speed.hetzner.com\",\"proof.ovh.net\"],"
	    "\"warp_bypass\":[\"youtube.com\",\"*.youtube.com\",\".reddit.com\",\" Reddit.COM. \"]}";
	CHECK(en_edge_router_load_config(good_cfg, strlen(good_cfg), &cfg, err, sizeof(err)), "valid config: %s", err);
	CHECK(cfg.has_warp_kernel && cfg.warp_kernel.count == 2, "2 tunnels loaded");
	CHECK(cfg.warp_kernel.slow_target_count == 2, "slow targets deduped");
	CHECK(en_bypasses_warp(&cfg.warp_bypass, "youtube.com"), "bypass exact");
	CHECK(en_bypasses_warp(&cfg.warp_bypass, "m.YouTube.com."), "bypass subdomain");
	CHECK(en_bypasses_warp(&cfg.warp_bypass, "old.reddit.com"), "bypass .suffix");
	CHECK(!en_bypasses_warp(&cfg.warp_bypass, "notyoutube.com"), "no partial suffix bypass");
	CHECK(!en_bypasses_warp(&cfg.warp_bypass, "1.2.3.4"), "IP literal never bypasses");

	/* Both modes refused */
	const char *both_cfg =
	    "{\"doh_adult\":\"a\",\"doh_shady\":\"s\",\"doh_plain\":\"p\",\"relay_host\":\"10.0.0.1\","
	    "\"relay_port\":1082,\"relay_user\":\"u\",\"relay_pass\":\"x\","
	    "\"warp_proxy\":\"127.0.0.1:40000\",\"warp_tunnels\":[{\"name\":\"warp0\",\"mark\":30465}]}";
	CHECK(!en_edge_router_load_config(both_cfg, strlen(both_cfg), &cfg, err, sizeof(err)), "refuse both WARP modes");

	/* Bad tunnel name with trailing newline */
	CHECK(!en_tunnel_name_valid("warp0\n"), "refuse newline in tunnel name");
	CHECK(!en_tunnel_name_valid("aaaaaaaaaaaaaaaa"), "refuse 16-char tunnel name");
	CHECK(!en_slow_target_valid("1.2.3.4"), "refuse IP as slow target");
	CHECK(!en_slow_target_valid("-x.example"), "refuse leading hyphen");
	CHECK(!en_slow_target_valid("localhost"), "refuse single-label slow target");

	/* trace_says_warp */
	const char *t_on = "HTTP/1.1 200 OK\r\n\r\nfl=1\nwarp=on\ngateway=off\n";
	const char *t_plus = "fl=1\nwarp=plus\n";
	const char *t_off = "fl=1\nwarp=off\n";
	CHECK(en_trace_says_warp((const uint8_t *)t_on, strlen(t_on)), "trace warp=on");
	CHECK(en_trace_says_warp((const uint8_t *)t_plus, strlen(t_plus)), "trace warp=plus");
	CHECK(!en_trace_says_warp((const uint8_t *)t_off, strlen(t_off)), "trace warp=off");
}

static void test_warp_health_slow_and_state(void) {
	en_warp_tunnels wt;
	memset(&wt, 0, sizeof(wt));
	for (int i = 0; i < 3; i++) {
		snprintf(wt.tunnels[i].name, sizeof(wt.tunnels[i].name), "warp%d", i);
		wt.tunnels[i].mark = 0x7701u + (uint32_t)i;
	}
	wt.count = 3;

	/* First probe sets state immediately; then PROBE_DEAD_AFTER=2 takes down */
	en_warp_record(&wt, "warp0", 0, false);
	CHECK(!wt.tunnels[0].up[0], "first fail -> down");
	en_warp_record(&wt, "warp0", 0, true);
	CHECK(wt.tunnels[0].up[0], "one success -> up");
	en_warp_record(&wt, "warp0", 0, false);
	CHECK(wt.tunnels[0].up[0], "one fail keeps up");
	en_warp_record(&wt, "warp0", 0, false);
	CHECK(!wt.tunnels[0].up[0], "two fails -> down");

	/* Bring all 3 up for slow-path tests */
	for (int i = 0; i < 3; i++) {
		en_warp_record(&wt, wt.tunnels[i].name, 0, true);
		en_warp_record(&wt, wt.tunnels[i].name, 1, true);
	}

	/* slow_verdict unit checks */
	double t1[3] = {0.19, 19.7, 0.18};
	bool m1[3];
	en_slow_verdict(t1, 3, m1);
	CHECK(!m1[0] && m1[1] && !m1[2], "slow_verdict flags warp1 (19.7s)");

	double t2[3] = {0.19, -1.0, 0.18};
	en_slow_verdict(t2, 3, m1);
	CHECK(!m1[0] && m1[1] && !m1[2], "slow_verdict flags timeout (-1)");

	double t3[3] = {0.9, 0.05, 0.05};
	en_slow_verdict(t3, 3, m1);
	CHECK(!m1[0] && !m1[1] && !m1[2], "slow_verdict under floor");

	double t4[3] = {0.1, 9.0, 9.0};
	en_slow_verdict(t4, 3, m1);
	CHECK(!m1[0] && m1[1] && m1[2], "slow_verdict two slow of three");

	/* slow_round hysteresis: 2 rounds slow -> out; 2 rounds fast -> back */
	double slow_row[3] = {0.18, 0.19, 19.7};
	double fast_row[3] = {0.18, 0.19, 0.20};
	const double *slow_hosts[1] = {slow_row};
	const double *fast_hosts[1] = {fast_row};
	size_t idx[EN_MAX_TUNNELS];

	en_warp_slow_round(&wt, 0, slow_hosts, 1);
	CHECK(en_warp_healthy(&wt, 0, idx, EN_MAX_TUNNELS) == 3, "1 slow round keeps all 3");
	en_warp_slow_round(&wt, 0, slow_hosts, 1);
	CHECK(en_warp_healthy(&wt, 0, idx, EN_MAX_TUNNELS) == 2 && !wt.tunnels[0].slow_out[0] && wt.tunnels[2].slow_out[0],
	      "2 slow rounds take warp2 out");
	CHECK(en_warp_healthy(&wt, 1, idx, EN_MAX_TUNNELS) == 3, "v6 unaffected by v4 slow round");

	/* On-and-off stays out */
	en_warp_slow_round(&wt, 0, fast_hosts, 1);
	CHECK(en_warp_healthy(&wt, 0, idx, EN_MAX_TUNNELS) == 2, "1 fast round keeps warp2 out");
	en_warp_slow_round(&wt, 0, slow_hosts, 1);
	CHECK(en_warp_healthy(&wt, 0, idx, EN_MAX_TUNNELS) == 2, "slow again keeps warp2 out");
	en_warp_slow_round(&wt, 0, fast_hosts, 1);
	en_warp_slow_round(&wt, 0, fast_hosts, 1);
	CHECK(en_warp_healthy(&wt, 0, idx, EN_MAX_TUNNELS) == 3, "2 fast rounds restore warp2");

	/* Atomic warp.json state file write */
	char dir[] = "/tmp/en_warp_test_XXXXXX";
	CHECK(mkdtemp(dir) != NULL, "mkdtemp for warp.json");
	snprintf(wt.state_path, sizeof(wt.state_path), "%s/warp.json", dir);
	wt.tunnels[1].up[0] = false;
	CHECK(en_warp_write_state(&wt), "en_warp_write_state");
	struct stat st;
	CHECK(stat(wt.state_path, &st) == 0 && (st.st_mode & 0777) == 0640, "warp.json mode 0640");
	size_t slen = 0;
	char *scont = read_file_all(wt.state_path, &slen);
	CHECK(scont && strstr(scont, "\"mark\":30465") && strstr(scont, "\"warp2\"") && !strstr(scont, "\"warp1\",\"mark\":30466},{\"name\":\"warp2\"}]"),
	      "warp.json contents");
	free(scont);
	unlink(wt.state_path);
	rmdir(dir);
}

/* ---- 4. DNS Wire Codec, DoH Block Check, NameGate, Live UDP Resolve ------------------------- */

static en_verdict mock_classify(const char *host, void *ud, bool *is_error_out) {
	(void)ud;
	if (is_error_out) *is_error_out = false;
	if (strcmp(host, "shady.example") == 0) return EN_VERDICT_SHADY;
	if (strcmp(host, "adult.example") == 0) return EN_VERDICT_ADULT;
	if (strcmp(host, "err.example") == 0) {
		if (is_error_out) *is_error_out = true;
		return EN_VERDICT_CLEAN;
	}
	return EN_VERDICT_CLEAN;
}

typedef struct udp_dns_arg {
	int fd;
} udp_dns_arg;

static void *udp_dns_responder(void *arg) {
	udp_dns_arg *ua = (udp_dns_arg *)arg;
	uint8_t q[512];
	struct sockaddr_in peer;
	socklen_t plen = sizeof(peer);
	ssize_t n = recvfrom(ua->fd, q, sizeof(q), 0, (struct sockaddr *)&peer, &plen);
	if (n >= 17) {
		en_dns_question_t dq;
		if (en_dns_parse_question(q, (size_t)n, &dq)) {
			uint8_t ip[4] = {10, 124, 0, 42};
			uint8_t resp[512];
			size_t rlen = en_dns_build_sink_answer(q, (size_t)n, dq.qend, 1, 1, ip, 4, resp, sizeof(resp));
			if (rlen > 0) {
				(void)sendto(ua->fd, resp, rlen, 0, (struct sockaddr *)&peer, plen);
			}
		}
	}
	return NULL;
}

static void test_dns_and_namegate(void) {
	uint8_t q[256];
	size_t qlen = en_dns_wire_query("adult.example", 0x1234, q, sizeof(q));
	CHECK(qlen > 17, "dns_wire_query length");

	en_dns_question_t dq;
	CHECK(en_dns_parse_question(q, qlen, &dq) && strcmp(dq.name, "adult.example") == 0 && dq.qtype == 1,
	      "dns_parse_question");

	/* Build blocked (0.0.0.0) and clean (1.1.1.1) responses */
	uint8_t zero_ip[4] = {0, 0, 0, 0};
	uint8_t pub_ip[4] = {1, 1, 1, 1};
	uint8_t resp[256];
	size_t rlen = en_dns_build_sink_answer(q, qlen, dq.qend, 1, 1, zero_ip, 4, resp, sizeof(resp));
	CHECK(en_dns_blocked(resp, rlen) == EN_DNS_BLOCKED, "dns_blocked 0.0.0.0");
	rlen = en_dns_build_sink_answer(q, qlen, dq.qend, 1, 1, pub_ip, 4, resp, sizeof(resp));
	CHECK(en_dns_blocked(resp, rlen) == EN_DNS_NOT_BLOCKED, "dns_blocked 1.1.1.1");

	/* REFUSED and NXDOMAIN */
	resp[3] = (uint8_t)((resp[3] & 0xF0u) | 5u);
	CHECK(en_dns_blocked(resp, rlen) == EN_DNS_UNUSABLE, "dns_blocked REFUSED");
	resp[3] = (uint8_t)((resp[3] & 0xF0u) | 3u);
	CHECK(en_dns_blocked(resp, rlen) == EN_DNS_NOT_BLOCKED, "dns_blocked NXDOMAIN");

	/* NameGate routing */
	en_classifier clf;
	en_classifier_init(&clf, 64);
	clf.custom_fn = mock_classify;
	en_family_pins pins;
	en_pins_init(&pins, 64);
	en_edge_router_cfg cfg;
	memset(&cfg, 0, sizeof(cfg));
	snprintf(cfg.relay_host, sizeof(cfg.relay_host), "192.0.2.1");

	bool local = false;
	cfg.gate_adult = false;
	rlen = en_namegate_handle_query(&clf, &pins, &cfg, q, qlen, resp, sizeof(resp), 100.0, &local);
	CHECK(!local && rlen == 0, "NameGate adult not routed when gate_adult=false");

	cfg.gate_adult = true;
	rlen = en_namegate_handle_query(&clf, &pins, &cfg, q, qlen, resp, sizeof(resp), 100.0, &local);
	CHECK(local && rlen > 0 && resp[rlen - 4] == 192 && resp[rlen - 3] == 0 && resp[rlen - 2] == 2 &&
	          resp[rlen - 1] == 1,
	      "NameGate adult routed to sink when gate_adult=true");

	/* FamilyPins AAAA hiding */
	en_pins_landed(&pins, "pinned.example", AF_INET, true, true, 100.0);
	CHECK(en_pins_hides_v6(&pins, "pinned.example", 200.0), "pins hides v6 before TTL");
	CHECK(en_pins_v4_first(&pins, "pinned.example", 200.0), "pins v4_first before retry");
	CHECK(!en_pins_v4_first(&pins, "pinned.example", 401.0), "pins allows v6 retry after PIN_RETRY");
	CHECK(en_pins_v4_first(&pins, "pinned.example", 402.0), "pins locks v4_first during retry probe");
	CHECK(!en_pins_hides_v6(&pins, "pinned.example", 1001.0), "pins expires after PIN_TTL");

	en_classifier_free(&clf);
	en_pins_free(&pins);

	/* Live loopback UDP resolve_a */
	int ufd = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sa.sin_port = 0;
	CHECK(bind(ufd, (struct sockaddr *)&sa, sizeof(sa)) == 0, "bind UDP DNS mock");
	socklen_t slen = sizeof(sa);
	getsockname(ufd, (struct sockaddr *)&sa, &slen);
	udp_dns_arg ua = {.fd = ufd};
	pthread_t th;
	pthread_create(&th, NULL, udp_dns_responder, &ua);
	char resolved[16] = {0};
	CHECK(en_dns_resolve_a_udp("us-was-wg-socks5-001.relays.mullvad.net", "127.0.0.1", ntohs(sa.sin_port), 2000,
	                           resolved) &&
	          strcmp(resolved, "10.124.0.42") == 0,
	      "UDP resolve_a got=%s", resolved);
	pthread_join(th, NULL);
	close(ufd);
}

/* ---- 5. Mullvad Pool: Config, Rotation, Health, Failover, Sync ------------------------------ */

static int make_loopback_listener(uint16_t *port_out) {
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sa.sin_port = 0;
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(fd, 16) != 0) {
		close(fd);
		return -1;
	}
	socklen_t slen = sizeof(sa);
	getsockname(fd, (struct sockaddr *)&sa, &slen);
	*port_out = ntohs(sa.sin_port);
	return fd;
}

static void test_mullvad_pool_logic(void) {
	en_mullvad_pool pool;
	char err[256] = {0};
	CHECK(en_mullvad_pool_load_file("/home/dev/src/infra/byod/mullvad-pool.json", &pool, err, sizeof(err)),
	      "load real mullvad-pool.json: %s", err);
	CHECK(pool.city_count == 3 && pool.count == 41, "mullvad-pool.json cities=%zu upstreams=%zu", pool.city_count,
	      pool.count);

	/* Sync directory preserving resolved addr & health */
	snprintf(pool.upstreams[0].addr, sizeof(pool.upstreams[0].addr), "10.124.1.1");
	pool.upstreams[0].has_addr = true;
	en_mullvad_upstream_mark_down(&pool.upstreams[0], 100.0);

	const char *dir =
	    "[{\"active\":true,\"socks_name\":\"us-was-wg-socks5-001.relays.mullvad.net\",\"city_code\":\"was\",\"socks_port\":1080},"
	    "{\"active\":true,\"socks_name\":\"us-nyc-wg-socks5-999.relays.mullvad.net\",\"city_code\":\"nyc\",\"socks_port\":1080},"
	    "{\"active\":false,\"socks_name\":\"us-nyc-wg-socks5-dead.relays.mullvad.net\",\"city_code\":\"nyc\"},"
	    "{\"active\":true,\"socks_name\":\"se-sto-wg-socks5-001.relays.mullvad.net\",\"city_code\":\"sto\"}]";
	CHECK(en_mullvad_pool_sync_directory(&pool, dir, strlen(dir)), "sync_directory");
	CHECK(pool.count == 2, "filtered to 2 active wanted-city relays");
	CHECK(pool.upstreams[0].has_addr && strcmp(pool.upstreams[0].addr, "10.124.1.1") == 0 && !pool.upstreams[0].healthy,
	      "sync preserved addr and down state");

	/* Rotation + failover + cooldown */
	snprintf(pool.upstreams[1].addr, sizeof(pool.upstreams[1].addr), "10.124.1.2");
	pool.upstreams[1].has_addr = true;
	pool.idx = 0;

	en_mullvad_upstream *u1 = en_mullvad_pool_next(&pool, 110.0);
	CHECK(u1 == &pool.upstreams[1], "skips down upstream during cooldown");
	en_mullvad_upstream *u2 = en_mullvad_pool_next(&pool, 150.0);
	CHECK(u2 == &pool.upstreams[0], "recovers after cooldown (100+45 <= 150)");
	en_mullvad_upstream *u3 = en_mullvad_pool_next(&pool, 150.0);
	CHECK(u3 == &pool.upstreams[1], "round-robin advances");

	/* All down -> fallback to current index */
	en_mullvad_upstream_mark_down(&pool.upstreams[0], 200.0);
	en_mullvad_upstream_mark_down(&pool.upstreams[1], 200.0);
	CHECK(en_mullvad_pool_next(&pool, 210.0) != NULL, "all-down fallback returns upstream");

	/* Live TCP probe */
	uint16_t open_port = 0, closed_port = 0;
	int lfd = make_loopback_listener(&open_port);
	int cfd = make_loopback_listener(&closed_port);
	close(cfd);

	en_mullvad_upstream up_open = {.port = open_port, .has_addr = true, .healthy = false};
	snprintf(up_open.addr, sizeof(up_open.addr), "127.0.0.1");
	CHECK(en_mullvad_upstream_probe(&up_open, 1000, 300.0) && up_open.healthy, "TCP probe succeeds on open port");

	en_mullvad_upstream up_closed = {.port = closed_port, .has_addr = true, .healthy = true};
	snprintf(up_closed.addr, sizeof(up_closed.addr), "127.0.0.1");
	CHECK(!en_mullvad_upstream_probe(&up_closed, 1000, 300.0) && !up_closed.healthy, "TCP probe marks closed port down");
	close(lfd);
}

/* ---- 6. End-to-End Live Loopback Chain: edge-router -> shady-relay -> mullvad-pool -> mock -- */

typedef struct mock_upstream_arg {
	int listen_fd;
	int handle_count;
} mock_upstream_arg;

static void *mock_socks5_echo_server(void *arg) {
	mock_upstream_arg *ma = (mock_upstream_arg *)arg;
	for (int i = 0; i < ma->handle_count; i++) {
		int fd = accept(ma->listen_fd, NULL, NULL);
		if (fd < 0) break;
		uint8_t g[2];
		if (en_read_exact(fd, g, 2, 2000) == 0) {
			uint8_t m[255];
			if (g[1] > 0) (void)en_read_exact(fd, m, g[1], 2000);
			uint8_t ok[2] = {0x05, 0x00};
			(void)en_write_all(fd, ok, 2, 2000);
			en_socks_req req;
			if (en_socks_read_connect(fd, &req, NULL, 2000) == 0) {
				(void)en_socks_send_reply(fd, EN_SOCKS_REP_OK, 2000);
				/* Echo back "OK:<host>:<port>" + client payload */
				char banner[320];
				int blen = snprintf(banner, sizeof(banner), "OK:%s:%u|", req.host, (unsigned)req.port);
				(void)en_write_all(fd, banner, (size_t)blen, 2000);
				uint8_t buf[64];
				ssize_t r = recv(fd, buf, sizeof(buf), 0);
				if (r > 0) (void)en_write_all(fd, buf, (size_t)r, 2000);
			}
		}
		close(fd);
	}
	return NULL;
}

typedef struct pool_srv_arg {
	int listen_fd;
	en_mullvad_pool *pool;
	int count;
} pool_srv_arg;

static void *pool_server_thread(void *arg) {
	pool_srv_arg *pa = (pool_srv_arg *)arg;
	for (int i = 0; i < pa->count; i++) {
		int fd = accept(pa->listen_fd, NULL, NULL);
		if (fd < 0) break;
		en_mullvad_pool_handle_conn(pa->pool, fd);
	}
	return NULL;
}

typedef struct relay_srv_arg {
	int listen_fd;
	const en_shady_relay_cfg *cfg;
	int count;
} relay_srv_arg;

static void *relay_server_thread(void *arg) {
	relay_srv_arg *ra = (relay_srv_arg *)arg;
	for (int i = 0; i < ra->count; i++) {
		int fd = accept(ra->listen_fd, NULL, NULL);
		if (fd < 0) break;
		en_shady_relay_handle_conn(ra->cfg, fd);
	}
	return NULL;
}

typedef struct router_srv_arg {
	int listen_fd;
	const en_edge_router_cfg *cfg;
	en_classifier *clf;
	en_family_pins *pins;
	int count;
} router_srv_arg;

static void *router_server_thread(void *arg) {
	router_srv_arg *ra = (router_srv_arg *)arg;
	for (int i = 0; i < ra->count; i++) {
		int fd = accept(ra->listen_fd, NULL, NULL);
		if (fd < 0) break;
		en_edge_router_handle_conn(ra->cfg, ra->clf, ra->pins, fd);
	}
	return NULL;
}

static void test_e2e_socks5_chain(void) {
	/* 1. Mock Mullvad upstream SOCKS5 server */
	uint16_t up_port = 0;
	int up_lfd = make_loopback_listener(&up_port);
	mock_upstream_arg ma = {.listen_fd = up_lfd, .handle_count = 3};
	pthread_t up_th;
	pthread_create(&up_th, NULL, mock_socks5_echo_server, &ma);

	/* 2. Mullvad-Pool server */
	en_mullvad_pool pool;
	en_mullvad_pool_init(&pool);
	pool.count = 1;
	snprintf(pool.upstreams[0].name, sizeof(pool.upstreams[0].name), "mock-mullvad-001");
	snprintf(pool.upstreams[0].addr, sizeof(pool.upstreams[0].addr), "127.0.0.1");
	pool.upstreams[0].has_addr = true;
	pool.upstreams[0].port = up_port;
	pool.upstreams[0].healthy = true;

	uint16_t pool_port = 0;
	int pool_lfd = make_loopback_listener(&pool_port);
	pool_srv_arg pa = {.listen_fd = pool_lfd, .pool = &pool, .count = 3};
	pthread_t pool_th;
	pthread_create(&pool_th, NULL, pool_server_thread, &pa);

	/* 3. Shady-Relay server */
	en_shady_relay_cfg rcfg;
	char err[128];
	const char *rjson = "{\"user\":\"edgeuser\",\"pass\":\"s3cr3t!\"}";
	CHECK(en_shady_relay_load_config(rjson, strlen(rjson), &rcfg, err, sizeof(err)), "load shady-relay cfg");
	snprintf(rcfg.pool_host, sizeof(rcfg.pool_host), "127.0.0.1");
	rcfg.pool_port = pool_port;

	uint16_t relay_port = 0;
	int relay_lfd = make_loopback_listener(&relay_port);
	relay_srv_arg ra = {.listen_fd = relay_lfd, .cfg = &rcfg, .count = 4};
	pthread_t relay_th;
	pthread_create(&relay_th, NULL, relay_server_thread, &ra);

	/* 4. Edge-Router server */
	en_edge_router_cfg ecfg;
	memset(&ecfg, 0, sizeof(ecfg));
	snprintf(ecfg.relay_host, sizeof(ecfg.relay_host), "127.0.0.1");
	ecfg.relay_port = relay_port;
	snprintf(ecfg.relay_user, sizeof(ecfg.relay_user), "edgeuser");
	snprintf(ecfg.relay_pass, sizeof(ecfg.relay_pass), "s3cr3t!");

	en_classifier clf;
	en_classifier_init(&clf, 64);
	clf.custom_fn = mock_classify;
	en_family_pins pins;
	en_pins_init(&pins, 64);

	uint16_t router_port = 0;
	int router_lfd = make_loopback_listener(&router_port);
	router_srv_arg roa = {.listen_fd = router_lfd, .cfg = &ecfg, .clf = &clf, .pins = &pins, .count = 6};
	pthread_t router_th;
	pthread_create(&router_th, NULL, router_server_thread, &roa);

	/* Case A: SHADY domain via edge-router (no-auth) -> shady-relay -> mullvad-pool -> mock */
	int cfd = en_tcp_connect("127.0.0.1", router_port, AF_INET, 0, 2000);
	CHECK(cfd >= 0, "connect to edge-router");
	uint8_t dom[1 + 13] = {13, 's', 'h', 'a', 'd', 'y', '.', 'e', 'x', 'a', 'm', 'p', 'l', 'e'};
	uint8_t p443[2] = {0x01, 0xBB};
	uint8_t rep = 0xFF;
	CHECK(en_socks_client_connect_noauth(cfd, EN_SOCKS_ATYP_DOMAIN, dom, sizeof(dom), p443, &rep, 3000) == 0 &&
	          rep == EN_SOCKS_REP_OK,
	      "E2E shady domain chain connect");
	CHECK(en_write_all(cfd, "HELLO", 5, 2000) == 0, "E2E write payload");
	char rbuf[64] = {0};
	CHECK(en_read_exact(cfd, rbuf, strlen("OK:shady.example:443|HELLO"), 2000) == 0 &&
	          strcmp(rbuf, "OK:shady.example:443|HELLO") == 0,
	      "E2E echo payload got=%s", rbuf);
	close(cfd);

	/* Case B: SHADY domain via edge-router with RFC 1929 client key */
	cfd = en_tcp_connect("127.0.0.1", router_port, AF_INET, 0, 2000);
	CHECK(en_socks_client_connect_auth(cfd, "91a987e9ff5ccbd5", "", EN_SOCKS_ATYP_DOMAIN, dom, sizeof(dom), p443, &rep,
	                                   3000) == 0 &&
	          rep == EN_SOCKS_REP_OK,
	      "E2E shady domain with client-key auth");
	CHECK(en_write_all(cfd, "KEY!", 4, 2000) == 0, "E2E write payload 2");
	memset(rbuf, 0, sizeof(rbuf));
	CHECK(en_read_exact(cfd, rbuf, strlen("OK:shady.example:443|KEY!"), 2000) == 0 &&
	          strcmp(rbuf, "OK:shady.example:443|KEY!") == 0,
	      "E2E echo payload 2 got=%s", rbuf);
	close(cfd);

	/* Case C: ADULT domain refused with REP_NOT_ALLOWED (0x02) */
	cfd = en_tcp_connect("127.0.0.1", router_port, AF_INET, 0, 2000);
	uint8_t adom[1 + 13] = {13, 'a', 'd', 'u', 'l', 't', '.', 'e', 'x', 'a', 'm', 'p', 'l', 'e'};
	rep = 0xFF;
	CHECK(en_socks_client_connect_noauth(cfd, EN_SOCKS_ATYP_DOMAIN, adom, sizeof(adom), p443, &rep, 2000) < 0 &&
	          rep == EN_SOCKS_REP_NOT_ALLOWED,
	      "ADULT domain refused with 0x02 (got 0x%02x)", rep);
	close(cfd);

	/* Case D: Private literal IPv4 (127.0.0.1) refused with REP_NOT_ALLOWED */
	cfd = en_tcp_connect("127.0.0.1", router_port, AF_INET, 0, 2000);
	uint8_t lo4[4] = {127, 0, 0, 1};
	rep = 0xFF;
	CHECK(en_socks_client_connect_noauth(cfd, EN_SOCKS_ATYP_IPV4, lo4, 4, p443, &rep, 2000) < 0 &&
	          rep == EN_SOCKS_REP_NOT_ALLOWED,
	      "private literal IPv4 refused (got 0x%02x)", rep);
	close(cfd);

	/* Case E: Private literal IPv6 (::1) refused with REP_NOT_ALLOWED */
	cfd = en_tcp_connect("127.0.0.1", router_port, AF_INET, 0, 2000);
	uint8_t lo6[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
	rep = 0xFF;
	CHECK(en_socks_client_connect_noauth(cfd, EN_SOCKS_ATYP_IPV6, lo6, 16, p443, &rep, 2000) < 0 &&
	          rep == EN_SOCKS_REP_NOT_ALLOWED,
	      "private literal IPv6 refused (got 0x%02x)", rep);
	close(cfd);

	/* Case F: Bad auth version to edge-router -> 0x01 0x01 */
	cfd = en_tcp_connect("127.0.0.1", router_port, AF_INET, 0, 2000);
	uint8_t bad_g[3] = {0x05, 0x01, 0x02};
	uint8_t resp2[2];
	CHECK(en_write_all(cfd, bad_g, 3, 2000) == 0 && en_read_exact(cfd, resp2, 2, 2000) == 0 && resp2[1] == 0x02,
	      "edge-router offers method 2");
	uint8_t bad_a[3] = {0x05, 0x00, 0x00};
	CHECK(en_write_all(cfd, bad_a, 3, 2000) == 0 && en_read_exact(cfd, resp2, 2, 2000) == 0 && resp2[0] == 0x01 &&
	          resp2[1] == 0x01,
	      "edge-router rejects bad auth version");
	close(cfd);

	/* Case G: Shady-Relay direct auth rejection (wrong password) */
	cfd = en_tcp_connect("127.0.0.1", relay_port, AF_INET, 0, 2000);
	CHECK(en_socks_client_connect_auth(cfd, "edgeuser", "wrongpass", EN_SOCKS_ATYP_IPV4, lo4, 4, p443, &rep, 2000) < 0,
	      "shady-relay rejects wrong password");
	close(cfd);

	/* Case H: Shady-Relay IPv6 ATYP forwarding */
	cfd = en_tcp_connect("127.0.0.1", relay_port, AF_INET, 0, 2000);
	uint8_t v6[16] = {0x26, 0x06, 0x47, 0x00, 0x47, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0x11, 0x11};
	CHECK(en_socks_client_connect_auth(cfd, "edgeuser", "s3cr3t!", EN_SOCKS_ATYP_IPV6, v6, 16, p443, &rep, 3000) == 0 &&
	          rep == EN_SOCKS_REP_OK,
	      "shady-relay IPv6 ATYP forward");
	CHECK(en_write_all(cfd, "V6", 2, 2000) == 0, "shady-relay IPv6 write");
	memset(rbuf, 0, sizeof(rbuf));
	CHECK(en_read_exact(cfd, rbuf, strlen("OK:2606:4700:4700::1111:443|V6"), 2000) == 0 &&
	          strcmp(rbuf, "OK:2606:4700:4700::1111:443|V6") == 0,
	      "shady-relay IPv6 echo got=%s", rbuf);
	close(cfd);

	pthread_join(router_th, NULL);
	pthread_join(relay_th, NULL);
	pthread_join(pool_th, NULL);
	pthread_join(up_th, NULL);

	close(router_lfd);
	close(relay_lfd);
	close(pool_lfd);
	close(up_lfd);
	en_classifier_free(&clf);
	en_pins_free(&pins);
}

/* ---- 7. hw_app_module_v1 ABI Adapter Test --------------------------------------------------- */

extern const hw_app_module *hw_app_module_v1(void);

static void test_hw_module(void) {
	const hw_app_module *mod = hw_app_module_v1();
	CHECK(mod != NULL && mod->abi_version == HW_APP_ABI_VERSION && strcmp(mod->name, "edgenetd") == 0,
	      "hw_app_module_v1 descriptor");

	hw_app_host_ctx host;
	memset(&host, 0, sizeof(host));
	host.abi_version = HW_APP_ABI_VERSION;
	host.arg = "/home/dev/src/infra/byod/mullvad-pool.json";

	char err[256] = {0};
	void *st = mod->init(&host, err, sizeof(err));
	CHECK(st != NULL, "hw_module init with mullvad-pool.json: %s", err);
	if (!st) return;

	hw_app_http_resp resp;
	memset(&resp, 0, sizeof(resp));
	hw_app_http_req req;
	memset(&req, 0, sizeof(req));
	req.method = "GET";

	req.path = "/_netd/health";
	CHECK(mod->on_http(st, &req, &resp) == 1 && resp.status == 200 && strstr((char *)resp.body, "\"pool_upstreams\":41"),
	      "GET /_netd/health");

	req.path = "/_netd/pool";
	CHECK(mod->on_http(st, &req, &resp) == 1 && resp.status == 200 && strstr((char *)resp.body, "\"count\":41"),
	      "GET /_netd/pool");

	req.path = "/_netd/warp";
	CHECK(mod->on_http(st, &req, &resp) == 1 && resp.status == 200 && strstr((char *)resp.body, "\"v4\":["),
	      "GET /_netd/warp");

	req.path = "/_netd/classify";
	req.query = "host=www.bbc.co.uk";
	CHECK(mod->on_http(st, &req, &resp) == 1 && resp.status == 200 && strstr((char *)resp.body, "\"site_key\":\"bbc.co.uk\""),
	      "GET /_netd/classify");

	req.path = "/unrelated";
	CHECK(mod->on_http(st, &req, &resp) == 0, "passthrough unrelated path");

	CHECK(mod->allow_domain(st, "example.com") == -1, "allow_domain defers for clean");
	CHECK(mod->on_reload(st, err, sizeof(err)) == 0, "on_reload succeeds");

	free(resp.body);
	mod->destroy(st);
}

/* ---- 8. Adversarial / Malformed / Oversized Packet Fuzzing ---------------------------------- */

static void fuzz_socks_handler(int mode, const uint8_t *payload, size_t len) {
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return;
	if (len > 0) (void)send(sv[0], payload, len, MSG_NOSIGNAL);
	shutdown(sv[0], SHUT_WR);

	if (mode == 0) {
		en_edge_router_cfg cfg;
		memset(&cfg, 0, sizeof(cfg));
		snprintf(cfg.relay_host, sizeof(cfg.relay_host), "127.0.0.1");
		cfg.relay_port = 1;
		en_edge_router_handle_conn(&cfg, NULL, NULL, sv[1]);
	} else if (mode == 1) {
		en_shady_relay_cfg cfg;
		memset(&cfg, 0, sizeof(cfg));
		snprintf(cfg.user, sizeof(cfg.user), "u");
		snprintf(cfg.pass, sizeof(cfg.pass), "p");
		snprintf(cfg.pool_host, sizeof(cfg.pool_host), "127.0.0.1");
		cfg.pool_port = 1;
		en_shady_relay_handle_conn(&cfg, sv[1]);
	} else {
		en_mullvad_pool pool;
		en_mullvad_pool_init(&pool);
		en_mullvad_pool_handle_conn(&pool, sv[1]);
	}
	close(sv[0]);
}

static void test_adversarial_fuzzing(void) {
	/* 1. Deeply nested JSON (1000 levels) must fail cleanly without stack overflow */
	char deep[2004];
	memset(deep, '[', 1000);
	memset(deep + 1000, ']', 1000);
	deep[2000] = '\0';
	char err[128];
	CHECK(en_json_parse(deep, 2000, err, sizeof(err)) == NULL, "JSON depth limit rejects 1000 levels");

	const char *bad_json[] = {"", "{", "{\"a\":}", "\"unterminated", "\"\\u12\"", "{\"a\":1} trailing", "[1,2,]",
	                          "{\"a\":1e999999999999999999999999999999999999999999999999999999999999999}"};
	for (size_t i = 0; i < sizeof(bad_json) / sizeof(bad_json[0]); i++) {
		CHECK(en_json_parse(bad_json[i], strlen(bad_json[i]), err, sizeof(err)) == NULL, "reject bad JSON #%zu", i);
	}

	/* 2. Malformed & compression-loop DNS packets */
	uint8_t dns_loop[] = {0x12, 0x34, 0x81, 0x80, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
	                      0xc0, 0x0c, 0x00, 0x01, 0x00, 0x01, 0xc0, 0x0c, 0x00, 0x01, 0x00, 0x01,
	                      0x00, 0x00, 0x00, 0x3c, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00};
	CHECK(en_dns_blocked(dns_loop, sizeof(dns_loop)) == EN_DNS_UNUSABLE, "DNS truncated rdlen=0xffff rejected");

	uint8_t dns_bad_q[] = {0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0x40, 'a', 0x00, 0, 1, 0, 1};
	en_dns_question_t dq;
	CHECK(!en_dns_parse_question(dns_bad_q, sizeof(dns_bad_q), &dq), "DNS label > 63 rejected");

	/* Deterministic PRNG fuzz of DNS parsers (200 cases) */
	uint32_t seed = 0xDEADBEEFu;
	for (int iter = 0; iter < 200; iter++) {
		uint8_t buf[128];
		size_t n = (size_t)(seed % sizeof(buf));
		for (size_t j = 0; j < n; j++) {
			seed = seed * 1664525u + 1013904223u;
			buf[j] = (uint8_t)(seed >> 24);
		}
		(void)en_dns_blocked(buf, n);
		(void)en_dns_parse_question(buf, n, &dq);
		char ip[16];
		(void)en_dns_parse_first_a(buf, n, 0x1234, ip);
	}
	g_pass++; /* survived 200 DNS fuzz cases */

	/* 3. Adversarial SOCKS5 packets across all 3 daemons */
	const uint8_t p_empty[] = {0};
	const uint8_t p_badver[] = {0x04, 0x01, 0x00};
	const uint8_t p_nometh[] = {0x05, 0x01, 0x09};
	const uint8_t p_badcmd[] = {0x05, 0x01, 0x00, 0x05, 0x02, 0x00, 0x01, 1, 1, 1, 1, 0, 80};
	const uint8_t p_badatyp[] = {0x05, 0x01, 0x00, 0x05, 0x01, 0x00, 0x09, 1, 2, 3, 4};
	const uint8_t p_trunc_dom[] = {0x05, 0x01, 0x00, 0x05, 0x01, 0x00, 0x03, 0xff, 'a', 'b'};
	const uint8_t p_auth_trunc[] = {0x05, 0x01, 0x02, 0x01, 0xff, 'a', 'b'};

	for (int mode = 0; mode < 3; mode++) {
		fuzz_socks_handler(mode, p_empty, 0);
		fuzz_socks_handler(mode, p_badver, sizeof(p_badver));
		fuzz_socks_handler(mode, p_nometh, sizeof(p_nometh));
		fuzz_socks_handler(mode, p_badcmd, sizeof(p_badcmd));
		fuzz_socks_handler(mode, p_badatyp, sizeof(p_badatyp));
		fuzz_socks_handler(mode, p_trunc_dom, sizeof(p_trunc_dom));
		fuzz_socks_handler(mode, p_auth_trunc, sizeof(p_auth_trunc));
	}
	g_pass += 21; /* all 21 adversarial SOCKS5 vectors handled cleanly */
}

int main(void) {
	signal(SIGPIPE, SIG_IGN);

	test_warp_vectors();
	test_public_address();
	test_client_key_and_warp_config();
	test_warp_health_slow_and_state();
	test_dns_and_namegate();
	test_mullvad_pool_logic();
	test_e2e_socks5_chain();
	test_hw_module();
	test_adversarial_fuzzing();

	printf("edgenetd tests: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail == 0 ? 0 : 1;
}
