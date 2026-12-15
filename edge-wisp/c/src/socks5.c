/*
 * socks5.c - RFC 1928 / RFC 1929 SOCKS5 codec, timed socket I/O, and TCP splice.
 */
#define _POSIX_C_SOURCE 200809L
#include "edgenetd.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef SO_MARK
#define SO_MARK 36
#endif

double en_now_monotonic(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

bool en_consttime_eq(const void *a, size_t alen, const void *b, size_t blen) {
	if (alen != blen) return false;
	const uint8_t *pa = (const uint8_t *)a;
	const uint8_t *pb = (const uint8_t *)b;
	uint8_t diff = 0;
	for (size_t i = 0; i < alen; i++) {
		diff |= (uint8_t)(pa[i] ^ pb[i]);
	}
	return diff == 0;
}

int en_read_exact(int fd, void *buf, size_t n, int timeout_ms) {
	uint8_t *p = (uint8_t *)buf;
	size_t got = 0;
	double deadline = (timeout_ms > 0) ? (en_now_monotonic() + (double)timeout_ms / 1000.0) : 0.0;

	while (got < n) {
		if (timeout_ms > 0) {
			double rem = (deadline - en_now_monotonic()) * 1000.0;
			if (rem <= 0.0) return -ETIMEDOUT;
			struct pollfd pfd = {.fd = fd, .events = POLLIN};
			int pr = poll(&pfd, 1, (int)rem + 1);
			if (pr == 0) return -ETIMEDOUT;
			if (pr < 0) {
				if (errno == EINTR) continue;
				return -errno;
			}
		}
		ssize_t r = recv(fd, p + got, n - got, 0);
		if (r == 0) return -ECONNRESET;
		if (r < 0) {
			if (errno == EINTR) continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
			return -errno;
		}
		got += (size_t)r;
	}
	return 0;
}

int en_write_all(int fd, const void *buf, size_t n, int timeout_ms) {
	const uint8_t *p = (const uint8_t *)buf;
	size_t sent = 0;
	double deadline = (timeout_ms > 0) ? (en_now_monotonic() + (double)timeout_ms / 1000.0) : 0.0;

	while (sent < n) {
		if (timeout_ms > 0) {
			double rem = (deadline - en_now_monotonic()) * 1000.0;
			if (rem <= 0.0) return -ETIMEDOUT;
			struct pollfd pfd = {.fd = fd, .events = POLLOUT};
			int pr = poll(&pfd, 1, (int)rem + 1);
			if (pr == 0) return -ETIMEDOUT;
			if (pr < 0) {
				if (errno == EINTR) continue;
				return -errno;
			}
		}
		ssize_t w = send(fd, p + sent, n - sent, MSG_NOSIGNAL);
		if (w < 0) {
			if (errno == EINTR) continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
			return -errno;
		}
		sent += (size_t)w;
	}
	return 0;
}

int en_tcp_connect(const char *ip, uint16_t port, int family, uint32_t so_mark, int timeout_ms) {
	if (!ip || port == 0) return -EINVAL;
	struct sockaddr_storage ss;
	socklen_t slen = 0;
	memset(&ss, 0, sizeof(ss));

	if (family == 0 || family == AF_INET) {
		struct sockaddr_in *s4 = (struct sockaddr_in *)&ss;
		if (inet_pton(AF_INET, ip, &s4->sin_addr) == 1) {
			s4->sin_family = AF_INET;
			s4->sin_port = htons(port);
			family = AF_INET;
			slen = sizeof(*s4);
		}
	}
	if (slen == 0 && (family == 0 || family == AF_INET6)) {
		struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&ss;
		if (inet_pton(AF_INET6, ip, &s6->sin6_addr) == 1) {
			s6->sin6_family = AF_INET6;
			s6->sin6_port = htons(port);
			family = AF_INET6;
			slen = sizeof(*s6);
		}
	}
	if (slen == 0) return -EINVAL;

	int fd = socket(family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0) return -errno;

	int one = 1;
	(void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	if (so_mark != 0) {
		if (setsockopt(fd, SOL_SOCKET, SO_MARK, &so_mark, sizeof(so_mark)) < 0) {
			int err = errno;
			close(fd);
			return -err;
		}
	}

	int rc = connect(fd, (struct sockaddr *)&ss, slen);
	if (rc < 0 && errno != EINPROGRESS) {
		int err = errno;
		close(fd);
		return -err;
	}
	if (rc < 0) {
		struct pollfd pfd = {.fd = fd, .events = POLLOUT};
		int pr = poll(&pfd, 1, timeout_ms > 0 ? timeout_ms : 10000);
		if (pr <= 0) {
			int err = (pr == 0) ? ETIMEDOUT : errno;
			close(fd);
			return -err;
		}
		int so_err = 0;
		socklen_t errlen = sizeof(so_err);
		if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &errlen) < 0 || so_err != 0) {
			int err = so_err ? so_err : errno;
			close(fd);
			return -err;
		}
	}
	return fd;
}

