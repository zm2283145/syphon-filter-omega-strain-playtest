# Deploying omega_server (132on2d, 132on2g, 132on2h, 134web1)

`omega_server` is the port's own lobby server (PORT-ONLY; design in [ONLINE.md](ONLINE.md) §5 – §6). It does the
following:
- serves the game's online screens: the policies and announcements, sign-up and login, the lobby, its chat and
  player list, game create / list / join, and the agent statistics;
- hands each joiner the host's address;
- (132on2e, optional) relays the in-level UDP traffic of players who cannot reach each other directly (§6.11);
- (132on2g) keeps each agent's contacts and recent players, and filters rude words out of the chat (§3.7, §6.15);
- (132on2h) rate-limits logins and chat per address and per account, and blocks flooding addresses (§9 below).

The level itself runs peer to peer between the players' games (§6.7). The server carries in-level traffic only when
its relay is on and a direct connection fails (§2.3 below).

This page covers running it on a Windows or Linux host. Section references (§) are to ONLINE.md.

## 1. Build

**Windows** (the project's toolchain, Visual Studio 2022+ with CMake):

```
cmake --build local\build-native\Release --target omega_server
```

The result is `local\build-native\Release\omega_server.exe`. It needs no DLLs beyond the system's (Winsock).

**Linux.** The server is portable C++20:
- the sources are `src/port/online/*.cpp` and `src/port/app/omega_server_main.cpp`;
- only `online_tcp.cpp` touches sockets, with BSD sockets outside `_WIN32`;
- it depends on nothing else in the repository.

A direct build:

```
g++ -std=c++20 -O2 -pthread -Isrc/port/online src/port/online/*.cpp src/port/app/omega_server_main.cpp -o omega_server
```

**Linux build, checked (134az1).** Built and run on Ubuntu 24.04 (WSL) with g++ 13 and g++ 12 (Debian bookworm's
compiler): every file compiles (three harmless unused-variable warnings with `-Wall -Wextra`), the server starts,
answers `check`, `admin ... status`, `login`, its DNS responder and its NAT port, and stops cleanly on `shutdown now`
(exit 0). `omega_server load` (§12) with 32 clients and the relay passed there (1500 of 1500 datagrams echoed, no
extension frame to the original-kind clients). The command above left out `src/port/app/omega_server_load.cpp`, which `omega_server_main.cpp` needs; the
correct, tested ways are:

```
sh tools/deploy/build_omega_server.sh . ./omega_server                      # g++ only; JOBS=2 compiles two files at once
cmake -S . -B build-server -DOMEGA_SERVER_ONLY=ON && cmake --build build-server   # CMake: the server alone, no game
```

Two Linux-only defects were fixed on the way:
- **SIGPIPE.** A `send()` to a connection the client had already reset raised SIGPIPE, which ends a POSIX process: one
  client disconnecting while the server still had bytes queued for it would have stopped the whole server. The
  transport now sends with `MSG_NOSIGNAL` (`online_tcp.cpp`), and `omega_server` also ignores SIGPIPE.
- **The `status` memory peak** read `ru_maxrss` against `VmRSS` and could show a peak below the current size; both
  now come from `/proc/self/status` (`VmHWM`).

Each compiler process needs about 400 MB (g++ 13, `online_server.cpp`), so a 1 GB VM builds with one job and a swap
file (the Azure kit, §13, does this).

**Deployment files** (132on2g, `tools/deploy/`, no secrets in any of them):
- `omega_server.example.cfg`: every config key with its default (§4);
- `omega_server.service`: the systemd unit (§5.2);
- `Dockerfile` and `Dockerfile.dockerignore`: a container image of the server alone (§5.4).

## 2. Ports and network

| What | Protocol / port | Who connects |
|---|---|---|
| omega_server | TCP **10075** (the original's `MAS_PORT`; `port=` / `--port`) | every player's game, and `omega_server admin` |
| The relay (optional, 132on2e) | UDP, `relay_port=` / `--relay-port` (off by default; for example **10076**) | port players' games whose direct connection failed (§2.3) |
| The in-level game | UDP **3658** on the hosting player's PC (the original's DME peer port; `online_game_port=` in the game), sent to the server with HostEndpoint | the joiners, straight to the host (§2.4) |

- **Bind.** The default bind is `127.0.0.1` (this machine only). Use `bind=0.0.0.0` for a LAN or public server and
  open TCP 10075 in the firewall:
  - Windows: `New-NetFirewallRule -DisplayName omega_server -Direction Inbound -Protocol TCP -LocalPort 10075 -Action Allow`;
  - Linux with ufw: `ufw allow 10075/tcp`.
- **`public_ip`.** Set it to the address the players reach the server at. The login reply's ConnectInfo carries it
  (§3.3), and a PS2 client would move to it (§8.3).
- **Clients.** Each player sets `online_server=HOST:10075` in the game's `port_settings.txt`, or starts
  `omega_play --frontend --online-server HOST:10075`.

### 2.1 How a joiner reaches the host

A joiner's game tries, in this order (132on2e):
1. **Direct** to the address omega_server hands over: the host's address as the server sees it, with the host's game
   port, or the port its router mapped with UPnP (§2.4). This works on one LAN, over a VPN, when the host's router
   forwards UDP 3658 (UPnP or by hand), and when the host has a public address.
2. **Through the relay** (§2.3), when the direct join had no answer and the server's relay is on.

The game's log names the path: `online: in-level path: direct to the host` or `online: in-level path: through
omega_server's relay (port-only)`. PS2 sessions are never offered the relay (§8.1).

### 2.2 Players behind NAT without the relay

Without the relay, a joiner must reach the host's UDP port: one LAN, a virtual LAN / VPN (WireGuard, Tailscale,
ZeroTier and the like), or the host's router forwarding UDP 3658 (UPnP, §2.4, or by hand, §2.5).

### 2.3 The relay (PORT-ONLY)

Turn it on with `relay_port=10076` in the config (or `--relay-port 10076`) and open that UDP port:
- Windows: `New-NetFirewallRule -DisplayName "omega_server relay" -Direction Inbound -Protocol UDP -LocalPort 10076 -Action Allow`;
- Linux with ufw: `ufw allow 10076/udp`;
- a cloud host: allow UDP 10076 in its security group / firewall too.

It binds the same address as the TCP port (`bind`). The players need no setting: the server tells each port client
the relay's port at login, and the client sends its datagrams to the server's address it already uses. A client
sets `online_relay=off` to never use it, or `force` to always use it (tests).

| Key | Default | Effect |
|---|---|---|
| `relay_port` | 0 (off) | the relay's UDP port |
| `relay_max_endpoints` | 64 | logged-in port players with a relay endpoint at once (later logins get none and play direct only) |
| `relay_packet_rate` | 200 | datagrams per second per player (a one-second burst); more are dropped |
| `relay_byte_rate` | 262144 | payload bytes per second per player (a one-second burst) |
| `relay_idle` | 60 | seconds a player may stay silent before it must register again (the game registers every 5 s) |

**Safety.** A relay datagram must carry the player's 16-byte random token, which the server gives only over that
player's logged-in TCP session; a datagram is forwarded only to another player of the same game, so the relay cannot
be used to reach other hosts. The endpoint closes with the login (logout, kick, ban). Like the TCP framing, the relayed
game traffic is not encrypted.

**Bandwidth.** Every relayed datagram crosses the server twice. A two-player game measured at most about 44 datagrams and
2 KB per second per player (§6.11; the current in-level traffic, which sends a move only when the player moved, is
far less); four players about double each player's share. 64 endpoints at the default rate
limits bound the worst case near 16 MB/s in, the same out.

**Watching it.** The log has `relay: endpoint ...` when a player gets an endpoint, its observed address when it
registers, the first datagram each way per game, a status line every 10 s while traffic flows (`... F forwarded (B
bytes); dropped: ...`) and the counts when an endpoint closes. The console's `relay` command prints the status with
one line per endpoint.

### 2.4 The host's game port, UPnP, PCP and NAT-PMP (PORT-ONLY behaviour on the original's port)

The hosting player's game opens UDP **3658**, the original game's fixed peer port (ONLINE.md §6.12), so it can be
forwarded once. If 3658 is busy (another program, a second game on the same PC), the game logs it and uses a port the
system picks for that game. The game setting `online_game_port=` changes it (0: always system-picked).

