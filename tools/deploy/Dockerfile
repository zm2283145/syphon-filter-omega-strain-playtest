# omega_server in a container (port-only, 132on2g / 134az1; research/ONLINE_DEPLOY.md section 5.4).
# Build from the repository root (only the server's sources are sent, see Dockerfile.dockerignore; BuildKit):
#   docker build -f tools/deploy/Dockerfile -t omega_server .
# Run for port (PC) clients (the data folder holds the config, accounts, statistics, social store, policy and log):
#   docker run -d --name omega_server -p 10075:10075/tcp -p 10076:10076/udp \
#       -v omega_data:/data --stop-timeout 30 omega_server
# Run for real PS2s (section 10.1: original_port=10075, port=10080, dns_port=53, nat on):
#   docker run -d --name omega_server -p 53:53/udp -p 10075:10075/tcp -p 10075:10075/udp -p 10080:10080/tcp \
#       -v omega_data:/data --stop-timeout 30 omega_server
# Put your omega_server.cfg (from omega_server.example.cfg, with bind=0.0.0.0 and your own admin_token) in the volume;
# without one the server starts with the defaults on 0.0.0.0:10075 (relay off). No secrets are built into the image.
# docker stop sends SIGTERM: a graceful shutdown now (the games keep their results, the stores are saved).
# 134az1: the build runs tools/deploy/build_omega_server.sh (the earlier single g++ line left out
# omega_server_load.cpp, so the link failed). Checked by running the same script on Ubuntu 24.04 with g++ 13 and with
# g++ 12 (bookworm's compiler); Docker itself was not available to the agent.

FROM debian:bookworm-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends g++ && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY src/port/online/ src/port/online/
COPY src/port/app/omega_server_main.cpp src/port/app/omega_server_load.cpp src/port/app/
COPY tools/deploy/build_omega_server.sh tools/deploy/
RUN JOBS=2 sh tools/deploy/build_omega_server.sh /src /omega_server

FROM debian:bookworm-slim
RUN useradd --system --home-dir /data --shell /usr/sbin/nologin omega && install -d -o omega -g omega /data
COPY --from=build /omega_server /opt/omega_server/omega_server
COPY tools/deploy/omega_server.example.cfg /opt/omega_server/
USER omega
VOLUME /data
WORKDIR /data
# 10075/tcp: port clients by default, or the original (PS2) client with original_port=10075; 10076/udp: the optional
# relay; 53/udp, 10075/udp (NAT service) and 10080/tcp: the PS2 setup above. Inside the container the server runs as
# an unprivileged user: DNS on 53 needs `--sysctl net.ipv4.ip_unprivileged_port_start=53` (or dns_port=5353 and
# -p 53:5353/udp).
EXPOSE 10075/tcp 10076/udp 53/udp 10075/udp 10080/tcp
ENTRYPOINT ["/bin/sh", "-c", "if [ -f /data/omega_server.cfg ]; then exec /opt/omega_server/omega_server --no-console --data-dir /data --config omega_server.cfg \"$@\"; else exec /opt/omega_server/omega_server --no-console --data-dir /data --bind 0.0.0.0 \"$@\"; fi", "omega_server"]