int en_socks_send_reply(int fd, uint8_t rep, int timeout_ms) {
	uint8_t msg[10] = {0x05, rep, 0x00, 0x01, 0, 0, 0, 0, 0, 0};
	return en_write_all(fd, msg, sizeof(msg), timeout_ms);
}

int en_socks_read_connect(int fd, en_socks_req *req, uint8_t *rep_err, int timeout_ms) {
	if (!req) return -EINVAL;
	memset(req, 0, sizeof(*req));
	if (rep_err) *rep_err = EN_SOCKS_REP_FAIL;

	uint8_t hdr[4];
	int rc = en_read_exact(fd, hdr, 4, timeout_ms);
	if (rc < 0) return rc;

	if (hdr[0] != 0x05 || hdr[1] != 0x01) {
		if (rep_err) *rep_err = EN_SOCKS_REP_CMD;
		return -EPROTONOSUPPORT;
	}

	req->atyp = hdr[3];
	if (req->atyp == EN_SOCKS_ATYP_IPV4) {
		rc = en_read_exact(fd, req->raw_addr, 4, timeout_ms);
		if (rc < 0) return rc;
		req->raw_addr_len = 4;
		if (!inet_ntop(AF_INET, req->raw_addr, req->host, sizeof(req->host))) {
			if (rep_err) *rep_err = EN_SOCKS_REP_FAIL;
			return -EINVAL;
		}
	} else if (req->atyp == EN_SOCKS_ATYP_DOMAIN) {
		uint8_t dlen = 0;
		rc = en_read_exact(fd, &dlen, 1, timeout_ms);
		if (rc < 0) return rc;
		req->raw_addr[0] = dlen;
		if (dlen > 0) {
			rc = en_read_exact(fd, req->raw_addr + 1, dlen, timeout_ms);
			if (rc < 0) return rc;
		}
		req->raw_addr_len = 1u + dlen;
		for (size_t i = 0; i < dlen; i++) {
			uint8_t c = req->raw_addr[1 + i];
			req->host[i] = (c < 0x80u) ? (char)c : '?';
		}
		req->host[dlen] = '\0';
	} else if (req->atyp == EN_SOCKS_ATYP_IPV6) {
		rc = en_read_exact(fd, req->raw_addr, 16, timeout_ms);
		if (rc < 0) return rc;
		req->raw_addr_len = 16;
		if (!inet_ntop(AF_INET6, req->raw_addr, req->host, sizeof(req->host))) {
			if (rep_err) *rep_err = EN_SOCKS_REP_FAIL;
			return -EINVAL;
		}
	} else {
		if (rep_err) *rep_err = EN_SOCKS_REP_ATYP;
		return -EAFNOSUPPORT;
	}

	rc = en_read_exact(fd, req->port_raw, 2, timeout_ms);
	if (rc < 0) return rc;
	req->port = (uint16_t)(((uint16_t)req->port_raw[0] << 8) | req->port_raw[1]);
	if (rep_err) *rep_err = EN_SOCKS_REP_OK;
	return 0;
}

static int socks_client_send_connect_and_read(int fd, uint8_t atyp, const uint8_t *raw_addr, size_t raw_addr_len,
                                              const uint8_t port_raw[2], uint8_t *remote_rep, int timeout_ms) {
	if (raw_addr_len > 260) return -EINVAL;
	uint8_t req[4 + 260 + 2];
	req[0] = 0x05;
	req[1] = 0x01;
	req[2] = 0x00;
	req[3] = atyp;
	memcpy(req + 4, raw_addr, raw_addr_len);
	req[4 + raw_addr_len] = port_raw[0];
	req[5 + raw_addr_len] = port_raw[1];

	int rc = en_write_all(fd, req, 6 + raw_addr_len, timeout_ms);
	if (rc < 0) return rc;

	uint8_t hdr[4];
	rc = en_read_exact(fd, hdr, 4, timeout_ms);
	if (rc < 0) return rc;
	if (hdr[0] != 0x05) return -EPROTO;
	if (remote_rep) *remote_rep = hdr[1];
	if (hdr[1] != 0x00) return -ECONNREFUSED;

	uint8_t drain[260];
	if (hdr[3] == EN_SOCKS_ATYP_IPV4) {
		rc = en_read_exact(fd, drain, 6, timeout_ms);
	} else if (hdr[3] == EN_SOCKS_ATYP_DOMAIN) {
		uint8_t n = 0;
		rc = en_read_exact(fd, &n, 1, timeout_ms);
		if (rc == 0) rc = en_read_exact(fd, drain, (size_t)n + 2u, timeout_ms);
	} else if (hdr[3] == EN_SOCKS_ATYP_IPV6) {
		rc = en_read_exact(fd, drain, 18, timeout_ms);
	} else {
		return -EPROTO;
	}
	return rc;
}

