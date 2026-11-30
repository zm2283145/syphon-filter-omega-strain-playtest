#!/bin/sh
# Explicitly executed on a new Ubuntu Azure VM after preparing the companion locally.
# Never called by preparation/preview. Does not restart omega_server or replace an existing companion.
set -eu
bundle=${1:?usage: install-azure.sh BUNDLE.tar.gz PRIVATE_BIND_IP}
bind_ip=${2:?private NIC IPv4 required}
python3 - "$bind_ip" <<'PY'
import ipaddress, sys
ipaddress.IPv4Address(sys.argv[1])
PY
test "$(id -u)" = 0 || { echo 'Run this installer with sudo.' >&2; exit 1; }
test -f "$bundle" || { echo 'DNAS bundle missing.' >&2; exit 1; }
if test -e /etc/omega_dnas/current; then
    echo 'An existing DNAS deployment is recorded. Keep it and plan an explicit update; nothing replaced.' >&2
    exit 1
fi
# Ubuntu 24.04 host; official Docker apt repository. Do not remove an existing engine/package set.
if ! command -v docker >/dev/null 2>&1; then
    apt-get update
    apt-get install -y ca-certificates curl
    install -m 0755 -d /etc/apt/keyrings
    curl -fsSL https://download.docker.com/linux/ubuntu/gpg -o /etc/apt/keyrings/omega-docker.asc
    chmod a+r /etc/apt/keyrings/omega-docker.asc
    arch=$(dpkg --print-architecture)
    . /etc/os-release
    test "$ID" = ubuntu && test "$VERSION_CODENAME" = noble || {
        echo 'This installer is for Ubuntu 24.04 (noble).' >&2; exit 1;
    }
    printf 'deb [arch=%s signed-by=/etc/apt/keyrings/omega-docker.asc] https://download.docker.com/linux/ubuntu noble stable\n' "$arch" \
        > /etc/apt/sources.list.d/omega-docker.list
    apt-get update
    apt-get install -y docker-ce docker-ce-cli containerd.io docker-buildx-plugin docker-compose-plugin
fi
docker compose version
systemctl enable --now docker
install -d -m 0700 /opt/omega_dnas /etc/omega_dnas
dest=$(mktemp -d /opt/omega_dnas/deploy.XXXXXXXX)
# A fresh directory and Python's data filter prevent archive path/link escapes; never delete old output.
python3 - "$bundle" "$dest" <<'PY'
import pathlib, sys, tarfile
dest = pathlib.Path(sys.argv[2])
with tarfile.open(sys.argv[1]) as archive:
    archive.extractall(dest, filter='data')
for name in ('compose.yaml', 'context/Dockerfile', 'certs/cert-us.pem', 'certs/cert-us-key.pem'):
    if not (dest / name).is_file():
        raise SystemExit('Incomplete prepared DNAS bundle: ' + name)
PY
printf 'DNAS_BIND_IP=%s\n' "$bind_ip" > "$dest/.env"
chmod 0600 "$dest/certs/cert-us-key.pem"
cd "$dest"
docker compose -p omega-dnas config --quiet
docker compose -p omega-dnas build dnas
docker compose -p omega-dnas up -d dnas
printf '%s\n' "$dest" > /etc/omega_dnas/current
docker compose -p omega-dnas ps
echo 'DNAS companion started; inspect its logs and test unmodified PS2 authentication. A running container is not a DNAS pass.'