With `online_upnp=1` (the default) the hosting game asks the home router to forward that UDP port when the game is
created, trying three methods in order (ONLINE.md §6.13):
1. **UPnP IGD**;
2. **PCP** (RFC 6887);
3. **NAT-PMP** (RFC 6886), the predecessor of PCP that Apple routers and many open firmwares speak.

PCP and NAT-PMP use the default gateway's UDP port 5351. Their mappings last 7200 s and the game renews them at half
that. The game removes the forward when the game is left or the program exits. `online_upnp=0` turns all three off.

The log says what happened (`online: port mapping: ...`):
- mapped, with the method, the gateway, the external address and port, and the lifetime;
- or failed, with each method's reason (no router answered, refused, ...).

omega_server then gives joiners the external port. If the router's external address differs from the address the
server sees (a second NAT, for example a carrier's), the server logs a warning: those players need the relay. A
router with none of the three needs the port forwarded by hand (§2.5).

**What the player sees** (PORT-ONLY, port clients only; never on a PS2): one line on the front end's notice overlay
and on the level's HUD ticker:
- `Connection: UPnP|PCP|NAT-PMP mapped ext port N`: the host's forward is in place;
- `Connection: port mapping failed - see the port-forward guide (UDP N)`: forward the port by hand (§2.5), or have
  the joiners use the relay;
- `Connection: hosting on UDP N (port mapping off - ...)`: `online_upnp=0`;
- `Connection: direct to the host` / `Connection: relay through omega_server`: the joiner's in-level path.

### 2.5 Forwarding the game port by hand (routers without UPnP, PCP or NAT-PMP)

For the player who **hosts** games (joiners need nothing):
1. Give the PC a fixed LAN address (a DHCP reservation in the router, or a static address).
2. In the router's *Port forwarding* / *Virtual server* / *NAT* page, forward **UDP 3658** (external) to that PC's
   address, **UDP 3658** (internal). Only UDP; no TCP port is needed by the game.
3. Allow it in the PC's firewall:
   - Windows (an administrator PowerShell): `New-NetFirewallRule -DisplayName "Omega Strain online game" -Direction
     Inbound -Protocol UDP -LocalPort 3658 -Action Allow` (or allow `OmegaStrain.exe` / `omega_play.exe` when Windows
     asks on the first hosted game);
   - Linux with ufw: `ufw allow 3658/udp`.
4. Keep `online_game_port=3658` (the default). If you change it, forward that port instead. Turn UPnP off
   (`online_upnp=0`) if you prefer the router to keep only your manual rule.
5. Check: host a game and look for `game port 3658` in the game's log; a joiner's log should say `in-level path:
   direct to the host`.

A carrier-grade NAT (the router's WAN address is in 100.64.0.0/10 or another private range) cannot be forwarded from
home: use the relay or a VPN.

## 3. Files

All paths are relative to the working directory unless given in full. The service account needs to write there.

| File | Key / option | Default | Contents |
|---|---|---|---|
| config | `--config` | none | `key=value` lines (below) |
| accounts | `accounts=` / `--accounts` | `omega_accounts.txt` | one account per line: id, name, salt, PBKDF2 digest, iterations, admin, ban, created, accepted policy version, ban reason. **No passwords** |
| statistics | `stats_file=` / `--stats` | `omega_stats.txt` | each account's agent statistics record and the last `max_results` finished games (§6.10) |
| policy | `policy_file=` / `--policy` | `omega_policy.txt` | the usage (TOS) and privacy pages and the announcements (MOTD), with their version. Written on the first start if missing |
| social (132on2g) | `social_file=` / `--social` | `omega_social.txt` | the contacts, the pending contact invitations and the recent players, by account id (§6.15) |
| log | `log=` / `--log` | `omega_server.log` | appended, rotated at `log_max_bytes` (§8); the same lines go to stdout |

`--data-dir DIR` (132on2g) makes DIR the working directory first, so every relative path above (and `--config`)
resolves there. A service should always pass it.

**Crash safety** (132on2g; ONLINE.md §6.14).
- **Atomic and durable writes.** Each store is written to `FILE.tmp`, flushed to the disk, and renamed over the old
  file write-through. A crash or a power cut leaves the old or the new file, never a torn one, and a save that
  finished is on the disk.
- **When the stores are written.** The accounts, the policy and the social store at every change; the statistics at
  most 30 s apart and at every stop (so a hard kill or a power cut loses at most the last 30 s of statistics). A
  graceful stop (§5.5) writes everything.
- **Recovery at start.** A store that does not parse is moved aside to `FILE.corrupt-<unix time>` and the newest backup
  that parses (`FILE.bak.1`, then `.bak.2` ...) is copied over it, logged as `store FILE: recovered from FILE.bak.N`.
  If no backup parses, the bad file is put back and the server refuses to start (rather than start with no accounts):
  fix or replace the file by hand. A leftover `FILE.tmp` (a write that was cut short) is logged and removed; the
  file itself is the last complete save.

**Backups.** Before a write replaces a file, the old file becomes `FILE.bak.1`, the older ones move up, and anything
past `backups` (default 5, 0 turns them off) is dropped.
- The accounts and statistics are backed up at most every `backup_interval` (default `1h`).
- The policy file is backed up at every edit.
- To restore by hand: stop the server and copy `FILE.bak.N` over `FILE`.
- Copy the files off the machine as part of the host's normal backups. The `.bak` files guard against a bad edit,
  not a lost disk.

## 4. Configuration

An example `omega_server.cfg` (also in `tools/deploy/omega_server.example.cfg`). Every key is optional. Comments must be on their own lines (a `#` after a value is
part of the value). The values are the defaults, except those marked "example":

```
# --- identity ---
server_name=omega_server
# example: the address the players reach (default 127.0.0.1)
public_ip=203.0.113.10
# example: every interface (default 127.0.0.1, this machine only)
bind=0.0.0.0
port=10075
# players per game, 2..4
max_players=4
# 1 (the current development default) lets each player's own cheats work online, for that player only (§6.5)
allow_cheats=1
# gameplay (the default: a joiner's gameplay mods must be the game creator's) | any | cosmetic | none (§6.9)
mod_policy=gameplay
# example; empty (the default) disables token admin
admin_token=change-me-to-something-long

# --- files ---
accounts=omega_accounts.txt
stats_file=omega_stats.txt
policy_file=omega_policy.txt
social_file=omega_social.txt
log=omega_server.log
# text or json (one JSON object per line)
log_format=text
# the log rotates at this size in bytes (0: never), keeping log_keep older files (§8)
log_max_bytes=10485760
log_keep=5
# finished games kept
max_results=200
backups=5
# seconds, or 30m / 2h / 1d
backup_interval=1h

# --- security and limits (0 turns a limit off; §6.10) ---
pbkdf2_iterations=120000
# threads computing the password digests off the server loop (0: half the CPUs, 1..4; 132on2h)
password_threads=0
max_conns_per_ip=16
# frames per second per connection, and the burst
message_rate=100
message_burst=1000
# failed logins per name and address (4x that per address) within the window lock it for the lockout
login_failures=5
login_window=10m
login_lockout=5m
# new accounts per address per hour
registrations_per_hour=20

# --- anti-abuse (132on2h, §9 and ONLINE.md §6.16; 0 turns one off) ---
# login and account-creation attempts per address per minute; login attempts per account name per minute
login_attempts_per_ip=30
login_attempts_per_account=10
# lobby chat lines per player per minute and their burst, and per address per minute
chat_per_minute=30
chat_burst=10
chat_per_minute_ip=120
# dropped chat lines within a minute that disconnect the player
chat_flood_kick=5
# flood disconnects (message_rate, chat_flood_kick) from one address within flood_window block it for flood_block
flood_block_after=3
flood_window=10m
flood_block=15m

# --- lobby chat (132on2g, §6.15) ---
# 1 masks rude words for every player who has not chosen for themself (port players can: online_chat_filter)
chat_filter=1
# example (empty, the default: the built-in list): a word file, one per line; a first line "+" keeps the built-in list
chat_filter_words=omega_chat_words.txt

# --- the in-level relay (§2.3; 0 = off) ---
# example (default 0)
relay_port=10076
relay_max_endpoints=64
relay_packet_rate=200
relay_byte_rate=262144
relay_idle=60
```

Start it with `omega_server --config omega_server.cfg`. Command-line options win over the file.

## 5. Running it

### 5.1 In a console

`omega_server --config omega_server.cfg` (Windows or Linux).
- Its stdin is the admin console (§6 below).
- `quit`, Ctrl+C or `shutdown now` stops it cleanly (§5.5): the games keep their results, the stores are saved, and
  the log ends with `omega_server stopping`.

### 5.2 Linux: systemd

The server stops gracefully on SIGTERM. A service has no stdin, so it runs with `--no-console` and is administered
remotely (§6). The unit is `tools/deploy/omega_server.service`:

```
[Unit]
Description=omega_server (Syphon Filter: The Omega Strain port lobby)
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
User=omega
Group=omega
WorkingDirectory=/var/lib/omega_server
ExecStart=/opt/omega_server/omega_server --no-console --data-dir /var/lib/omega_server --config omega_server.cfg
KillSignal=SIGTERM
TimeoutStopSec=30
Restart=on-failure
RestartSec=5
NoNewPrivileges=true
ProtectSystem=strict
ProtectHome=true
PrivateTmp=true
ReadWritePaths=/var/lib/omega_server

[Install]
WantedBy=multi-user.target
```

Install:

```
sudo install -D -m 0755 omega_server /opt/omega_server/omega_server
sudo useradd --system --home-dir /var/lib/omega_server --shell /usr/sbin/nologin omega
sudo install -d -o omega -g omega -m 0750 /var/lib/omega_server
sudo install -o omega -g omega -m 0640 omega_server.cfg /var/lib/omega_server/   # your copy of the example
sudo cp tools/deploy/omega_server.service /etc/systemd/system/
sudo systemctl daemon-reload && sudo systemctl enable --now omega_server
```

- The log: `journalctl -u omega_server -f` (stdout), and the rotated log file in `/var/lib/omega_server`.
  Add `--log-format json` to `ExecStart` for a log collector.
- `systemctl stop omega_server` is a graceful shutdown now; `Restart=on-failure` brings back a crashed server.
- A warned stop or restart (the players get 60 s of notice): `omega_server admin 127.0.0.1:10075 --token TOKEN
  shutdown 60 maintenance` (or `restart 60`). An in-process restart (§5.5) keeps the process, so systemd sees no stop.

For DNS on UDP 53 (§10.1) and a DNAS server on TCP 443, the service also needs `AmbientCapabilities=CAP_NET_BIND_SERVICE`
(and `CapabilityBoundingSet=CAP_NET_BIND_SERVICE`): the Azure kit's cloud-init writes that as the drop-in
`/etc/systemd/system/omega_server.service.d/10-cloud.conf` (§13).

134az1 ran it under systemd on Ubuntu 24.04 (WSL), installed by the Azure kit's `omega-server-install` (§13): the service
started as `omega` with only `CAP_NET_BIND_SERVICE`, bound UDP 53 / TCP 10075 / UDP 10075 / TCP 10080, answered DNS and
`admin ... status`, survived 250 connections reset by their clients (`NRestarts=0`), and `systemctl stop` ended it
gracefully (`omega_server stopping`, `Deactivated successfully`).

### 5.3 Windows: a service

`omega_server --service` runs under the Service Control Manager (132on2g): the service's Stop and the system's
shutdown are a graceful shutdown now, and the server reports Running / Stop pending / Stopped to the SCM. Started
any other way, `--service` refuses (`not started by the Service Control Manager (error 1063)`, exit code 1).

From an elevated PowerShell (the paths are examples; keep the data folder outside `Program Files` so the service can
write it):

```
New-Item -ItemType Directory C:\omega_server\data
Copy-Item omega_server.exe C:\omega_server\
Copy-Item omega_server.example.cfg C:\omega_server\data\omega_server.cfg   # then edit it
sc.exe create omega_server binPath= "C:\omega_server\omega_server.exe --service --data-dir C:\omega_server\data --config omega_server.cfg" start= auto obj= "NT AUTHORITY\LocalService" DisplayName= "omega_server"
sc.exe description omega_server "Syphon Filter: The Omega Strain port lobby server"
sc.exe failure omega_server reset= 86400 actions= restart/5000/restart/5000/restart/60000
icacls C:\omega_server\data /grant "NT AUTHORITY\LocalService:(OI)(CI)M"
New-NetFirewallRule -DisplayName omega_server -Direction Inbound -Program C:\omega_server\omega_server.exe -Action Allow
Start-Service omega_server
```

- `LocalService` is an unprivileged account; it needs only modify rights on the data folder (the `icacls` line).
- `--no-console` is implied. The log is the file in the data folder (there is no stdout).
- `Stop-Service omega_server` stops it gracefully. Remove it with `sc.exe delete omega_server` after a stop.
- A warned stop or restart and the health check: `omega_server admin` (§6).

[U] The SCM path is built and its refusal outside the SCM was checked; installing the service needs an elevated
shell, which the agent did not use. The 132on2d alternative still works: Task Scheduler, *At startup*, *Run whether
user is logged on or not*, `omega_server.exe` with `--no-console --data-dir C:\omega_server\data --config
omega_server.cfg`.

### 5.4 Docker

`tools/deploy/Dockerfile` builds the server alone (a `g++` build stage, then a slim Debian image running as the
unprivileged user `omega`). `Dockerfile.dockerignore` sends only the server's sources to the build (BuildKit, the
default builder since Docker 23).

```
docker build -f tools/deploy/Dockerfile -t omega_server .
docker volume create omega_data
docker run -d --name omega_server --restart unless-stopped --stop-timeout 30 \
    -p 10075:10075/tcp -p 10076:10076/udp -v omega_data:/data omega_server
```

- `/data` holds the config, the stores and the log. Put your `omega_server.cfg` there (from
  `/opt/omega_server/omega_server.example.cfg` in the image) with `bind=0.0.0.0` and your own `admin_token`. Without
  one the server starts with the defaults on `0.0.0.0:10075` (relay off). No secret is built into the image.
- `docker stop` sends SIGTERM: a graceful shutdown now. `--stop-timeout 30` leaves it time to save.
- Admin and health check from the host: `omega_server admin 127.0.0.1:10075 --token TOKEN status`, or inside the
  container: `docker exec omega_server /opt/omega_server/omega_server admin 127.0.0.1:10075 --token TOKEN status`.
- The in-level game traffic is between the players' games (§2.1), so only the lobby port and the relay's port are
  published.

For real PS2s publish the PS2 ports too (`-p 53:53/udp -p 10075:10075/tcp -p 10075:10075/udp -p 10080:10080/tcp`, with
the §10.1 config); the Dockerfile's header has the line, and how to give the unprivileged user port 53.

[U] The image has not been built here (no Docker on the agent's machine). 134az1 fixed its build (the single `g++`
line left out `omega_server_load.cpp`, so it could not link; it now runs `tools/deploy/build_omega_server.sh`) and ran
the same script with Debian bookworm's compiler version (g++ 12) on Ubuntu.

### 5.5 Stopping and restarting

| Command (console or `omega_server admin`) | Effect |
|---|---|
| `shutdown [now\|SECONDS\|30s\|5m] [reason]` | stops the server after the delay (default 60 s) |
| `restart [now\|SECONDS\|30s\|5m] [reason]` | the same, then starts again in the same process |
| `shutdown cancel` / `restart cancel` | cancels a pending stop |

- **The warnings.** Every logged-in player is told at once (`The server shuts down in 60 s: maintenance`) and again at
  60, 30, 10 and 5 s left; a cancel is announced too. Port players get a notice; a player without notices (a PS2)
  gets the same text as a private chat message from `omega_server`.
- **When it is due.** Each open game is closed and its result kept (§6.10). Every player gets the last notice and is
  logged out, the statistics and the social store are saved, and the connections close:
  `lifecycle: N connection(s) closed (...)`.
- **Shutdown** then ends the process (exit code 0). **Restart** keeps the process and its sockets: the config file,
  the stores and the policy file are read again and the log says `listening on ...; ... (restart N)`. Use it after
  editing the config or a store by hand. Changing `bind`, `port` or `relay_port` needs a process restart
  (`systemctl restart`, `Restart-Service`, `docker restart`).
- **Signals.** Ctrl+C, SIGTERM, the service's Stop, the console's `quit`, `--run-seconds` and the end of the
  `--parent-pid` process are a `shutdown now`.
- `status` shows a pending stop (`shutdown pending in N s: reason`).

## 6. Administration

**Checking a configuration (133on1).** `omega_server check [the server's options]` reads the config, the policy file
and each store exactly as the server would (the same `--config`, `--data-dir`, `--accounts`, ... options), resolves the
bind address, and prints one `ok` / `FAIL` line each and `CHECK OK` / `CHECK FAILED` (exit 0 / 1). It opens no port,
writes no file (no first policy copy) and does not fall back to a backup, so a store that does not parse is reported
instead of silently recovered. Run it after editing the config or restoring a backup, before restarting the service:

```
omega_server check --config /etc/omega_server/omega_server.cfg --data-dir /var/lib/omega_server
```

Admin commands run in the console, or remotely:

```
omega_server admin HOST:10075 --token TOKEN <command...>
omega_server admin HOST:10075 --user NAME --password PASSWORD <command...>
```

- `--token` needs `admin_token=` in the config.
- `--user` needs an account made admin with `admin NAME on`.
- Remote admin crosses the same unencrypted framing as logins (§7), so use it over a trusted network or a tunnel.
- A logged-in admin's game client can send the same lines (the port's Admin extension). Every admin action is logged
  as `admin: ...`.

