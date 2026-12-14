# Build image for holyWisp (roles/edge_wisp/tasks/build.yml). Debian 13 (trixie) matches edge
# (CT 201) and includes libcurl4-openssl-dev (8.14.1 with OpenSSL 3.5, nghttp2, nghttp3) for
# opt-in transparent HTTP/S streams (Wisp v2 extension 0xE5).
FROM docker.io/library/debian:13
RUN set -eux; \
    apt-get update; \
    DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        gcc libc6-dev libcrypt-dev libcurl4-openssl-dev libssl-dev cmake ninja-build make file; \
    rm -rf /var/lib/apt/lists/*
