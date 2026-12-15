/*
 * edgenetd.h - Consolidated zero-dependency C11 network daemons for holyWisp/infra.
 *
 * Implements:
 *   1. edge-router  (classifying SOCKS5 router, WARP proxy/kernel modes, DNS NameGate)
 *   2. shady-relay  (authenticated RFC 1929 SOCKS5 relay to local pool)
 *   3. mullvad-pool (health-checked round-robin Mullvad SOCKS5 pool)
 *   4. hw_app_module_v1 adapter for in-process holyWisp hosting
 */
#ifndef EDGENETD_H
#define EDGENETD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Shared constants ----------------------------------------------------------------------- */

#define EN_VERDICT_TTL_SEC       300.0
#define EN_NEGATIVE_TTL_SEC      30.0
#define EN_DOH_TIMEOUT_MS        2500
#define EN_CONNECT_TIMEOUT_MS    10000
#define EN_V6_WAIT_MS            3000
#define EN_RELAY_TIMEOUT_MS      10000
#define EN_HANDSHAKE_TIMEOUT_MS  10000
#define EN_MAX_CACHE             50000
#define EN_PIN_RETRY_SEC         300.0
#define EN_PIN_TTL_SEC           900.0
#define EN_MAX_PINS              20000

#define EN_GATE_VERDICT_MS       1000
#define EN_GATE_UPSTREAM_MS      900
#define EN_GATE_SHADY_TTL        60

#define EN_PROBE_TIMEOUT_MS      5000
#define EN_PROBE_INTERVAL_SEC    15.0
#define EN_PROBE_DEAD_AFTER      2
#define EN_PROBE_READ_MAX        8192

#define EN_SLOW_INTERVAL_SEC     120.0
#define EN_SLOW_TIMEOUT_SEC      8.0
#define EN_SLOW_FLOOR_SEC        1.0
#define EN_SLOW_FACTOR           4.0
#define EN_SLOW_ROUNDS           2
#define EN_SLOW_CLEAR_ROUNDS     2

#define EN_POOL_HEALTH_INTERVAL  30.0
#define EN_POOL_HEALTH_TIMEOUT   5000
#define EN_POOL_FAIL_COOLDOWN    45.0
#define EN_POOL_CONNECT_TIMEOUT  10000
#define EN_POOL_DNS_REFRESH      300.0
#define EN_POOL_RELAYS_REFRESH   3600.0

#define EN_WARP_STATE_DEFAULT    "/run/abulxt-edge-router/warp.json"

#define EN_MAX_TUNNELS           64
#define EN_MAX_SLOW_TARGETS      32
#define EN_MAX_BYPASS            256
#define EN_MAX_UPSTREAMS         256
#define EN_MAX_CITIES            32
#define EN_MAX_DNS_UPSTREAMS     8
#define EN_MAX_HOST              256
#define EN_TUNNEL_NAME_MAX       16

/* SOCKS5 reply codes (RFC 1928) */
#define EN_SOCKS_REP_OK          0x00
#define EN_SOCKS_REP_FAIL        0x01
#define EN_SOCKS_REP_NOT_ALLOWED 0x02
#define EN_SOCKS_REP_NET_UNREACH 0x03
#define EN_SOCKS_REP_UNREACH     0x04
#define EN_SOCKS_REP_REFUSED     0x05
#define EN_SOCKS_REP_TTL         0x06
#define EN_SOCKS_REP_CMD         0x07
#define EN_SOCKS_REP_ATYP        0x08

/* SOCKS5 address types */
#define EN_SOCKS_ATYP_IPV4       0x01
#define EN_SOCKS_ATYP_DOMAIN     0x03
#define EN_SOCKS_ATYP_IPV6       0x04

/* ---- BLAKE2b (RFC 7693) --------------------------------------------------------------------- */

void en_blake2b(uint8_t *out, size_t outlen, const void *in, size_t inlen);
uint64_t en_rendezvous_score(const char *key, const char *name);

/* ---- Minimal JSON DOM (zero external deps) -------------------------------------------------- */

typedef enum en_json_type {
	EN_JSON_NULL = 0,
	EN_JSON_BOOL,
	EN_JSON_INT,
	EN_JSON_DOUBLE,
	EN_JSON_STRING,
	EN_JSON_ARRAY,
	EN_JSON_OBJECT
} en_json_type;

typedef struct en_json en_json;

struct en_json {
	en_json_type type;
	char *key; /* non-NULL only for object members */
	union {
		bool b;
		int64_t i;
		double d;
		struct {
			char *s;
			size_t len;
		} str;
		struct {
			en_json **items;
			size_t count;
			size_t cap;
		} arr;
	} v;
};