| Command | Effect |
|---|---|
| `help` | the list |
| `players` / `games` / `accounts` | who is online (with platform and game), the open games (host address, players), every account (admin, policy version, ban) |
| `ban NAME 30m\|2h\|7d\|SECONDS\|perm [reason]` / `unban NAME` | a ban kicks the player now and refuses its logins (with the reason and time left) |
| `kick NAME [reason]` | disconnects the player |
| `close WORLD` | closes a game (its players get a notice) |
| `broadcast TEXT` | a notice to every port client online |
| `msg NAME TEXT` (134web1; also `tell`) | a private server line to one player online: a notice to a port client, a private chat line from "omega_server" to an original client |
| `cheats [on\|off]` | shows or sets `allow_cheats` live |
| `mods` | the mod policy and each connection's mod report |
| `relay` | the relay's limits and counters, one line per endpoint (132on2e) |
| `status` | a health check: uptime, connections by kind, players logged in and in games, games, accounts and bans, failed-login locks, statistics, and the relay's endpoints and bytes (132on2f; sample below) |
| `admin NAME on\|off` | makes an account an admin |
| `password NAME NEWPASSWORD` | sets a password (the log hides it) |
| `create NAME PASSWORD` | makes an account |
| `stats [NAME]` | every account's statistics record, or one in full |
| `results [N]` | the last N finished games (default 10) and each player's change |
| `limits [clear]` | the limits, the current login locks, the address blocks and the abuse counters (132on2h); `clear` lifts the locks, the account-creation counts, the login / chat rate buckets and the address blocks |
| `policy` | shows the usage and privacy pages and their version |
| `policy usage TEXT` / `policy privacy TEXT` / `policy privacy clear` | edits a page (`\n` is a new line). It **bumps the version**, so every account must accept again at its next connect. An empty privacy page is skipped |
| `announce list` / `announce add TEXT` / `announce del N` / `announce clear` | the announcement pages (MOTD), one page each, shown after the policies |
| `motd TEXT` | replaces announcement 1 (adds it if there is none) |
| `shutdown [now\|SECONDS\|5m\|cancel] [reason]` / `restart ...` | a warned graceful stop or in-process restart (132on2g; §5.5) |
| `contacts NAME` / `recent NAME` | an account's contact list and pending invitations, and its recent players (132on2g; ONLINE.md §6.15) |
| `filter [on\|off]` / `filter test TEXT` | the chat filter's default for players who have not chosen (not saved; set `chat_filter=` for good), and what it makes of a text (132on2g) |
| `quit` / `exit` | stops the server (console only; a `shutdown now`) |

