# Optional DNASrep companion for NTSC-U PS2 clients

This adds a separately operated DNAS service alongside `omega_server`. It does not link DNAS code into the
lobby server or alter native-port login. The user requested this integration on 2026-11-03, superseding the
earlier decision to leave DNAS entirely to an operator's external setup.

**Status: preparation tested; container build, old SSL handshake and unmodified PS2 authentication NOT yet
validated.** Docker is not installed in the current Windows/WSL environment. Do not describe this as a verified
DNAS pass. The active lobby server, PS2 settings and Azure resources have not been changed.

Upstream: <https://gitlab.com/gh0stl1ne/DNASrep>, pinned commit
`aa05e10c07d1c241e8324a0e563952bace0fe608`. Its README lists US and EU Omega Strain captures. This kit serves
the **US gateway only**, for our SCUS-97264 target. DNASrep is AGPL-3.0; its license, exact deployed PHP source,
local changes and adapter are offered at `/dnas-source/LICENSE.txt` and `/dnas-source/source.tar.gz`.
Downloaded captures and certificates are confined to ignored `local/` output and are not added to this repo.

## Prepare

From the repository root, with Python 3.10+ and Git:

```powershell
python tools/deploy/dnas/prepare.py --out local/deploy/dnas-test-1
```

An existing upstream checkout can be supplied using `--source-checkout PATH`. The script reads the pinned Git
tree, not working-tree files; it also handles Windows Git's nonfunctional text symlinks. An existing output
directory is refused. No server, firewall, Docker daemon or cloud service is started or changed.

The generated `context/` contains the US PHP service and captures; `certs/` is mounted read-only at runtime.
The upstream generic force-success fallback is disabled. A successful test must use the captured protocol,
not an unconditional generic answer. Do not add this output folder to Git or copy it into the port's image.

## Build and run on a Docker host

Copy the generated folder to a Docker host, then run from that folder:

```sh
docker compose build dnas
docker compose up -d dnas
docker compose logs dnas
```

It binds **127.0.0.1:443 by default** for initial inspection. For a LAN test, set `DNAS_BIND_IP` to the host's
LAN interface address before `docker compose up -d dnas`, e.g. `export DNAS_BIND_IP=192.168.1.20` in a POSIX
shell or `$env:DNAS_BIND_IP='192.168.1.20'` in PowerShell. This changes only the companion. Stop it with
`docker compose stop dnas`; do not stop a lobby server while players are connected.

The Docker recipe uses the Ubuntu 16.04 / Apache / PHP 7 / OpenSSL 1.0.2 generation used by
<https://github.com/hashsploit/clank-dnas> for the PS2's old handshake. This is an obsolete compatibility stack:
keep initial testing on a restricted LAN. Modern browser HTTPS success does not establish PS2 compatibility.
There is no DNS daemon in this container and no port 53 conflict with omega_server. Only TCP 443 is exposed.
The endpoint paths are `/us-gw/v2.5_i-connect` and `/us-gw/v2.5_others`.

**Certificate boundary:** inspected upstream US certificate: notBefore 2016-04-18, notAfter 2026-04-16.
Startup reports expiry. Whether the original DNAS client rejects its dates remains untested. Do not assume
that generating an arbitrary new certificate preserves the PS2's trust behavior, or change the console clock
to conceal a failure. Keep this as an explicit test result; replacement certificate compatibility needs proof.

## Connect omega_server and a PS2

The existing `omega_server` DNS responder already supports this; no message-handler change is needed.
At the next planned server restart, merge the following into its existing configuration (example addresses):

```ini
dns_port=53
dns_ip=192.168.1.20
dns_dnas_ip=192.168.1.20
```

`dns_ip` is the lobby server address and `dns_dnas_ip` is the companion host address. They may be the same
machine or different machines. Set the PS2's manual primary DNS to the lobby server's DNS address. Use the
original US disc without DNAS-off cheats or executable patches when validating this path.

The current responder maps US/EU/JP DNAS names to one address; this US-only service does **not** imply EU/JP
support. Use an isolated US test setup. The lobby still needs its original SCE-RT listener and matching
operator-supplied Medius key for an unmodified disc (`research/ONLINE_DEPLOY.md` section 10.1). DNAS does not
replace that key or solve gameplay networking. PS2 gameplay still requires reachable peer UDP 3658.

The Azure deployment remains opt-in: its default closes TCP 443. `-WithDnas -DnasBundle PATH` now uploads
this prepared bundle, installs the companion, routes DNAS DNS to the VM's public IP and opens TCP 443 only
from `GameSourcePrefix`. See [isolated Azure setup](../azure/AZURE_QUICKSTART.md). Preview mode does not
install anything. Real console authentication remains a separate acceptance test.

## Acceptance sequence

1. Build the container and check Apache configuration/startup; verify the source offer and that PHP diagnostics
   do not contaminate binary responses. Validate DES availability with this pinned service.
2. Confirm omega_server's DNS sends the US DNAS name to the companion, and the MAS name to the lobby.
3. From an original client with DNAS bypass disabled, capture the companion access/error log and the console
   result. A web request or TCP connection alone is not a DNAS pass. Record certificate/SSL failures separately.
4. Then verify encrypted lobby login, create/join, and gameplay in both PS2-host and PC-host directions.

No console authentication result is claimed by the preparer's `manifest.json`.
