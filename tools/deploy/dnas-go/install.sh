#!/bin/sh
# Explicit installation/switch on the target Ubuntu VM. Preserves PHP for rollback.
set -eu
bundle=${1:?usage: install.sh BUNDLE.tar.gz PRIVATE_BIND_IPV4}
bind_ip=${2:?private IPv4 required}
[ "$(id -u)" = 0 ] || { echo 'Run with sudo' >&2; exit 1; }
python3 - "$bind_ip" <<'PY'
import ipaddress, sys
ipaddress.IPv4Address(sys.argv[1])
PY
id omega-dnas >/dev/null 2>&1 || useradd --system --home-dir /var/lib/omega_dnas_go --shell /usr/sbin/nologin omega-dnas
install -d -m 0755 /opt/omega_dnas_go
release=$(mktemp -d /opt/omega_dnas_go/release.XXXXXXXX)
python3 - "$bundle" "$release" <<'PY'
from pathlib import Path
import json, sys, tarfile
release=Path(sys.argv[2])
with tarfile.open(sys.argv[1]) as archive:
    archive.extractall(release, filter='data')
manifest=json.loads((release/'manifest.json').read_text())
if manifest['revision'] != 'cd277e9a8e9d27a7f4f53efd3e498af17dda020f' or manifest['force_success'] != 'off':
    raise SystemExit('Unexpected DNAS Go build')
PY
chmod 0755 "$release" "$release/dnasrep"
chown -R root:omega-dnas "$release/certs"
chmod 0750 "$release/certs"
chmod 0640 "$release/certs/cert-us-key.pem"
unit=/etc/systemd/system/omega_dnas.service
if [ -e "$unit" ]; then
    prior=$(mktemp "$unit.previous.XXXXXXXX")
    cp -p "$unit" "$prior"
fi
if systemctl cat omega_dnas.service >/dev/null 2>&1; then
    systemctl stop omega_dnas.service
fi
# If the initial PHP companion was not yet managed by systemd, explicitly stop
# its known Compose project. 'stop' retains its container, image, captures and certificates.
if [ -f /etc/omega_dnas/current ]; then
    phpdir=$(cat /etc/omega_dnas/current)
    case "$phpdir" in /opt/omega_dnas/deploy.*)
        (cd "$phpdir" && docker compose -p omega-dnas stop -t 10 dnas) ;;
        *) echo 'Unexpected legacy DNAS path; refusing takeover' >&2; exit 1 ;;
    esac
fi
cat > "$unit" <<EOF
[Unit]
Description=Omega Strain Go DNAS replacement
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
User=omega-dnas
Group=omega-dnas
WorkingDirectory=$release
ExecStart=$release/dnasrep -dns= -https=$bind_ip:443 -default-region=us -force-success=off -docroot=$release/gate -certdir=$release/certs
Restart=on-failure
RestartSec=3
AmbientCapabilities=CAP_NET_BIND_SERVICE
CapabilityBoundingSet=CAP_NET_BIND_SERVICE
NoNewPrivileges=true
ProtectSystem=strict
ProtectHome=true
PrivateTmp=true
MemoryMax=192M
TasksMax=128
LimitNOFILE=512

[Install]
WantedBy=multi-user.target
EOF
install -d -m 0700 /etc/omega_dnas_go
if [ -f /etc/omega_dnas_go/current ]; then
    prior=$(mktemp /etc/omega_dnas_go/current.previous.XXXXXXXX)
    cp -p /etc/omega_dnas_go/current "$prior"
fi
printf '%s\n' "$release" > /etc/omega_dnas_go/current
systemctl daemon-reload
systemctl enable --now omega_dnas.service
systemctl --no-pager --lines=12 status omega_dnas.service