**Health check.** `status` answers in one call, so a monitor (a scheduled task, a cron job, a container health
probe) can run `omega_server admin 127.0.0.1:10075 --token TOKEN status` and treat a first line that starts with
`status ok:` as healthy. A server that does not answer makes the command fail with a non-zero exit code. Sample:

```
status ok: omega_server, up 1d 01:01:01 (90061 s, since unix 1760000000)
  connections 3 (port 2, original 1), players logged in 2 (in a game 2, admins 0)
  games 1 (2 players in them, max_players 4)
  accounts 3 (banned 1), failed-login locks 0
  statistics: 2 records, 1 results
  relay: UDP port 10076, endpoints 2/64, datagrams received 4210, forwarded 4180 (612344 bytes), dropped 30
  social: 2 contact entries, 0 pending invitation(s); chat_filter=1
  abuse: 0 blocked address(es); since the start 3 login attempt(s) refused, 12 chat message(s) dropped, 1 flood disconnect(s)
  tick: 1805420 loop iterations, 52211 frames; work per iteration (last 4096) p50 0.012 ms, p99 0.410 ms, max 9.877 ms
  process: cpu 61.20 s, working set 7.1 MB (peak 12.3 MB)
  password work (PBKDF2): 41 job(s) since the start, 0 pending (worker threads)
```

`relay: off (relay_port=0)` replaces the relay line when the relay is off. `(unsaved changes)` after the statistics
means a save is pending (the server writes statistics at most 30 s apart, and at exit). The last four lines (132on2h)
are for capacity checks:
- `abuse:` the addresses blocked now and the anti-abuse counters (`limits` has the detail).
- `tick:` the server loop. "Work per iteration" is the time each loop pass spent on work (the wait for traffic
  excluded), over the last 4096 passes. A p99 of a few milliseconds is normal; tens of milliseconds mean the server
  is saturated (see §12).
- `process:` the CPU time used since the start, and the working set (memory) now and at its peak.
- `password work`: the PBKDF2 digests computed for logins and sign-ups. A `pending` count that stays high means the
  `password_threads` cannot keep up (raise them, or lower `pbkdf2_iterations` only if you must).

## 7. Editing the TOS and MOTD

**From the console** (recommended): `policy usage ...`, `policy privacy ...`, `announce ...` and `motd ...` take
effect at once and are saved to the policy file.

**By hand.** Edit `omega_policy.txt` while the server is stopped (it reads the file at start):

```
version=3
[usage]
The usage policy (the game's "Terms of use" page). Plain text; the game wraps it.
[privacy]
The privacy policy page. Leave the section empty to skip the page.
[announcement]
First announcement (the MOTD).
[announcement]
A second announcement page.
```

- Raise `version=` when the usage or privacy text changes, so that every player is asked to accept it again (the
  console does this itself). Announcements need no version change.
- Keep the text short. The game shows each page in its own scrolling box.

## 8. Logs

- **Text** (the default): `YYYY-MM-DD HH:MM:SS line`, in local time.
- **JSON** (`log_format=json`): one object per line, for a log collector:

  ```
  {"ts":"2026-10-20T23:06:04Z","level":"info","event":"result","msg":"result: game 1 '...', 184 s, 2 player(s)"}
  ```

  - `ts` is UTC.
  - `event` is the line's first word: `login`, `logout`, `account`, `conn`, `game`, `join`, `chat`, `stats`,
    `result`, `limit`, `admin`, `policy`, `mods`, ...
  - `level` is `warn` for limits, refusals and denials.
- **Worth watching:**
  - `limit:` lines (floods, password guessing);
  - `abuse:` lines (132on2h: refused login attempts, dropped chat, flood disconnects, blocked addresses; level `warn`);
  - `login refused`;
  - `admin:`;
  - `result:` (the finished games).
- **Rotation** (132on2g). When the log reaches `log_max_bytes` (default 10 MiB) it is renamed to `FILE.1` (the older
  ones move up to `FILE.2` ... `FILE.<log_keep>`, the oldest is deleted) and a new file is started. `log_max_bytes=0`
  turns this off, for a host whose own tools rotate it (logrotate with `copytruncate`, or journald under systemd).
- **Lifecycle lines:** `lifecycle: shutdown in N s (reason)`, `lifecycle: N connection(s) closed (...)`,
  `omega_server stopping`, and after a restart `listening on ... (restart N)`. Store recovery lines start with
  `store FILE`.
- The log file is opened shareable, so it can be read (or tailed) while the server runs.

## 9. Security notes

