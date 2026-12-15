/*
 * shady_relay.c - Authenticated RFC 1929 SOCKS5 relay (replaces byod/shady-relay.py).
 */
#include "edgenetd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

bool en_shady_relay_load_config(const char *json_str, size_t len, en_shady_relay_cfg *cfg, char *err, size_t err_cap) {
	memset(cfg, 0, sizeof(*cfg));
	snprintf(cfg->listen_host, sizeof(cfg->listen_host), "0.0.0.0");
	cfg->listen_port = 1082;
	snprintf(cfg->pool_host, sizeof(cfg->pool_host), "127.0.0.1");
	cfg->pool_port = 1080;

	en_json *root = en_json_parse(json_str, len, err, err_cap);
	if (!root || root->type != EN_JSON_OBJECT) {
		en_json_free(root);
		if (err && err_cap && !err[0]) snprintf(err, err_cap, "shady-relay.json root must be object");
		return false;
	}
	const char *user = en_json_str(en_json_get(root, "user"));
	const char *pass = en_json_str(en_json_get(root, "pass"));
	if (!user || !pass) {
		en_json_free(root);
		if (err && err_cap) snprintf(err, err_cap, "shady-relay.json missing user or pass");
		return false;
	}
	snprintf(cfg->user, sizeof(cfg->user), "%s", user);
	snprintf(cfg->pass, sizeof(cfg->pass), "%s", pass);

	const char *ph = en_json_str(en_json_get(root, "pool_host"));
	if (ph && ph[0]) snprintf(cfg->pool_host, sizeof(cfg->pool_host), "%s", ph);
	int64_t pp = 0;
	if (en_json_is_int(en_json_get(root, "pool_port"), &pp) && pp > 0 && pp < 65536) {
		cfg->pool_port = (uint16_t)pp;
	}
	const char *lh = en_json_str(en_json_get(root, "listen_host"));
	if (lh && lh[0]) snprintf(cfg->listen_host, sizeof(cfg->listen_host), "%s", lh);
	int64_t lp = 0;
	if (en_json_is_int(en_json_get(root, "listen_port"), &lp) && lp > 0 && lp < 65536) {
		cfg->listen_port = (uint16_t)lp;
	}

	en_json_free(root);
	return true;
}

bool en_shady_relay_load_file(const char *path, en_shady_relay_cfg *cfg, char *err, size_t err_cap) {
	FILE *f = fopen(path, "rb");
	if (!f) {
		if (err && err_cap) snprintf(err, err_cap, "cannot open %s", path ? path : "(null)");
		return false;
	}
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	if (sz < 0 || sz > 1024 * 1024) {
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
	bool ok = en_shady_relay_load_config(buf, n, cfg, err, err_cap);
	free(buf);
	return ok;
}

void en_shady_relay_handle_conn(const en_shady_relay_cfg *cfg, int client_fd) {
	if (client_fd < 0 || !cfg) return;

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

	bool has_userpass = false;
	for (uint8_t i = 0; i < nmeth; i++) {
		if (methods[i] == 0x02) has_userpass = true;
	}
	if (ver != 0x05 || !has_userpass) {
		static const uint8_t rej[2] = {0x05, 0xff};
		(void)en_write_all(client_fd, rej, 2, EN_HANDSHAKE_TIMEOUT_MS);
		close(client_fd);
		return;
	}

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
	uint8_t user[255];
	if (ah[1] > 0 && en_read_exact(client_fd, user, ah[1], EN_HANDSHAKE_TIMEOUT_MS) < 0) {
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

	bool ok = (ah[0] == 0x01) && en_consttime_eq(user, ah[1], cfg->user, strlen(cfg->user)) &&
	          en_consttime_eq(pw, plen, cfg->pass, strlen(cfg->pass));
	uint8_t aresp[2] = {0x01, ok ? 0x00 : 0x01};
	if (en_write_all(client_fd, aresp, 2, EN_HANDSHAKE_TIMEOUT_MS) < 0 || !ok) {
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

	int pool_fd = en_tcp_connect(cfg->pool_host, cfg->pool_port, 0, 0, EN_POOL_CONNECT_TIMEOUT);
	if (pool_fd < 0) {
		(void)en_socks_send_reply(client_fd, EN_SOCKS_REP_FAIL, EN_HANDSHAKE_TIMEOUT_MS);
		close(client_fd);
		return;
	}

	uint8_t remote_rep = EN_SOCKS_REP_FAIL;
	int rc = en_socks_client_connect_noauth(pool_fd, req.atyp, req.raw_addr, req.raw_addr_len, req.port_raw,
	                                        &remote_rep, EN_POOL_CONNECT_TIMEOUT);
	if (rc < 0) {
		(void)en_socks_send_reply(client_fd, remote_rep ? remote_rep : EN_SOCKS_REP_FAIL, EN_HANDSHAKE_TIMEOUT_MS);
		close(pool_fd);
		close(client_fd);
		return;
	}

	if (en_socks_send_reply(client_fd, EN_SOCKS_REP_OK, EN_HANDSHAKE_TIMEOUT_MS) == 0) {
		en_tcp_splice(client_fd, pool_fd);
	}
	close(pool_fd);
	close(client_fd);
}