en_json *en_json_parse(const char *src, size_t len, char *err, size_t err_cap);
void en_json_free(en_json *j);
const en_json *en_json_get(const en_json *obj, const char *key);
const char *en_json_str(const en_json *j);
bool en_json_is_int(const en_json *j, int64_t *out);
bool en_json_is_bool(const en_json *j, bool *out);

/* ---- IP filter (public unicast check matching Python ipaddress) ----------------------------- */

bool en_public_address(const char *text);
bool en_is_loopback_ip(const char *text);
bool en_is_ip_literal(const char *text, int *family_out);

/* ---- DNS wire codec & UDP A-record resolver ------------------------------------------------- */

typedef enum en_dns_block_res {
	EN_DNS_UNUSABLE = -1,
	EN_DNS_NOT_BLOCKED = 0,
	EN_DNS_BLOCKED = 1
} en_dns_block_res;

typedef struct en_dns_question_t {
	char name[EN_MAX_HOST];
	uint16_t qtype;
	uint16_t qclass;
	size_t qend;
} en_dns_question_t;

/* Build DNS A-record query wire bytes. Returns length or 0 on error. */
size_t en_dns_wire_query(const char *name, uint16_t tid, uint8_t *out, size_t out_cap);

/* Inspect Gateway DoH response for policy block (A 0.0.0.0). */
en_dns_block_res en_dns_blocked(const uint8_t *resp, size_t len);

/* Parse a 1-question IN DNS query. Returns true on valid query. */
bool en_dns_parse_question(const uint8_t *msg, size_t len, en_dns_question_t *out);

/* Build NOERROR reply with 0 or 1 sink record. Returns reply length or 0 on error. */
size_t en_dns_build_answer(const uint8_t *query, size_t qlen, size_t qend, const uint8_t *rr, size_t rr_len,
                           uint8_t *out, size_t out_cap);
size_t en_dns_build_sink_answer(const uint8_t *query, size_t qlen, size_t qend, uint16_t qtype, uint16_t sink_rtype,
                                const uint8_t *sink_addr, size_t sink_addr_len, uint8_t *out, size_t out_cap);

/* Parse first A record from a DNS response with matching TID. */
bool en_dns_parse_first_a(const uint8_t *resp, size_t len, uint16_t expected_tid, char out_ip[16]);

/* Resolve A record via UDP against a specific DNS server (e.g. 100.64.0.3:53). */
bool en_dns_resolve_a_udp(const char *hostname, const char *server_ip, uint16_t server_port, int timeout_ms,
                          char out_ip[16]);

/* ---- SOCKS5 (RFC 1928 + RFC 1929) ----------------------------------------------------------- */

typedef struct en_socks_req {
	uint8_t atyp;
	uint8_t raw_addr[260]; /* IPv4: 4B, IPv6: 16B, Domain: [len][bytes] */
	size_t raw_addr_len;
	char host[EN_MAX_HOST];
	uint16_t port;
	uint8_t port_raw[2];
} en_socks_req;

/* Constant-time byte comparison. Returns true iff equal and same length. */
bool en_consttime_eq(const void *a, size_t alen, const void *b, size_t blen);

/* Low-level timed socket I/O */
int en_read_exact(int fd, void *buf, size_t n, int timeout_ms);
int en_write_all(int fd, const void *buf, size_t n, int timeout_ms);
int en_tcp_connect(const char *ip, uint16_t port, int family, uint32_t so_mark, int timeout_ms);
int en_socks_send_reply(int fd, uint8_t rep, int timeout_ms);

/* Server-side SOCKS5 helpers */
int en_socks_read_connect(int fd, en_socks_req *req, uint8_t *rep_err, int timeout_ms);

/* Client-side SOCKS5 helpers */
int en_socks_client_connect_noauth(int fd, uint8_t atyp, const uint8_t *raw_addr, size_t raw_addr_len,
                                   const uint8_t port_raw[2], uint8_t *remote_rep, int timeout_ms);
int en_socks_client_connect_auth(int fd, const char *user, const char *pass, uint8_t atyp, const uint8_t *raw_addr,
                                 size_t raw_addr_len, const uint8_t port_raw[2], uint8_t *remote_rep, int timeout_ms);

/* Bidirectional TCP splice between two fds until EOF/error. */
void en_tcp_splice(int fd_a, int fd_b);

/* ---- WARP kernel mode, rendezvous hashing, slow-path tracking, bypass ----------------------- */

typedef struct en_warp_tunnel {
	char name[EN_TUNNEL_NAME_MAX];
	uint32_t mark;
	bool probed[2];        /* [0]=IPv4, [1]=IPv6 */
	bool up[2];
	int fails[2];
	int slow_rounds[2];
	int clean_rounds[2];
	bool slow_out[2];
} en_warp_tunnel;