- **Passwords.** Stored as PBKDF2-HMAC-SHA-256 digests with a random 16-byte salt per account and 120000 iterations by
  default.
  - Raise `pbkdf2_iterations` on a fast host. Older digests are upgraded at each player's next login.
  - Unknown names are hashed against a dummy, so timing does not reveal which names exist.
- **The wire is not encrypted** (§5.1, §6.10). Logins and admin commands cross in clear text. For anything beyond a
  trusted LAN, put the server behind a VPN or an encrypted tunnel, and tell players not to reuse a password from
  elsewhere.
- **Guessing and floods.** These are limited by the login throttle, the per-address connection and registration
  limits and the per-connection frame rate (§6.10). Tune them with the keys in §4.
- **Anti-abuse** (132on2h; ONLINE.md §6.16). Every limit is a key in §4, and `0` turns it off:
  - **Login attempts** per address (`login_attempts_per_ip`, sign-ups included) and per account name from any
    address (`login_attempts_per_account`), per minute. Past them a login is refused before any password work, with a
    notice, so a password-guessing script costs the server almost nothing. This is on top of the failed-login
    lockout (`login_failures`), which only counts wrong passwords.
  - **Lobby chat** per player (`chat_per_minute`, `chat_burst`) and per address (`chat_per_minute_ip`). A line over
    the limit is dropped and the sender told: a notice for a port client, or (133on1) an original server message, the
    RT system message `<SFO_ServerMessage>` (ONLINE.md §3.7), for an original (PS2-kind) client, so a PS2 never
    receives port-only data. `chat_flood_kick` dropped lines within a minute disconnect the player.
  - **Flood disconnect.** A connection over `message_rate` / `message_burst`, or kicked for chat flooding, is a
    flood disconnect. `flood_block_after` of them from one address within `flood_window` block the address for
    `flood_block`: its new connections are closed at once. `limits` lists the blocks, and `limits clear` lifts them.
  - **Logging.** Each refusal, drop, kick and block is an `abuse:` line (`warn` in JSON), and `status` / `limits`
    count them.
  - A host behind which many honest players share one address (a LAN party, a carrier NAT) may need the per-address
    keys raised.
- **Password work off the loop** (132on2h). The PBKDF2 digests of logins and sign-ups are computed on
  `password_threads` worker threads, so a burst of logins no longer stalls the other players (§12). The admin
  `password` and `create` commands, and the one-time digest upgrade after `pbkdf2_iterations` is raised, still hash
  on the loop; they are rare.
- **The relay.** Off unless `relay_port` is set. Its tokens, same-game forwarding and rate limits are in §2.3.
- **Admin token.** Make `admin_token` long and random, or leave it empty and use admin accounts. Wrong tokens are throttled like failed logins, and a refused token is never written to the log.
- **The web admin page** (134web1, §14). Off by default; loopback only, so it is reached over an SSH tunnel. Its own
  security notes are in §14.4.
- **Run unprivileged.** Run it as an unprivileged user that owns only its working directory.
- **Malformed input (133on1).** Every byte from the network goes through fixed-size readers: the frame reader refuses
  a length over 64 KiB, each Medius request shorter than its original size is logged and dropped, the extension and
  RT decoders bound every read, and the SFOLobby text parsers work on bounded copies. The core test "Online server"
  includes a deterministic fuzz (`test_protocol_fuzz`): 300 random streams through the frame reader, 3000 random
  bodies through every decoder and parser, and 20000 random, zeroed and mutated frames of every message type from
  port and original sessions, logged in and not; nothing may throw, and the server must serve a fresh session after
  it.

## 10. PS2 clients

133on1: `--original-port N` (config `original_port=`) opens the SCE-RT listener for original clients (ONLINE.md §8.4).
The disc's INI names `syphonfilter-prod.pdonline.scea.com:10075`, so give 10075 to `original_port`, move `port`
elsewhere, and set `public_ip` to the address the PS2 reaches. `tools/run_pcsx2_original.ps1` prepares a local PCSX2
for it with the pnach (DNAS off, DISABLE_SECURITY on).

### 10.1 An unpatched disc on a real PS2 (134on5, ONLINE.md §8.7)

Three pieces, all on the server side, with no patch on the PS2:

**a) The RT security key.** The retail client encrypts its traffic to a 512-bit RSA key built into the disc. omega_server
serves it when the operator gives it the matching private key. The port does not ship that key.
1. Get the SCE-RT default Medius key from the Horizon Medius server (MIT licence): the `DefaultKey` in
   `Server.Medius/Config/ServerSettings.cs` at https://github.com/Horizon-Private-Server/horizon-server, three
   decimal numbers, n, e (17) and d.
2. Write them to a file next to the server, for example `omega_rt_key.txt`:
   ```
   n=<the decimal n>
   e=17
   d=<the decimal d>
   ```
   (Horizon's JSON shape, `{"n": "...", "e": "17", "d": "..."}`, is read too.) Keep the file private like any key.
3. In the config: `original_rt_key=omega_rt_key.txt`, and to check it against your own disc,
   `original_rt_elf=<path to SCUS_972.64 extracted from your disc>`.
4. `omega_server check --config ...` prints `ok original_rt_key: ... pair consistent, matches the disc's Medius public
   key ...`. At start the server refuses a key whose pair does not invert (`pow(pow(m,17,n),d,n) == m`) or whose n is
   not the disc's 64 bytes at EE address 0x00492bf0 (KM_GetMediusPublicKey).
   `original_rt_encrypt_replies=0` makes the server send its own messages plain after the key exchange (the client
   accepts both); the default 1 encrypts them as the original servers did.

The DISABLE_SECURITY patch keeps working with or without the key: a patched client never asks for encryption.

**b) DNAS.** Sony's DNAS servers are gone, and omega_server has no DNAS. Run a DNAS replacement that replays the
captured answers (they are Sony's data, so the port does not ship them and you obtain them yourself):
The optional [DNASrep companion kit](../tools/deploy/dnas/README.md), added 2026-11-03 at the user's request,
prepares the pinned gh0stl1ne/DNASrep US service alongside omega_server. Preparation is validated; its container
and unmodified PS2 authentication are not yet tested. Captures and certificates stay in ignored local output.

- clank-dnas (MIT, a Docker image built on DNASrep): https://github.com/hashsploit/clank-dnas; or
- DNASrep (AGPL-3.0, Apache + PHP + an OpenSSL 1.0.2 with the old SSL hello): https://gitlab.com/gh0stl1ne/DNASrep.
  Its `www/dnas/us-gw/packets` holds the US captures. Its README lists Syphon Filter: The Omega Strain (US and EU).

(The port itself ships no DNAS server, and the Azure kit of §13 leaves TCP 443 shut; the tested path is the DNAS-off codes.)
It must answer HTTPS on port 443 for `gate1.us.dnas.playstation.org` (NTSC-U; `eu` / `jp` for the other regions)
with the replacement's own certificates. Ignore its bundled DNS server (Bind9 / dnsmasq): omega_server's DNS points
the DNAS names at it (below). Note its address (it can be the omega_server host, if port 443 is free there). [U] DNASrep's
US certificate expired on 2026-04-16 (confirmed from the pinned certificate on 2026-11-03). Real PS2 acceptance
and any replacement certificate's trust compatibility remain unverified; do not assume a newly generated
certificate with the same subject/issuer will work.

**c) DNS.** Start omega_server with its DNS responder:
```
omega_server --config omega_server.cfg --original-port 10075 --port 10080 --dns 53
```
and in the config:
```
# this host, as the PS2 reaches it (also written into the login's ConnectInfo)
public_ip=192.168.1.20
# the MAS name's answer (default: public_ip)
dns_ip=192.168.1.20
# the DNAS replacement's address
dns_dnas_ip=192.168.1.21
# your router or ISP resolver for every other name (unset: refused)
dns_upstream=192.168.1.1
```
The log shows `dns (PORT-ONLY): UDP 0.0.0.0:53; syphonfilter-prod.pdonline.scea.com -> ..., gate1.{us,eu,jp}... -> ...`
and one line per answered query. Bind to an address the PS2 reaches (`bind=0.0.0.0` or the LAN address). On Linux
port 53 needs root or `setcap cap_net_bind_service=+ep omega_server`, and a running systemd-resolved may already hold
it on 127.0.0.53 (bind the LAN address instead). On Windows allow UDP 53 and TCP 10075 in the firewall.

