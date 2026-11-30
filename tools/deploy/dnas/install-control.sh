#!/bin/sh
# Run explicitly after installing the companion and creating the omega service account.
set -eu
[ "$(id -u)" = 0 ] || { echo 'Run with sudo' >&2; exit 1; }
id omega >/dev/null
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
backup() {
    if [ -e "$1" ]; then
        prior=$(mktemp "$1.previous.XXXXXXXX")
        cp -p "$1" "$prior"
    fi
}
for name in omega-dnas-control; do
    backup "/usr/local/sbin/$name"
    install -o root -g root -m 0755 "$here/$name.sh" "/usr/local/sbin/$name"
done
install -d -m 0755 /usr/local/lib
backup /usr/local/lib/omega-dnas-control-server.py
install -o root -g root -m 0644 "$here/omega-dnas-control-server.py" /usr/local/lib/omega-dnas-control-server.py
backup /etc/systemd/system/omega-dnas-control.socket
install -o root -g root -m 0644 "$here/omega-dnas-control.socket.cfg" /etc/systemd/system/omega-dnas-control.socket
backup /etc/systemd/system/omega-dnas-control@.service
install -o root -g root -m 0644 "$here/omega-dnas-control@.service" /etc/systemd/system/omega-dnas-control@.service
# Retire the earlier sudo prototype without deleting its saved configuration.
if [ -e /etc/sudoers.d/omega-dnas ]; then
    install -d -m 0700 /etc/omega_dnas
    prior=$(mktemp /etc/omega_dnas/legacy-sudoers.XXXXXXXX)
    mv /etc/sudoers.d/omega-dnas "$prior"
fi
systemctl daemon-reload
systemctl enable --now omega-dnas-control.socket
runuser -u omega -- /usr/local/sbin/omega-dnas-control status
