# Go DNAS companion

The current Azure installation uses [NoTjugotre/dnasrep-go](https://github.com/NoTjugotre/dnasrep-go),
pinned to `cd277e9a8e9d27a7f4f53efd3e498af17dda020f`, with the source-only `hardening.patch`.
The earlier PHP companion remains available for rollback. Native port clients bypass DNAS;
original PS2 and unpatched PCSX2 clients use this separate service.

## Build and install

From the repository root, with Git, Go and Python available:

```powershell
python tools/deploy/dnas-go/prepare.py --out local/deploy/go-dnas-1
```

The preparer checks out the pinned revision, applies the patch, runs Go tests, and builds a Linux amd64
bundle. Downloaded captures and original certificates stay under ignored `local/`; they are not added
to this repository. The bundle includes upstream license and README files. `--source-checkout PATH`
can use an existing upstream clone. Output must be a fresh directory under `local/`.

Copy the bundle and `install.sh` to the intended Ubuntu VM, then explicitly install:

```sh
sudo sh install.sh /path/to/omega_dnas_go.tar.gz PRIVATE_IPV4
```

This switches `omega_dnas.service` to a dedicated `omega-dnas` user, retaining previous units,
releases and the stopped PHP container. It listens on TCP443 at the private NIC address; Azure
forwards the VM's public endpoint. Its own DNS listener is disabled because `omega_server` owns UDP53.
US captured replies are required (`-force-success=off`). Do not replace original certificates merely
because their dates have expired: the legacy client protocol has its own certificate requirements.

## Admin controls

Install the files under `tools/deploy/dnas/` with its `install-control.sh`, and set `dnas_control=1`
in the server config. The web UI exposes status/start/stop/restart through an authenticated, CSRF-checked
action. The game server remains unprivileged with `NoNewPrivileges=true`.

A root-owned Unix socket, accessible only to group `omega`, accepts exactly those four operations for
`omega_dnas.service`. The client and root handler bound request size and execution time; arbitrary
commands and unit names are not accepted. No sudo grant is required.

## Validation and limits

The patch bounds headers, request bodies, TLS records and SSLv2-compatible hellos; rejects ambiguous
HTTP framing; checks short client hellos; and limits connection count and handshake/request time.
Upstream plus added tests pass. The live Azure service also passed an SSLv2-compatible hello,
legacy TLS handshake, raw US response replay and request-derived encrypted response test on 2026-11-03.
This is protocol-level evidence, not a claim that a physical PS2 has completed authentication or gameplay.
The custom legacy TLS implementation has not received a comprehensive security audit.

## Rollback

Stop `omega_dnas`, restore the intended saved unit from `/etc/systemd/system/omega_dnas.service.previous.*`,
run `systemctl daemon-reload`, and start the service. Inspect the selected unit before restoring it:
multiple backups can refer to different Go releases or the PHP wrapper. Keep TCP443 owned by one service.