int en_socks_client_connect_noauth(int fd, uint8_t atyp, const uint8_t *raw_addr, size_t raw_addr_len,
                                   const uint8_t port_raw[2], uint8_t *remote_rep, int timeout_ms) {
	static const uint8_t greet[3] = {0x05, 0x01, 0x00};
	int rc = en_write_all(fd, greet, sizeof(greet), timeout_ms);
	if (rc < 0) return rc;

	uint8_t resp[2];
	rc = en_read_exact(fd, resp, 2, timeout_ms);
	if (rc < 0) return rc;
	if (resp[0] != 0x05 || resp[1] != 0x00) return -EACCES;

	return socks_client_send_connect_and_read(fd, atyp, raw_addr, raw_addr_len, port_raw, remote_rep, timeout_ms);
}

int en_socks_client_connect_auth(int fd, const char *user, const char *pass, uint8_t atyp, const uint8_t *raw_addr,
                                 size_t raw_addr_len, const uint8_t port_raw[2], uint8_t *remote_rep, int timeout_ms) {
	if (!user || !pass) return -EINVAL;
	size_t ulen = strlen(user);
	size_t plen = strlen(pass);
	if (ulen > 255 || plen > 255) return -EINVAL;

	static const uint8_t greet[3] = {0x05, 0x01, 0x02};
	int rc = en_write_all(fd, greet, sizeof(greet), timeout_ms);
	if (rc < 0) return rc;

	uint8_t resp[2];
	rc = en_read_exact(fd, resp, 2, timeout_ms);
	if (rc < 0) return rc;
	if (resp[0] != 0x05 || resp[1] != 0x02) return -EACCES;

	uint8_t auth[3 + 255 + 255];
	auth[0] = 0x01;
	auth[1] = (uint8_t)ulen;
	memcpy(auth + 2, user, ulen);
	auth[2 + ulen] = (uint8_t)plen;
	memcpy(auth + 3 + ulen, pass, plen);

	rc = en_write_all(fd, auth, 3 + ulen + plen, timeout_ms);
	if (rc < 0) return rc;

	uint8_t aresp[2];
	rc = en_read_exact(fd, aresp, 2, timeout_ms);
	if (rc < 0) return rc;
	if (aresp[1] != 0x00) return -EACCES;

	return socks_client_send_connect_and_read(fd, atyp, raw_addr, raw_addr_len, port_raw, remote_rep, timeout_ms);
}

void en_tcp_splice(int fd_a, int fd_b) {
	uint8_t buf[65536];
	bool a_eof = false;
	bool b_eof = false;

	while (!a_eof || !b_eof) {
		struct pollfd pfds[2];
		pfds[0].fd = a_eof ? -1 : fd_a;
		pfds[0].events = POLLIN;
		pfds[0].revents = 0;
		pfds[1].fd = b_eof ? -1 : fd_b;
		pfds[1].events = POLLIN;
		pfds[1].revents = 0;

		int pr = poll(pfds, 2, 60000);
		if (pr < 0) {
			if (errno == EINTR) continue;
			break;
		}
		if (pr == 0) continue;

		if (!a_eof && (pfds[0].revents & (POLLIN | POLLHUP | POLLERR))) {
			ssize_t r = recv(fd_a, buf, sizeof(buf), 0);
			if (r <= 0) {
				if (r < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
					/* retry */
				} else {
					a_eof = true;
					shutdown(fd_b, SHUT_WR);
				}
			} else if (en_write_all(fd_b, buf, (size_t)r, 30000) < 0) {
				break;
			}
		}

		if (!b_eof && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
			ssize_t r = recv(fd_b, buf, sizeof(buf), 0);
			if (r <= 0) {
				if (r < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
					/* retry */
				} else {
					b_eof = true;
					shutdown(fd_a, SHUT_WR);
				}
			} else if (en_write_all(fd_a, buf, (size_t)r, 30000) < 0) {
				break;
			}
		}
	}
}
