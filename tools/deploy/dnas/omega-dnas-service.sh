#!/bin/sh
# Only systemd/root invokes this; it reads no path or command from the web request.
set -eu
[ "$#" -eq 1 ] || exit 2
case "$1" in start|stop) ;; *) exit 2 ;; esac
dir=$(cat /etc/omega_dnas/current)
resolved=$(realpath "$dir")
case "$resolved" in /opt/omega_dnas/deploy.*) ;; *) echo 'Unexpected DNAS deployment path' >&2; exit 1;; esac
[ -f "$resolved/compose.yaml" ] || exit 1
cd "$resolved"
if [ "$1" = start ]; then
    exec /usr/bin/docker compose -p omega-dnas up -d --no-build dnas
fi
exec /usr/bin/docker compose -p omega-dnas stop -t 10 dnas