**d) The PS2.** The disc's network setup (the game offers it when the memory card has no network configuration, or
use the Network Adaptor Start-Up Disc), "Your Network Configuration File":
1. Create a new configuration (or edit yours): connection type **Network Adaptor (Ethernet)**, hardware
   **Network Adaptor (Ethernet)**.
2. IP address: **Auto (DHCP)** is fine (or manual, if your network needs it).
3. DNS: choose **Do not use automatic** (manual) and set **Primary DNS = the omega_server host's address**
   (`192.168.1.20` above); leave the secondary empty, so no other resolver answers the game's names.
4. Save it to the memory card. Then in the game: title -> agent -> ONLINE -> this configuration.

The order the server sees:
1. DNS: `gate1.us.dnas.playstation.org answered`, then the DNAS replacement's own log;
2. `dns ...: syphonfilter-prod.pdonline.scea.com answered`;
3. `rt conn N: rt: type 0x12 (decrypted, context 7) ... the client's RSA public key`, then `sent its RC key (type 0x93)`;
4. the connect `(decrypted, context 3)`, then the usual Medius flow (ONLINE.md §8.5, §8.6).

The in-level traffic of a PS2 game is peer to peer on port 3658 (ONLINE.md §8.3 item 8).

**e) Hosting from a PS2 (134on7).** Before an original client may host, it resolves its own public address with the
server's NAT service (ONLINE.md §8.7). omega_server opens this service on UDP, on the same port number as the
original listener (UDP 10075 above), and logs `original clients: NAT service on UDP ...`. Allow that UDP port in the
firewall as well. On Windows: `New-NetFirewallRule -DisplayName "omega_server NAT" -Direction Inbound -Protocol UDP
-LocalPort 10075 -Action Allow`. Use `nat_port=N` (or `--nat-port N|any|off`) to choose another port. `public_ip`
must be the address the PS2 sees in the reply. Without the service the host shows "Failed to create mission".

Untested on real hardware so far (no PS2 at hand). The PCSX2 equivalent keeps the pnach's DNAS line, drops its four
DISABLE_SECURITY lines and sets `original_rt_key=`.

## 11. Test scripts and ports (132on2g)

The project's online test scripts (`tools/run_online_loopback.ps1`, `run_online_screens.ps1`,
`run_online_two_instances.ps1`) never use a fixed port. Each starts its own `omega_server` with `--port 0` (and
`--relay-port any` for the relay run) through `tools/online_server_common.ps1`, which reads the ports the server
chose from its log and passes them to the game instances. At the end, and on any failure, the script asks its
server to shut down (`omega_server admin ... --token <per-run token> shutdown now`), waits, stops it if it is still
there, and fails the run if a server is left. The server also has `--parent-pid PID`: it shuts down when that process
ends, so a killed script cannot leave it listening. A real server on 10075 on the same machine is therefore never
disturbed by a test run, and a test never collides with another agent's.

`tools/run_online_load.ps1` (132on2h, §12) follows the same rules: its servers use `--port 0`, `--relay-port any`, a
per-run admin token and `--parent-pid`, and the script checks that they are gone at the end.

The games' LAN sockets, however, use the original's fixed ports (3658 and the discovery port). 133on1:
`run_online_two_instances.ps1 -Address 127.0.0.137` binds omega_server (`--bind`), both games (`--online-server`) and
their LAN sockets (`--lan-address`) to another loopback address, so two-process runs of several clones on one machine
do not join each other's games. The default stays 127.0.0.1.

## 12. Load test (132on2h)

`omega_server load HOST:PORT --clients N [--group 4] [--chat 3] [--original-every 8] [--relay-seconds S] [--relay-rate R] [--prefix NAME] [--token TOKEN]` is a headless client
simulator (`src/port/app/omega_server_load.cpp`). It starts N clients at once, each on its own thread with the port's
client transport, and runs them through the server's whole path in phases (a barrier between phases, so every
phase is under full load):
1. connect, the hello (every 8th client is original-kind, as a PS2 would be), session begin, the policy and
   announcement pages, sign-up and login;
2. the lobby: the player list, three chat lines each (with the chat filter), the game list;
3. every 4th client creates a game, the other three join it;
4. each port joiner registers with the relay and sends R datagrams per second for S seconds to its host, which
   echoes them (the round trip is timed);
5. leave, logout, disconnect.

It prints the count and p50 / p99 / max latency of every operation, the relay's delivery, the extension frames the
original-kind clients received (must be 0), and the server's `status`. `--abuse` instead runs the anti-abuse
scenario against the default limits: a login hammer, a chat flood and three frame floods followed by a connection
from the then-blocked address.

`tools/run_online_load.ps1 [-Out DIR] [-Clients 64,128] [-RelaySeconds 10] [-RelayRate 30]` starts a server whose
per-address limits are off (all the clients share 127.0.0.1), runs the load for each client count, samples the
server process every 250 ms (CPU, working set, handles, threads), then starts a second server with the default
limits for the abuse scenario and checks its `abuse:` log lines. It ends with `LOAD RESULT ok` or `FAIL`.

**Results** (Windows 11, i9-13900H with 20 logical CPUs, Release build, server and clients on one machine,
`pbkdf2_iterations=120000`, relay 30 datagrams/s for 5 s per joiner; the 128-client run follows the 64-client one on
the same server):

| | before 132on2h | password work on 4 threads | + faster PBKDF2, batched saves | + coalesced roster (now) |
|---|---|---|---|---|
| 64 clients | **failed**: 63 of 64 sign-ups unanswered | ok in 16.8 s | ok in 11.0 s | ok in 11.5 s |
| sign-up p50 / p99 (64) | — | 2371 / 4324 ms | 850 / 1732 ms | 782 / 1690 ms |
| login p50 / p99 (64) | — | 4252 / 4415 ms | 1568 / 1737 ms | 1545 / 1675 ms |
| 128 clients | not reached | ok in 27.3 s | ok in 14.1 s | ok in 14.9 s |
| sign-up p50 / p99 (128) | — | 4551 / 8659 ms | 1335 / 3020 ms | 1602 / 3128 ms |
| login p50 / p99 (128) | — | 9024 / 9538 ms | 3174 / 3451 ms | 3237 / 3339 ms |
| join p50 (128) | — | 800 ms | 95 ms | 59 ms |
| relay round trip p50 / p99 (128) | — | 3.8 / 33.1 ms | 2.6 / 15.1 ms | 2.8 / 16.8 ms |
| loop work per pass p50 / p99 / max | (no answer) | 0.07 / 19.1 / 804 ms | 0.49 / 23.0 / 134 ms | 0.17 / 14.6 / 72 ms |
| server CPU (128): average / peak, of one core | — | 241% / 397% | 159% / 419% | 169% / 393% |
| peak working set | 6.5 MB | 36.1 MB | 34.5 MB | 12.1 MB |

The relay delivered and echoed every datagram (10800 of 10800 at 128 clients), and the original-kind clients
received no extension frame. The hot spots found and fixed:
1. **PBKDF2 on the server loop.** Every sign-up and login hashed its password (120000 iterations) on the one server
   thread, so 64 simultaneous sign-ups held the loop for seconds and the clients timed out. The password work now
   runs on `password_threads` workers; the answer is sent when it is done, and a second login or sign-up of the same
   connection meanwhile is refused.
2. **The PBKDF2 itself.** Each iteration re-hashed the HMAC key pads and padded byte by byte. The pads are now hashed
   once, and each iteration is two single-block compressions (the same digests; the server's CPU per digest in the
   load fell from about 0.25 s to 0.1 s).
3. **A store write per change.** Each sign-up rewrote the accounts file and each join the contacts file (an atomic
   write with a flush to disk each time). These are now written at most once a second, and at shutdown.
4. **The roster.** Each login, join and logout sent the whole player roster to every port client (n² frames of n
   entries). It is now sent once per loop pass, which also cut the memory peak to a third.

What remains is by design: sign-up and login latency under a burst is the password work itself (at 120000
iterations about 0.1 s of CPU per digest, four at a time here). A real burst of that size is unlikely; raise
`password_threads` on a bigger host. The remaining loop p99 of about 15 ms is the once-a-second store write
(an fsync).

## 13. Cloud VM (Azure) (134az1)