typedef struct en_warp_bypass {
	char exact[EN_MAX_BYPASS][EN_MAX_HOST];
	size_t exact_count;
	char suffixes[EN_MAX_BYPASS][EN_MAX_HOST];
	size_t suffix_count;
} en_warp_bypass;

typedef struct en_warp_tunnels {
	en_warp_tunnel tunnels[EN_MAX_TUNNELS];
	size_t count;
	char probe_v4[64];
	char probe_v6[64];
	char state_path[256];
	char slow_targets[EN_MAX_SLOW_TARGETS][EN_MAX_HOST];
	size_t slow_target_count;
} en_warp_tunnels;

/* Approximate registrable domain matching warp_vectors.json. */
void en_site_key(const char *host, char *out, size_t out_cap);

/* Validate 16 lowercase hex client key. Returns true and copies to out[17] if valid. */
bool en_client_key_valid(const uint8_t *uname, size_t ulen, char out[17]);

/* Format "<client>/<site>" or "<site>". */
void en_warp_key(const char *client, const char *site, char *out, size_t out_cap);

/* Validate and parse WARP proxy endpoint ("127.0.0.1:40000" or "[::1]:40000"). */
bool en_warp_endpoint_parse(const char *text, char host_out[64], uint16_t *port_out);

/* Validate tunnel name (1..15 of [A-Za-z0-9_.-]) and slow target hostname. */
bool en_tunnel_name_valid(const char *name);
bool en_slow_target_valid(const char *host);

/* Parse warp_bypass JSON array. Returns false on invalid entry. */
bool en_warp_bypass_load(const en_json *arr, en_warp_bypass *out, char *err, size_t err_cap);
bool en_bypasses_warp(const en_warp_bypass *bp, const char *host);

/* Parse warp_tunnels JSON array. Returns false on invalid entry. */
bool en_warp_tunnels_load(const en_json *arr, en_warp_tunnels *wt, char *err, size_t err_cap);

/* Tunnel health, selection, slow-path verdict, trace check, and atomic warp.json writer. */
bool en_trace_says_warp(const uint8_t *data, size_t len);
size_t en_warp_healthy(const en_warp_tunnels *wt, int fam_idx, size_t *out_indices, size_t max_out);
const en_warp_tunnel *en_warp_pick(const en_warp_tunnels *wt, const char *key, int fam_idx);
void en_warp_record(en_warp_tunnels *wt, const char *name, int fam_idx, bool ok);

/*
 * Slow verdict for one host: times[i] < 0 means timeout/no handshake (None).
 * Sets slow_out_mask[i] = true for each slow tunnel.
 */
void en_slow_verdict(const double *times, size_t count, bool *slow_out_mask);

/*
 * Apply one slow-path round for a family (fam_idx: 0=v4, 1=v6).
 * host_times is an array of num_hosts rows, each row having wt->count doubles (<0 = None, NaN = not judged).
 */
void en_warp_slow_round(en_warp_tunnels *wt, int fam_idx, const double *const *host_times, size_t num_hosts);

/* Atomically write warp.json (mode 0640). Returns true on success or if state_path is empty. */
bool en_warp_write_state(const en_warp_tunnels *wt);

/* ---- Edge Router (Classifier, FamilyPins, NameGate, SOCKS5 server) -------------------------- */

typedef enum en_verdict {
	EN_VERDICT_CLEAN = 0,
	EN_VERDICT_SHADY = 1,
	EN_VERDICT_ADULT = 2
} en_verdict;

/* Optional custom classifier callback (for tests or external DoH transport). */
typedef en_verdict (*en_classify_fn)(const char *host, void *ud, bool *is_error_out);

typedef struct en_classifier_entry {
	char host[EN_MAX_HOST];
	en_verdict verdict;
	double expires_at;
	bool used;
} en_classifier_entry;

typedef struct en_classifier {
	char doh_adult[128];
	char doh_shady[128];
	char doh_plain[128];
	en_classify_fn custom_fn;
	void *custom_ud;
	en_classifier_entry *entries;
	size_t cap;
	size_t count;
} en_classifier;

void en_classifier_init(en_classifier *clf, size_t max_entries);
void en_classifier_free(en_classifier *clf);
en_verdict en_classifier_verdict(en_classifier *clf, const char *host, double now_sec);
void en_classifier_put(en_classifier *clf, const char *host, en_verdict v, double now_sec, double ttl_sec);

typedef struct en_pin_entry {
	char host[EN_MAX_HOST];
	double pinned_at;
	double retry_at;
	uint64_t seq; /* insertion order for oldest-first eviction */
	bool used;
} en_pin_entry;

typedef struct en_family_pins {
	en_pin_entry *entries;
	size_t cap;
	size_t count;
	uint64_t next_seq;
} en_family_pins;

