/*
 * dns.c - Zero-dependency DNS wire codec and UDP A-record resolver.
 */
#include "edgenetd.h"

#include <arpa/inet.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static inline uint16_t rd16(const uint8_t *p) {
	return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static inline void wr16(uint8_t *p, uint16_t v) {
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)(v & 0xffu);
}

static inline void wr32(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)((v >> 16) & 0xffu);
	p[2] = (uint8_t)((v >> 8) & 0xffu);
	p[3] = (uint8_t)(v & 0xffu);
}

size_t en_dns_wire_query(const char *name, uint16_t tid, uint8_t *out, size_t out_cap) {
	if (!name || !out || out_cap < 18) return 0;
	size_t nlen = strlen(name);
	while (nlen > 0 && name[nlen - 1] == '.') nlen--;

	size_t off = 0;
	wr16(out + 0, tid);
	wr16(out + 2, 0x0100u); /* RD=1 */
	wr16(out + 4, 1);       /* QDCOUNT=1 */
	wr16(out + 6, 0);
	wr16(out + 8, 0);
	wr16(out + 10, 0);
	off = 12;

	size_t i = 0;
	while (i <= nlen) {
		size_t start = i;
		while (i < nlen && name[i] != '.') i++;
		size_t llen = i - start;
		if (llen > 63) llen = 63;
		if (off + 1 + llen + 5 > out_cap) return 0;
		out[off++] = (uint8_t)llen;
		for (size_t k = 0; k < llen; k++) {
			unsigned char c = (unsigned char)name[start + k];
			out[off++] = (c < 0x80u) ? c : (uint8_t)'?';
		}
		if (i == nlen) break;
		i++; /* skip '.' */
	}
	if (off + 5 > out_cap) return 0;
	out[off++] = 0;         /* root label */
	wr16(out + off, 1);     /* QTYPE=A */
	wr16(out + off + 2, 1); /* QCLASS=IN */
	off += 4;
	return off;
}

static bool skip_dns_name(const uint8_t *buf, size_t len, size_t *off) {
	size_t steps = 0;
	while (*off < len) {
		if (++steps > 128) return false;
		uint8_t b = buf[*off];
		if ((b & 0xC0u) == 0xC0u) {
			if (*off + 2 > len) return false;
			*off += 2;
			return true;
		}
		if ((b & 0xC0u) != 0) return false; /* reserved label bits */
		if (b == 0) {
			*off += 1;
			return true;
		}
		if (*off + 1 + b > len) return false;
		*off += 1 + b;
	}
	return false;
}

en_dns_block_res en_dns_blocked(const uint8_t *resp, size_t len) {
	if (!resp || len < 12) return EN_DNS_UNUSABLE;
	uint8_t rcode = resp[3] & 0x0Fu;
	if (rcode == 5) return EN_DNS_UNUSABLE;    /* REFUSED */
	if (rcode == 3) return EN_DNS_NOT_BLOCKED; /* NXDOMAIN */
	if (rcode != 0) return EN_DNS_UNUSABLE;

	uint16_t qd = rd16(resp + 4);
	uint16_t an = rd16(resp + 6);
	size_t off = 12;
	for (uint16_t i = 0; i < qd; i++) {
		if (!skip_dns_name(resp, len, &off)) return EN_DNS_UNUSABLE;
		if (off + 4 > len) return EN_DNS_UNUSABLE;
		off += 4;
	}

	size_t ip_count = 0;
	bool all_zero = true;
	for (uint16_t i = 0; i < an; i++) {
		if (!skip_dns_name(resp, len, &off)) return EN_DNS_UNUSABLE;
		if (off + 10 > len) return EN_DNS_UNUSABLE;
		uint16_t rtype = rd16(resp + off);
		uint16_t rdlen = rd16(resp + off + 8);
		off += 10;
		if (off + rdlen > len) return EN_DNS_UNUSABLE;
		if (rtype == 1 && rdlen == 4) {
			ip_count++;
			if (resp[off] != 0 || resp[off + 1] != 0 || resp[off + 2] != 0 || resp[off + 3] != 0) {
				all_zero = false;
			}
		}
		off += rdlen;
	}
	if (ip_count == 0) return EN_DNS_NOT_BLOCKED;
	return all_zero ? EN_DNS_BLOCKED : EN_DNS_NOT_BLOCKED;
}

bool en_dns_parse_question(const uint8_t *msg, size_t len, en_dns_question_t *out) {
	if (!msg || !out || len < 17) return false;
	/* Must be QR=0, OPCODE=0 (msg[2] & 0xF8 == 0), QDCOUNT == 1 */
	if ((msg[2] & 0xF8u) != 0) return false;
	if (rd16(msg + 4) != 1) return false;

	size_t off = 12;
	size_t npos = 0;
	size_t labels = 0;
	while (true) {
		if (off >= len) return false;
		uint8_t n = msg[off++];
		if (n == 0) break;
		if (n > 63 || off + n > len) return false;
		if (labels > 0) {
			if (npos + 1 >= sizeof(out->name)) return false;
			out->name[npos++] = '.';
		}
		if (npos + n >= sizeof(out->name)) return false;
		for (uint8_t k = 0; k < n; k++) {
			uint8_t c = msg[off + k];
			out->name[npos++] = (c < 0x80u) ? (char)c : '?';
		}
		off += n;
		labels++;
	}
	if (labels == 0 || off + 4 > len) return false;
	out->name[npos] = '\0';
	out->qtype = rd16(msg + off);
	out->qclass = rd16(msg + off + 2);
	if (out->qclass != 1) return false;
	out->qend = off + 4;
	return true;
}