**2026-11-03 update:** [isolated deployment guide](../tools/deploy/azure/AZURE_QUICKSTART.md) supersedes the
historical defaults below. The optional `-WithDnas` companion opens 443 and sets DNAS DNS; `-WithWebAdmin`
adds HTTPS 8443 with one operator `/32` allow and an explicit deny for everyone else. New deployments require
a fresh resource group and create their own unpeered VNet. Requested group/VM: `stena-dev-test` / `stena-dev-sfos`.
Default sizing is now B2ls_v2 with 64 GiB Standard SSD. Azure execution and real PS2 DNAS remain unvalidated.

A small Linux VM with a static public IP, so real PS2s with the original disc can be pointed at omega_server from
anywhere. The kit is in `tools/deploy/azure/`; it creates nothing by itself:

| File | What it does |
|---|---|
| `deploy.ps1` | prints the `az` / `ssh` / `scp` commands; runs them only with `-Execute` |
| `main.bicep` | the VNet, the NSG, the NIC (fixed private IP 10.42.0.10) and an Ubuntu 24.04 LTS VM (SSH key only) |
| `cloud-init.yaml` | a template: installs `g++` and `git`, writes `/etc/omega_server/deploy.env`, installs `omega-server-install`, runs its `--prepare` |
| `omega-server-install.sh` | on the VM: the user, the folders, a swap file on a 1 GB VM, `omega_server.cfg`, the unit and its drop-in; builds from a tarball or a repository and starts the service |
| `teardown.ps1` | prints (or with `-Execute` runs) the deletion of the resource group |

### 13.1 What is opened (checked against `omega_server_main.cpp`)

| NSG rule | Listener in omega_server | Config key (written by the kit) | Who |
|---|---|---|---|
| UDP 53 | the DNS responder (`UdpSocket dns_socket`; UDP only, no TCP listener) | `dns_port=53` | the PS2's manual DNS |
| TCP 10075 | the original-client listener (SCE-RT; the disc's `MAS_PORT`) | `original_port=10075` | the PS2's lobby connection |
| UDP 10075 | the NAT service (the original host's address resolution, §10.1 e) | `nat_port=0` (= `original_port`, over UDP) | a PS2 that hosts a game |
| TCP 10080 | the port clients' framing (`port`), which also carries `omega_server admin` | `port=10080` | PC port players; the admin |
| TCP 443 | **not opened** (the port ships no DNAS server; `openDnas=false`) | — | — |
| TCP 22 | sshd | — | the operator's address only (`-SshSourceIp`) |

Nothing else is opened. TCP 53 is not, because the responder has no TCP listener (a PS2 resolves its names over UDP).
The web admin page (134web1, §14) needs no rule either: it listens on the VM's loopback and is reached through the SSH
port the operator already has.
The relay (UDP `relay_port`) is off and PS2 sessions are never offered it (§2.3). The in-level game traffic (UDP 3658)
goes between the players' consoles, not through the VM (§10.1 d). `-GameSourcePrefix A.B.C.D[/NN]` limits the game
ports to the players' addresses, which is advisable: the DNS responder answers only its own names (other names are
refused, so the VM is no open resolver), but anyone could query it.

### 13.2 Deploy

You need the Azure CLI logged in (`az login`) and an SSH key pair. From the repository root:

```
pwsh tools/deploy/azure/deploy.ps1 -ResourceGroup omega-rg -Location eastus -SshSourceIp <your public IP> -AdminKey ~/.ssh/id_ed25519.pub
```

prints every command. Read them, then run the same line with `-Execute`. The steps:
1. A resource group of its own, tagged `purpose=omega_server`.
2. A static Standard public IPv4 address (`omega-ip`). The script reads its address for the next step.
3. `cloud-init.yaml` rendered with that address (`public_ip`, `dns_ip`, and `dns_dnas_ip`, unset unless you
   pass `-DnasIp`), and the parameters file for `main.bicep`. Both go to `local/deploy/azure-omega/`.
4. `az deployment group create` with `main.bicep`.
5. The sources:
   - by default, `git archive` of only the server's files (`src/port/online`, `src/port/app/omega_server_main.cpp`,
     `src/port/app/omega_server_load.cpp`, `tools/deploy`; no game data, which the server never needs), copied with
     `scp`, then `sudo omega-server-install --tarball ...` on the VM;
   - or, with `-SourceRepo URL [-SourceRef BRANCH]`, cloud-init fetches only those files from that repository (a sparse,
     shallow clone) and builds them itself.

On the VM, `omega-server-install` writes `/var/lib/omega_server/omega_server.cfg` once:
- `public_ip` and `dns_ip`: the static IP;
- `bind=10.42.0.10`: the NIC's private address, which Azure maps the public IP onto. Binding it, rather than
  `0.0.0.0`, also keeps clear of systemd-resolved's `127.0.0.53:53`;
- `original_port=10075`, `port=10080`, `nat_port=0`, `dns_port=53`, `dns_dnas_ip`;
- a random `admin_token`.

It installs the unit of §5.2 with a drop-in that grants only `CAP_NET_BIND_SERVICE` (for 53 and 443) and
`LimitNOFILE=8192`. Then it runs `omega_server check` and starts the service. To give an unpatched disc the RT key
(§10.1 a), copy the key file to `/var/lib/omega_server/` (owner `omega`, mode 0640), uncomment `original_rt_key=` in
the config and run `sudo systemctl restart omega_server`. A config edit is kept by later `--tarball` updates.

To update the server later, run step 5 again (a new tarball and `--tarball`). If the address ever changes, run
`sudo omega-server-install --set-ip A.B.C.D`.

### 13.3 Pointing a PS2 at it

In the disc's network setup (§10.1 d), set the DNS to manual, with **Primary DNS = the VM's public IP** and the
secondary empty. Nothing else changes on the PS2. Through the home router, the PS2 then asks the VM:
1. DNS (UDP 53) for the MAS name;
2. the lobby on TCP 10075;
3. for a host, the NAT service on UDP 10075.