void en_pins_init(en_family_pins *pins, size_t max_entries);
void en_pins_free(en_family_pins *pins);
bool en_pins_hides_v6(en_family_pins *pins, const char *host, double now_sec);
bool en_pins_v4_first(en_family_pins *pins, const char *host, double now_sec);
void en_pins_landed(en_family_pins *pins, const char *host, int family, bool tried_v6, bool fell_back, double now_sec);

typedef struct en_edge_router_cfg {
	char doh_adult[128];
	char doh_shady[128];
	char doh_plain[128];
	char relay_host[64];
	uint16_t relay_port;
	char relay_user[128];
	char relay_pass[128];
	bool has_warp_proxy;
	char warp_proxy_host[64];
	uint16_t warp_proxy_port;
	bool has_warp_kernel;
	en_warp_tunnels warp_kernel;
	bool warp_fallback_direct;
	en_warp_bypass warp_bypass;
	uint16_t dns_port;
	bool gate_adult;
	char dns_upstreams[EN_MAX_DNS_UPSTREAMS][64];
	uint16_t dns_upstream_ports[EN_MAX_DNS_UPSTREAMS];
	size_t dns_upstream_count;
} en_edge_router_cfg;

bool en_edge_router_load_config(const char *json_str, size_t len, en_edge_router_cfg *cfg, char *err, size_t err_cap);
bool en_edge_router_load_file(const char *path, en_edge_router_cfg *cfg, char *err, size_t err_cap);

/* NameGate: decide if a DNS query should be answered locally (sink or empty AAAA). */
size_t en_namegate_handle_query(en_classifier *clf, en_family_pins *pins, const en_edge_router_cfg *cfg,
                                const uint8_t *query, size_t qlen, uint8_t *resp_out, size_t resp_cap, double now_sec,
                                bool *handled_locally);

/* Handle one edge-router SOCKS5 client connection on client_fd (takes ownership / closes fd). */
void en_edge_router_handle_conn(const en_edge_router_cfg *cfg, en_classifier *clf, en_family_pins *pins, int client_fd);

/* ---- Shady Relay (authenticated SOCKS5 relay on amph :1082) --------------------------------- */

typedef struct en_shady_relay_cfg {
	char user[128];
	char pass[128];
	char listen_host[64];
	uint16_t listen_port;
	char pool_host[64];
	uint16_t pool_port;
} en_shady_relay_cfg;

bool en_shady_relay_load_config(const char *json_str, size_t len, en_shady_relay_cfg *cfg, char *err, size_t err_cap);
bool en_shady_relay_load_file(const char *path, en_shady_relay_cfg *cfg, char *err, size_t err_cap);

/* Handle one shady-relay SOCKS5 client connection on client_fd (closes client_fd). */
void en_shady_relay_handle_conn(const en_shady_relay_cfg *cfg, int client_fd);

/* ---- Mullvad Pool (health-checked round-robin SOCKS5 pool on amph :1080) -------------------- */

typedef struct en_mullvad_upstream {
	char name[EN_MAX_HOST];
	char addr[64];
	bool has_addr;
	uint16_t port;
	char city[16];
	bool healthy;
	double down_until;
} en_mullvad_upstream;

typedef struct en_mullvad_pool {
	en_mullvad_upstream upstreams[EN_MAX_UPSTREAMS];
	size_t count;
	size_t idx;
	char cities[EN_MAX_CITIES][16];
	size_t city_count;
	char dns_server[64];
	uint16_t dns_port;
	char listen_host[64];
	uint16_t listen_port;
} en_mullvad_pool;

void en_mullvad_pool_init(en_mullvad_pool *pool);
bool en_mullvad_pool_load_config(const char *json_str, size_t len, en_mullvad_pool *pool, char *err, size_t err_cap);
bool en_mullvad_pool_load_file(const char *path, en_mullvad_pool *pool, char *err, size_t err_cap);

/* Parse Mullvad relay directory JSON array and reconcile into pool (preserving addr/health). */
bool en_mullvad_pool_sync_directory(en_mullvad_pool *pool, const char *dir_json, size_t len);

/* Pool health, selection, and TCP probe. */
bool en_mullvad_upstream_available(const en_mullvad_upstream *up, double now_sec);
void en_mullvad_upstream_mark_down(en_mullvad_upstream *up, double now_sec);
en_mullvad_upstream *en_mullvad_pool_next(en_mullvad_pool *pool, double now_sec);
bool en_mullvad_upstream_probe(en_mullvad_upstream *up, int timeout_ms, double now_sec);

/* Handle one mullvad-pool SOCKS5 client connection on client_fd (closes client_fd). */
void en_mullvad_pool_handle_conn(en_mullvad_pool *pool, int client_fd);

/* ---- Monotonic clock helper ----------------------------------------------------------------- */

double en_now_monotonic(void);

#ifdef __cplusplus
}
#endif

#endif /* EDGENETD_H */
