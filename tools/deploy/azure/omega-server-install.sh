#!/bin/sh
# omega_server on a cloud VM for real PS2s (134az1; research/ONLINE_DEPLOY.md "Cloud VM (Azure)"). PORT-ONLY.
# cloud-init installs this as /usr/local/sbin/omega-server-install and runs `--prepare`; the operator (or deploy.ps1
# -Execute) then builds and starts the server from a source tarball or a git repository:
#   sudo omega-server-install --prepare               user, folders, swap on small VMs, omega_server.cfg, unit drop-in
#   sudo omega-server-install --tarball FILE.tar.gz   build from a `git archive` of the server's sources, install, start
#   sudo omega-server-install --git URL [REF]         the same from a repository (only the server's files are fetched)
#   sudo omega-server-install --set-ip PUBLIC_IP      rewrite public_ip / dns_ip (/ dns_dnas_ip if it was the old IP)
# Settings come from /etc/omega_server/deploy.env (written by cloud-init). No game data is needed or fetched: the server
# is the port's own lobby code (src/port/online, src/port/app/omega_server_*.cpp).
# OMEGA_ROOT=/some/dir runs every path under that folder and skips useradd / systemctl (a dry test on any Linux box).
set -eu

root=${OMEGA_ROOT:-}
env_file="$root/etc/omega_server/deploy.env"
[ -f "$env_file" ] && . "$env_file"
public_ip=${OMEGA_PUBLIC_IP:-}
bind_ip=${OMEGA_BIND_IP:-0.0.0.0}
dnas_ip=${OMEGA_DNAS_IP:-}
opt="$root/opt/omega_server"
data="$root/var/lib/omega_server"
cfg="$data/omega_server.cfg"
unit_dir="$root/etc/systemd/system"
testing() { [ -n "$root" ]; }
log() { echo "omega-server-install: $*"; }

prepare() {
    if ! testing; then
        id omega >/dev/null 2>&1 || useradd --system --home-dir /var/lib/omega_server --shell /usr/sbin/nologin omega
        # The compiler needs about 400 MB per file (measured, g++ 13 -O2 on online_server.cpp): give a 1 GB VM swap.
        mem_kb=$(awk '/^MemTotal:/ {print $2}' /proc/meminfo)
        if [ "$mem_kb" -lt 1900000 ] && [ ! -f /swapfile ]; then
            log "small VM ($mem_kb kB): adding a 1 GB swap file for the build"
            fallocate -l 1G /swapfile && chmod 600 /swapfile && mkswap /swapfile >/dev/null && swapon /swapfile
            echo '/swapfile none swap sw 0 0' >> /etc/fstab
        fi
    fi
    mkdir -p "$opt" "$data" "$unit_dir/omega_server.service.d"
    testing || { chown omega:omega "$data"; chmod 0750 "$data"; }
    if [ -z "$public_ip" ]; then
        log "WARNING: OMEGA_PUBLIC_IP is empty; run omega-server-install --set-ip <the VM's public IP> before the PS2 connects"
        public_ip=127.0.0.1
    fi
    if [ ! -f "$cfg" ]; then
        token=$(head -c 24 /dev/urandom | od -An -tx1 | tr -d ' \n')
        {
            echo "# Written by omega-server-install (134az1, ONLINE_DEPLOY.md \"Cloud VM (Azure)\"). Comments on their own lines."
            echo "server_name=omega_server"
            echo "# the VM's public address: the DNS answer for the MAS name and the login's ConnectInfo"
            echo "public_ip=$public_ip"
            echo "# the NIC's private address (Azure maps the public IP onto it; avoids systemd-resolved's 127.0.0.53:53)"
            echo "bind=$bind_ip"
            echo "# the original client (SCE-RT) on the disc's MAS_PORT, and the port clients' framing moved to 10080"
            echo "original_port=10075"
            echo "port=10080"
            echo "# the NAT service an original host resolves its address with: UDP, the same number as original_port"
            echo "nat_port=0"
            echo "# the DNS responder the PS2's manual DNS points at (UDP only); other names are refused (no open resolver)"
            echo "dns_port=53"
            echo "dns_ip=$public_ip"
            if [ -n "$dnas_ip" ]; then
                echo "# the DNAS names (gate1.{us,eu,jp}.dnas.playstation.org): the DNAS server on TCP 443 (see ONLINE_DEPLOY.md 10.1 b)"
                echo "dns_dnas_ip=$dnas_ip"
            fi
            echo "# remote admin over SSH: omega_server admin $bind_ip:10080 --token <this> status"
            echo "admin_token=$token"
            echo "# the RT key for an unpatched disc (ONLINE_DEPLOY.md 10.1 a): put the file in $data and uncomment"
            echo "# original_rt_key=omega_rt_key.txt"
            echo "# the web admin page (PORT-ONLY, 134web1, ONLINE_DEPLOY.md 14), off by default. It listens on the VM's"
            echo "# loopback only (no NSG change: nothing new is reachable from the internet). Uncomment web_admin=1,"
            echo "# restart the service, then from your machine: ssh -L 10081:127.0.0.1:10081 omegaadmin@$public_ip"
            echo "# and browse http://127.0.0.1:10081/ (sign in with the admin_token above, the name left empty)"
            echo "# web_admin=1"
            echo "web_port=10081"
            echo "web_bind=127.0.0.1"
        } > "$cfg"
        testing || { chown omega:omega "$cfg"; chmod 0640 "$cfg"; }
        log "wrote $cfg (public_ip=$public_ip bind=$bind_ip dns_dnas_ip=${dnas_ip:-unset})"
    else
        log "keeping the existing $cfg"
    fi
    # Port 53 is privileged: the service gets only CAP_NET_BIND_SERVICE.
    cat > "$unit_dir/omega_server.service.d/10-cloud.conf" <<'EOF'
# 134az1 (ONLINE_DEPLOY.md "Cloud VM (Azure)"): DNS on UDP 53 needs a privileged port.
[Service]
AmbientCapabilities=CAP_NET_BIND_SERVICE
CapabilityBoundingSet=CAP_NET_BIND_SERVICE
LimitNOFILE=8192
EOF
}