**DNAS.** The retail disc runs Sony's DNAS check before it connects, and Sony's DNAS servers are gone. The port does not
ship a DNAS server (it would have to impersonate Sony's service). The tested path is the DNAS-off / DISABLE_SECURITY codes
from `tools/pcsx2/SCUS-97264_D5605611.pnach`: PCSX2 applies them as a patch file; on a real PS2 enter the same
addresses and values as a code list in a cheat device (GameShark / CodeBreaker / Action Replay MAX; raw form in
tools/ps2/SCUS-97264_online_raw_codes.txt) and boot the disc
through it. With them the disc skips DNAS and the RT encryption and goes straight to this VM.

The player's router must let the console's outgoing connections through (all home routers do). For a PS2-hosted game,
the joiners reach the host's console directly on UDP 3658, so the host's router must allow or forward that (§2.5).

### 13.4 Checking it

```
ssh omegaadmin@<IP> sudo journalctl -u omega_server -f                  # the live log (stdout)
ssh omegaadmin@<IP> sudo tail -f /var/lib/omega_server/omega_server.log # the log file (rotated, §8)
ssh omegaadmin@<IP> 'sudo sh -c "/opt/omega_server/omega_server admin 10.42.0.10:10080 --token $(sed -n s/^admin_token=//p /var/lib/omega_server/omega_server.cfg) status"'
ssh omegaadmin@<IP> sudo cat /var/log/cloud-init-output.log             # the first boot, the build
```

At start the log lists the listeners. A PS2's arrival then shows, in this order:
1. `dns <PS2's public IP>: gate1.us.dnas.playstation.org (type 1) answered`;
2. the MAS name;
3. `rt conn N: ...` (§10.1).

`omega_server check --data-dir /var/lib/omega_server --config omega_server.cfg` (run as `omega`) checks an edited
config without starting anything.

### 13.5 Tearing it down

```
pwsh tools/deploy/azure/teardown.ps1 -ResourceGroup omega-rg              # prints
pwsh tools/deploy/azure/teardown.ps1 -ResourceGroup omega-rg -Execute     # deletes the group and everything in it
```

The script deletes only a group tagged `purpose=omega_server`. It prints how to copy the accounts and statistics off
first. The public IP is billed until it is deleted, even while the VM is stopped (deallocated).

### 13.6 Cost (approximate)

Pay-as-you-go Linux prices in East US, 730 hours a month; other regions differ, so check the Azure pricing calculator.

| Item | Per month |
|---|---|
| VM Standard_B1s (1 vCPU, 1 GiB; the default) | about US$7.60 |
| or Standard_B1ms (1 vCPU, 2 GiB) / Standard_B2s (2 vCPU, 4 GiB) | about US$15 / US$30 |
| static Standard public IPv4 | about US$3.65 |
| 30 GB Standard HDD OS disk (`Standard_LRS`) | about US$1.50 |
| outbound traffic | the first 100 GB a month are free; the lobby uses a few KB per player-minute |

Total with B1s: about **US$13 a month**. Deallocating the VM (`az vm deallocate`) stops the VM charge but not the IP or
the disk. The B1s runs the server comfortably (the load test, §12, peaked near 12 MB). The first build takes a few
minutes there: one compiler job, with the swap file.

[U] Not deployed: the agent had no permission to create Azure resources. What was checked:
- `main.bicep`: `bicep lint` and `bicep build` (the standalone Bicep CLI 0.30.23) are clean.
- The rendered cloud-init: `cloud-init schema` says it is valid, and its embedded script equals the committed one.
- `omega-server-install.sh --prepare` / `--tarball` / `--set-ip`: run under systemd on Ubuntu 24.04 (WSL) from a
  `git archive` tarball, with loopback addresses in place of the VM's (§5.2).
- `deploy.ps1` (print mode, and its refusals of `0.0.0.0/0` and of a private key) and `teardown.ps1`: run in
  Windows PowerShell 5.1 and PowerShell 7.

Untested: cloud-init's first boot on a real VM, the NSG, `-Execute` against Azure, and a real PS2 over the internet.

## 14. The web admin page (PORT-ONLY, 134web1)

A page in the browser for what the console and `omega_server admin` do: the server's state, the players with their
platforms, the open games, recent results, the bans, a live log, and the common actions. It is port-made (the original
Medius operator tools were never on the disc). Code: `src/port/online/online_web_admin.*` (our own small HTTP/1.1
server inside omega_server's loop; no third-party code, no CDN; the page is one self-contained HTML file with its
CSS and script inline).

### 14.1 Turning it on

It is **off by default**. In the config (§4):

```
web_admin=1
# default 10081
web_port=10081
# default 127.0.0.1; only loopback addresses are accepted in this version
web_bind=127.0.0.1
# a web admin is signed out after this long without a request (default 30m; at most 12 h per session)
web_session_idle=30m
```

or on the command line: `--web-admin [--web-port N] [--web-bind IP]`. At start the log says
`web admin (PORT-ONLY): http://127.0.0.1:10081/ ...`, and `omega_server check` reports the setting. A `web_bind` that
is not a loopback address (`0.0.0.0`, a LAN or public address) is **refused at start** in this version: the page
speaks plain HTTP, so it must not face a network. The web port is opened once per process: an in-process `restart`
keeps it (and signs the web admins out); changing `web_*` needs a process restart.

### 14.2 Reaching it

- On the server host: browse `http://127.0.0.1:10081/`.
- From your own machine: tunnel it over SSH, then browse `http://127.0.0.1:10081/` locally:

```
ssh -L 10081:127.0.0.1:10081 omegaadmin@IP
```

  (`omegaadmin` is the Azure kit's default user, §13; use the server's own user elsewhere). The tunnel carries the page
  encrypted; nothing on the server is opened to the network.

**Signing in.** Leave the account name empty and give the `admin_token`, or give an admin account's name and password
(`admin <name> on` makes one). The sign-in goes through the same limits as the rest of the server: the token through
the failed-login throttle under the name `<admin token>` per address (as `omega_server admin --token`), an account
through `login_attempts_per_ip` / `login_attempts_per_account` and the failed-login throttle of the game's login. An
account that is not an admin, or is banned, is refused. The password work runs on the password threads.

### 14.3 What it shows and does

Refreshed every 3 seconds (the log every 2):
- **Server:** name, version, uptime, connections (port / original), players logged in, games, accounts and bans,
  the finished games kept, the loop's work (p99), the process's CPU and memory, a pending shutdown / restart.
- **Players:** every connection, logged in or not: name, **platform** (ONLINE.md §7.1), connection kind (port /
  original), address, where (lobby, an original client's channel, in a game), the game, how long it has been connected.
  - Platform: "PS2 (original disc)" for an original (SCE-RT) session, with its RT connect line as a note. A real PS2
    and PCSX2 send the same bytes, so the server cannot tell them apart (ONLINE.md §7.1 lists what was checked).
  - "PC (Windows)", "PC (Linux)", "PS Vita", "PS5" for a port client that sends the Hello's `os` (134web1 and later).
  - "port (unknown)" for an older port client.
- **Open games:** world id, name, mission / filter (from the host's own statistics record, ONLINE.md §3.6; until it
  arrives, the four numbers of the game name), host and its address, the players with their platforms, password, age.
- **Recent results:** the last 20 finished games, each player's statistics change. **Bans** with an Unban button.
- **Accounts:** a separate authenticated search and page view of all stored accounts, including offline accounts.
  It shows ID, name, creation time, admin flag, active ban status, expiry and reason, with Ban / Unban actions. The
  endpoint returns at most 50 rows per request, sorted by ID; the 3-second status refresh does not fetch it. Password
  salts, digests and session tokens are never returned by this endpoint.
- **Log:** the last 500 lines of the server log, appended as they come.

Every action is a POST that runs the console's own command through `OmegaServer::admin_command`, the code path of the
console and `omega_server admin`; the audit line names the web admin (`admin web:<name>: ...`):

| Page action | Console command |
|---|---|
| Announce | `broadcast <text>` |
| Message (a player's row) | `msg <name> <text>` (new in 134web1, also in the console: a private server line; a port client gets a notice, an original client a private chat line from "omega_server") |
| Kick | `kick <name> [reason]` |
| Ban / Unban | `ban <name> <duration> [reason]` (30m, 2h, 7d, seconds or perm) / `unban <name>` (the account store's own bans) |
| Close (a game's row) | `close <world id>` |
| Shutdown / Restart | `shutdown <seconds> [reason]` / `restart <seconds> [reason]` (seconds, 5m or now) (the players are warned) |
| Cancel pending | `shutdown cancel` |

### 14.4 Security notes

- **Loopback only, plain HTTP.** No TLS in this version; the bind is refused unless it is 127.0.0.0/8 or `localhost`.
  Anyone with a shell on the server host can reach the port, but still needs the token or an admin account.
- **Sessions.** A 256-bit random token in the cookie `omega_admin_session` (`HttpOnly; SameSite=Strict; Path=/`),
  kept in memory only; idle after `web_session_idle`, at most 12 hours, at most 32 at once; a restart signs everyone
  out; Sign out ends it.
- **CSRF.** Every POST needs the session's own CSRF token (header `X-CSRF-Token`, or a `csrf` form field), the header
  `X-Omega-Admin: 1` (a cross-site form cannot send it, and a cross-site script would need a CORS preflight the server
  never grants), a form body, and, when the browser sends `Origin`, the page's own origin.
- **DNS rebinding.** Only `Host: 127.0.0.1:<port>`, `localhost:<port>` (or the configured loopback bind) is answered.
- **The page.** A Content-Security-Policy with a per-response nonce (no other script or style runs, nothing is loaded
  from elsewhere, no framing); every value from the server is inserted as text, never as HTML.
- **Limits.** One request per connection, 10 s for a request to arrive, 16 connections at once, 8 KiB of headers,
  16 KiB of body, no chunked bodies.
- **Logging.** Sign-ins, refusals, sign-outs and every action are logged; the token and passwords never are.

### 14.5 Tests

The core test "Online server web admin" (`tests/online_web_admin_tests.cpp`): the HTTP parser (each refusal: 400,
413, 431, 501, 505) and the exact response bytes; the form, cookie and JSON helpers; the config keys and the refused
public bind; the Hello's `os` both ways; sign-in (the token throttle locks after `login_failures`, a non-admin and a
wrong password are refused), the cookie flags, CSRF, the marker header, the Origin and Host checks, idle expiry, a
restart, a request timeout; the status JSON's shape with a Windows client, an older client, a Vita client and an
original session; every action and its audit line; and a loopback run with omega_server's two listeners, a port
client and the page over real sockets.