size_t en_dns_build_answer(const uint8_t *query, size_t qlen, size_t qend, const uint8_t *rr, size_t rr_len,
                           uint8_t *out, size_t out_cap) {
	if (!query || !out || qend < 12 || qend > qlen) return 0;
	size_t qpart = qend - 12;
	size_t total = 12 + qpart + rr_len;
	if (total > out_cap) return 0;
	out[0] = query[0];
	out[1] = query[1];
	wr16(out + 2, 0x8180u); /* QR=1, RD=1, RA=1, NOERROR */
	wr16(out + 4, 1);       /* QDCOUNT=1 */
	wr16(out + 6, rr_len ? 1 : 0);
	wr16(out + 8, 0);
	wr16(out + 10, 0);
	memcpy(out + 12, query + 12, qpart);
	if (rr && rr_len > 0) {
		memcpy(out + 12 + qpart, rr, rr_len);
	}
	return total;
}

size_t en_dns_build_sink_answer(const uint8_t *query, size_t qlen, size_t qend, uint16_t qtype, uint16_t sink_rtype,
                                const uint8_t *sink_addr, size_t sink_addr_len, uint8_t *out, size_t out_cap) {
	if (qtype != sink_rtype) {
		return en_dns_build_answer(query, qlen, qend, NULL, 0, out, out_cap);
	}
	if (!sink_addr || (sink_addr_len != 4 && sink_addr_len != 16)) return 0;
	uint8_t rr[32];
	rr[0] = 0xc0;
	rr[1] = 0x0c;
	wr16(rr + 2, qtype);
	wr16(rr + 4, 1); /* IN */
	wr32(rr + 6, EN_GATE_SHADY_TTL);
	wr16(rr + 10, (uint16_t)sink_addr_len);
	memcpy(rr + 12, sink_addr, sink_addr_len);
	return en_dns_build_answer(query, qlen, qend, rr, 12 + sink_addr_len, out, out_cap);
}

bool en_dns_parse_first_a(const uint8_t *resp, size_t len, uint16_t expected_tid, char out_ip[16]) {
	if (!resp || !out_ip || len < 12) return false;
	if (rd16(resp) != expected_tid) return false;
	uint16_t qd = rd16(resp + 4);
	uint16_t an = rd16(resp + 6);
	size_t off = 12;
	for (uint16_t i = 0; i < qd; i++) {
		if (!skip_dns_name(resp, len, &off)) return false;
		if (off + 4 > len) return false;
		off += 4;
	}
	for (uint16_t i = 0; i < an; i++) {
		if (!skip_dns_name(resp, len, &off)) return false;
		if (off + 10 > len) return false;
		uint16_t rtype = rd16(resp + off);
		uint16_t rdlen = rd16(resp + off + 8);
		off += 10;
		if (off + rdlen > len) return false;
		if (rtype == 1 && rdlen == 4) {
			snprintf(out_ip, 16, "%u.%u.%u.%u", resp[off], resp[off + 1], resp[off + 2], resp[off + 3]);
			return true;
		}
		off += rdlen;
	}
	return false;
}

bool en_dns_resolve_a_udp(const char *hostname, const char *server_ip, uint16_t server_port, int timeout_ms,
                          char out_ip[16]) {
	if (!hostname || !server_ip || !out_ip) return false;
	uint8_t qbuf[512];
	uint16_t tid = (uint16_t)((uint64_t)en_now_monotonic() * 1000003ULL ^ (uintptr_t)hostname);
	size_t qlen = en_dns_wire_query(hostname, tid, qbuf, sizeof(qbuf));
	if (qlen == 0) return false;

	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(server_port ? server_port : 53);
	if (inet_pton(AF_INET, server_ip, &sa.sin_addr) != 1) return false;

	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0) return false;

	bool ok = false;
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
		if (send(fd, qbuf, qlen, 0) == (ssize_t)qlen) {
			struct pollfd pfd = {.fd = fd, .events = POLLIN};
			int pr = poll(&pfd, 1, timeout_ms > 0 ? timeout_ms : 5000);
			if (pr > 0 && (pfd.revents & POLLIN)) {
				uint8_t rbuf[1500];
				ssize_t rlen = recv(fd, rbuf, sizeof(rbuf), 0);
				if (rlen > 0) {
					ok = en_dns_parse_first_a(rbuf, (size_t)rlen, tid, out_ip);
				}
			}
		}
	}
	close(fd);
	return ok;
}
