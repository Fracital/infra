/*
 * ipfilter.c - Public unicast address classification matching Python ipaddress.
 */
#include "edgenetd.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <string.h>

static bool ipv4_is_public(uint32_t ip) {
	/* Reject non-global / private / loopback / link-local / multicast / reserved ranges. */
	if ((ip & 0xff000000u) == 0x00000000u) return false; /* 0.0.0.0/8 */
	if ((ip & 0xff000000u) == 0x0a000000u) return false; /* 10.0.0.0/8 */
	if ((ip & 0xffc00000u) == 0x64400000u) return false; /* 100.64.0.0/10 (CGNAT) */
	if ((ip & 0xff000000u) == 0x7f000000u) return false; /* 127.0.0.0/8 (loopback) */
	if ((ip & 0xffff0000u) == 0xa9fe0000u) return false; /* 169.254.0.0/16 (link-local) */
	if ((ip & 0xfff00000u) == 0xac100000u) return false; /* 172.16.0.0/12 */
	if ((ip & 0xffffff00u) == 0xc0000000u) {             /* 192.0.0.0/24 */
		if (ip != 0xc0000009u && ip != 0xc000000au) return false;
	}
	if ((ip & 0xffffff00u) == 0xc0000200u) return false; /* 192.0.2.0/24 (TEST-NET-1) */
	if ((ip & 0xffff0000u) == 0xc0a80000u) return false; /* 192.168.0.0/16 */
	if ((ip & 0xfffe0000u) == 0xc6120000u) return false; /* 198.18.0.0/15 (benchmark) */
	if ((ip & 0xffffff00u) == 0xc6336400u) return false; /* 198.51.100.0/24 (TEST-NET-2) */
	if ((ip & 0xffffff00u) == 0xcb007100u) return false; /* 203.0.113.0/24 (TEST-NET-3) */
	if ((ip & 0xf0000000u) == 0xe0000000u) return false; /* 224.0.0.0/4 (multicast) */
	if ((ip & 0xf0000000u) == 0xf0000000u) return false; /* 240.0.0.0/4 (reserved + broadcast) */
	return true;
}

static bool ipv6_is_public(const uint8_t b[16]) {
	/* Teredo: 2001:0000::/32 -> always refused */
	if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x00 && b[3] == 0x00) {
		return false;
	}
	/* IPv4-mapped ::ffff:0:0/96 */
	static const uint8_t v4mapped_prefix[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
	if (memcmp(b, v4mapped_prefix, 12) == 0) {
		uint32_t v4 = ((uint32_t)b[12] << 24) | ((uint32_t)b[13] << 16) | ((uint32_t)b[14] << 8) | b[15];
		return ipv4_is_public(v4);
	}
	/* 6to4: 2002::/16 */
	if (b[0] == 0x20 && b[1] == 0x02) {
		uint32_t v4 = ((uint32_t)b[2] << 24) | ((uint32_t)b[3] << 16) | ((uint32_t)b[4] << 8) | b[5];
		return ipv4_is_public(v4);
	}
	/* NAT64 well-known prefix: 64:ff9b::/96 */
	static const uint8_t nat64_prefix[12] = {0x00, 0x64, 0xff, 0x9b, 0, 0, 0, 0, 0, 0, 0, 0};
	if (memcmp(b, nat64_prefix, 12) == 0) {
		uint32_t v4 = ((uint32_t)b[12] << 24) | ((uint32_t)b[13] << 16) | ((uint32_t)b[14] << 8) | b[15];
		return ipv4_is_public(v4);
	}
	/* Multicast ff00::/8 */
	if (b[0] == 0xff) return false;
	/* Link-local fe80::/10 */
	if (b[0] == 0xfe && (b[1] & 0xc0u) == 0x80u) return false;
	/* Unique local fc00::/7 */
	if ((b[0] & 0xfeu) == 0xfcu) return false;
	/* Documentation 2001:db8::/32 */
	if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x0d && b[3] == 0xb8) return false;
	/* Benchmarking 2001:2::/48 */
	if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x00 && b[3] == 0x02 && b[4] == 0x00 && b[5] == 0x00) return false;
	/* ORCHID 2001:10::/28 and ORCHIDv2 2001:20::/28 */
	if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x00 && ((b[3] & 0xf0u) == 0x10u || (b[3] & 0xf0u) == 0x20u)) {
		return false;
	}
	/* Global unicast is 2000::/3 (2000:: to 3fff::) */
	if ((b[0] & 0xe0u) != 0x20u) return false;
	return true;
}

static void strip_zone_and_brackets(const char *text, char *buf, size_t cap) {
	if (!text || cap == 0) return;
	size_t len = strlen(text);
	const char *start = text;
	if (len >= 2 && start[0] == '[' && start[len - 1] == ']') {
		start++;
		len -= 2;
	}
	const char *pct = (const char *)memchr(start, '%', len);
	if (pct) {
		len = (size_t)(pct - start);
	}
	if (len >= cap) len = cap - 1;
	memcpy(buf, start, len);
	buf[len] = '\0';
}

bool en_public_address(const char *text) {
	if (!text || !*text) return false;
	char buf[128];
	/* Match edge-router.py: split("%", 1)[0], do not strip brackets here */
	const char *pct = strchr(text, '%');
	size_t len = pct ? (size_t)(pct - text) : strlen(text);
	if (len == 0 || len >= sizeof(buf)) return false;
	memcpy(buf, text, len);
	buf[len] = '\0';

	struct in_addr a4;
	if (inet_pton(AF_INET, buf, &a4) == 1) {
		return ipv4_is_public(ntohl(a4.s_addr));
	}
	struct in6_addr a6;
	if (inet_pton(AF_INET6, buf, &a6) == 1) {
		return ipv6_is_public(a6.s6_addr);
	}
	return false;
}

bool en_is_loopback_ip(const char *text) {
	if (!text || !*text) return false;
	char buf[128];
	strip_zone_and_brackets(text, buf, sizeof(buf));
	struct in_addr a4;
	if (inet_pton(AF_INET, buf, &a4) == 1) {
		return (ntohl(a4.s_addr) & 0xff000000u) == 0x7f000000u;
	}
	struct in6_addr a6;
	if (inet_pton(AF_INET6, buf, &a6) == 1) {
		static const uint8_t lo6[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
		return memcmp(a6.s6_addr, lo6, 16) == 0;
	}
	return false;
}

bool en_is_ip_literal(const char *text, int *family_out) {
	if (!text || !*text) return false;
	char buf[128];
	strip_zone_and_brackets(text, buf, sizeof(buf));
	struct in_addr a4;
	if (inet_pton(AF_INET, buf, &a4) == 1) {
		if (family_out) *family_out = AF_INET;
		return true;
	}
	struct in6_addr a6;
	if (inet_pton(AF_INET6, buf, &a6) == 1) {
		if (family_out) *family_out = AF_INET6;
		return true;
	}
	return false;
}