build_and_install() {  # $1: the source root
    src=$1
    jobs=1
    [ "$(nproc)" -ge 2 ] && [ "$(awk '/^MemTotal:/ {print $2}' /proc/meminfo)" -ge 1900000 ] && jobs=2
    JOBS=$jobs sh "$src/tools/deploy/build_omega_server.sh" "$src" "$src/omega_server"
    install -D -m 0755 "$src/omega_server" "$opt/omega_server"
    install -m 0644 "$src/tools/deploy/omega_server.example.cfg" "$opt/omega_server.example.cfg"
    install -D -m 0644 "$src/tools/deploy/omega_server.service" "$unit_dir/omega_server.service"
    if testing; then
        "$opt/omega_server" check --data-dir "$data" --config omega_server.cfg || true
        return
    fi
    runuser -u omega -- "$opt/omega_server" check --data-dir "$data" --config omega_server.cfg || true
    systemctl daemon-reload
    systemctl enable omega_server >/dev/null 2>&1
    systemctl restart omega_server
    sleep 2
    systemctl --no-pager --lines=12 status omega_server || true
}

case "${1:-}" in
    --prepare) prepare ;;
    --tarball)
        [ -f "${2:-}" ] || { echo "usage: omega-server-install --tarball FILE.tar.gz" >&2; exit 2; }
        [ -f "$cfg" ] || prepare
        rm -rf "$opt/src" && mkdir -p "$opt/src"
        tar -xzf "$2" -C "$opt/src"
        build_and_install "$opt/src"
        ;;
    --git)
        [ -n "${2:-}" ] || { echo "usage: omega-server-install --git URL [REF]" >&2; exit 2; }
        [ -f "$cfg" ] || prepare
        rm -rf "$opt/src"
        # Only the server's files (sparse, no history): never the rest of the port.
        git clone --quiet --depth 1 --filter=blob:none --no-checkout ${3:+--branch "$3"} "$2" "$opt/src"
        git -C "$opt/src" sparse-checkout set --no-cone /src/port/online/ /src/port/app/omega_server_main.cpp \
            /src/port/app/omega_server_load.cpp /tools/deploy/
        git -C "$opt/src" checkout --quiet
        build_and_install "$opt/src"
        ;;
    --set-ip)
        new=${2:-}
        echo "$new" | grep -Eq '^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$' || { echo "usage: omega-server-install --set-ip A.B.C.D" >&2; exit 2; }
        old=$(sed -n 's/^public_ip=//p' "$cfg")
        sed -i -e "s/^public_ip=.*/public_ip=$new/" -e "s/^dns_ip=.*/dns_ip=$new/" "$cfg"
        [ -n "$old" ] && sed -i "s/^dns_dnas_ip=$old\$/dns_dnas_ip=$new/" "$cfg"
        log "public_ip $old -> $new"
        testing || systemctl restart omega_server
        ;;
    *)
        sed -n '2,13p' "$0"
        exit 2
        ;;
esac
