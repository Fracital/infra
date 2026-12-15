/*
 * main.c - Standalone multi-mode C11 daemon (edge-router | shady-relay | mullvad-pool).
 */
#define _POSIX_C_SOURCE 200809L
#include "edgenetd.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

typedef enum daemon_mode {
	MODE_NONE = 0,
	MODE_EDGE_ROUTER,
	MODE_SHADY_RELAY,
	MODE_MULLVAD_POOL
} daemon_mode;

typedef struct server_ctx {
	daemon_mode mode;
	en_edge_router_cfg router_cfg;
	en_classifier clf;
	en_family_pins pins;
	en_shady_relay_cfg relay_cfg;
	en_mullvad_pool pool;
	pthread_mutex_t mu;
} server_ctx;

typedef struct conn_arg {
	server_ctx *srv;
	int fd;
} conn_arg;

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
	(void)sig;
	g_stop = 1;
}

static void *conn_thread(void *arg) {
	conn_arg *ca = (conn_arg *)arg;
	server_ctx *srv = ca->srv;
	int fd = ca->fd;
	free(ca);

	if (srv->mode == MODE_EDGE_ROUTER) {
		en_edge_router_handle_conn(&srv->router_cfg, &srv->clf, &srv->pins, fd);
	} else if (srv->mode == MODE_SHADY_RELAY) {
		en_shady_relay_handle_conn(&srv->relay_cfg, fd);
	} else if (srv->mode == MODE_MULLVAD_POOL) {
		en_mullvad_pool_handle_conn(&srv->pool, fd);
	} else {
		close(fd);
	}
	return NULL;
}

static int listen_tcp(const char *host, uint16_t port) {
	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(port);
	if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) {
		return -1;
	}
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) return -1;
	int one = 1;
	(void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(fd, 1024) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static void usage(const char *prog) {
	fprintf(stderr,
	        "Usage: %s --mode <edge-router|shady-relay|mullvad-pool> --config <path> [--listen <ip:port>]\n",
	        prog);
}

int main(int argc, char **argv) {
	daemon_mode mode = MODE_NONE;
	const char *cfg_path = NULL;
	const char *listen_override = NULL;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
			i++;
			if (strcmp(argv[i], "edge-router") == 0) mode = MODE_EDGE_ROUTER;
			else if (strcmp(argv[i], "shady-relay") == 0) mode = MODE_SHADY_RELAY;
			else if (strcmp(argv[i], "mullvad-pool") == 0) mode = MODE_MULLVAD_POOL;
			else {
				usage(argv[0]);
				return 2;
			}
		} else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
			cfg_path = argv[++i];
		} else if (strcmp(argv[i], "--listen") == 0 && i + 1 < argc) {
			listen_override = argv[++i];
		} else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
			usage(argv[0]);
			return 0;
		} else {
			usage(argv[0]);
			return 2;
		}
	}

	if (mode == MODE_NONE) {
		usage(argv[0]);
		return 2;
	}

	signal(SIGPIPE, SIG_IGN);
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	server_ctx *srv = (server_ctx *)calloc(1, sizeof(*srv));
	if (!srv) return 1;
	srv->mode = mode;
	pthread_mutex_init(&srv->mu, NULL);

	char err[256] = {0};
	char listen_host[64] = "127.0.0.1";
	uint16_t listen_port = 1081;

	if (mode == MODE_EDGE_ROUTER) {
		const char *p = cfg_path ? cfg_path : "/etc/abulxt/edge-router.json";
		if (!en_edge_router_load_file(p, &srv->router_cfg, err, sizeof(err))) {
			fprintf(stderr, "edge-router config error: %s\n", err);
			free(srv);
			return 1;
		}
		en_classifier_init(&srv->clf, EN_MAX_CACHE);
		en_pins_init(&srv->pins, EN_MAX_PINS);
		listen_port = 1081;
	} else if (mode == MODE_SHADY_RELAY) {
		const char *p = cfg_path ? cfg_path : "/etc/abulxt/shady-relay.json";
		if (!en_shady_relay_load_file(p, &srv->relay_cfg, err, sizeof(err))) {
			fprintf(stderr, "shady-relay config error: %s\n", err);
			free(srv);
			return 1;
		}
		snprintf(listen_host, sizeof(listen_host), "%s", srv->relay_cfg.listen_host);
		listen_port = srv->relay_cfg.listen_port;
	} else if (mode == MODE_MULLVAD_POOL) {
		const char *p = cfg_path ? cfg_path : "/etc/abulxt/mullvad-pool.json";
		if (!en_mullvad_pool_load_file(p, &srv->pool, err, sizeof(err))) {
			fprintf(stderr, "mullvad-pool config error: %s\n", err);
			free(srv);
			return 1;
		}
		snprintf(listen_host, sizeof(listen_host), "%s", srv->pool.listen_host);
		listen_port = srv->pool.listen_port;
	}

	if (listen_override) {
		const char *colon = strrchr(listen_override, ':');
		if (!colon) {
			fprintf(stderr, "invalid --listen %s\n", listen_override);
			free(srv);
			return 2;
		}
		size_t hlen = (size_t)(colon - listen_override);
		if (hlen >= sizeof(listen_host)) hlen = sizeof(listen_host) - 1;
		memcpy(listen_host, listen_override, hlen);
		listen_host[hlen] = '\0';
		listen_port = (uint16_t)atoi(colon + 1);
	}

	int lfd = listen_tcp(listen_host, listen_port);
	if (lfd < 0) {
		fprintf(stderr, "failed to listen on %s:%u: %s\n", listen_host, (unsigned)listen_port, strerror(errno));
		en_classifier_free(&srv->clf);
		en_pins_free(&srv->pins);
		pthread_mutex_destroy(&srv->mu);
		free(srv);
		return 1;
	}

	fprintf(stderr, "edge-netd listening on %s:%u\n", listen_host, (unsigned)listen_port);
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	pthread_attr_setstacksize(&attr, 256u * 1024u);

	while (!g_stop) {
		int cfd = accept(lfd, NULL, NULL);
		if (cfd < 0) {
			if (errno == EINTR) continue;
			break;
		}
		conn_arg *ca = (conn_arg *)malloc(sizeof(*ca));
		if (!ca) {
			close(cfd);
			continue;
		}
		ca->srv = srv;
		ca->fd = cfd;
		pthread_t th;
		if (pthread_create(&th, &attr, conn_thread, ca) != 0) {
			free(ca);
			close(cfd);
		}
	}

	pthread_attr_destroy(&attr);
	close(lfd);
	en_classifier_free(&srv->clf);
	en_pins_free(&srv->pins);
	pthread_mutex_destroy(&srv->mu);
	free(srv);
	return 0;
}
