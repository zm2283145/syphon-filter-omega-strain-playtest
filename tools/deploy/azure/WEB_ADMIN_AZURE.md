# Azure HTTPS web admin

`omega_server`'s web admin is an HTTP service bound only to `127.0.0.1:10081`. This optional Ubuntu 24.04 installer puts nginx on HTTPS TCP 8443, which leaves TCP 443 available for DNAS. The public IPv4 address and the operator's current source IPv4 address are explicit inputs. It does not run from cloud-init by itself.

## Network and certificate

In the Azure NSG, allow **inbound TCP 8443** to the VM from the operator's current public IPv4 address **`ADMIN_SOURCE_IP/32` only**. Keep the existing game/DNAS rules separately. When the operator's address changes, update that NSG source and rerun the installer with the new `--admin-source-ip`; nginx has its own matching source allowlist. Do not expose TCP 10081 in the NSG or bind the backend to a public address.

The Azure deployment wrapper passes the public IPv4 and admin source CIDR as positional arguments. To run the same installer directly after copying it to the VM:

```sh
sudo sh install-web-admin.sh PUBLIC_IP ADMIN_SOURCE_IP/32
```

The installer requires the existing `/var/lib/omega_server/omega_server.cfg`, installs nginx and OpenSSL through `apt`, generates `/etc/omega_server/web_admin.crt` and a root-only private key with `IP:PUBLIC_IP` in the certificate SAN, writes `/etc/nginx/conf.d/omega-web-admin.conf`, and sets `web_admin=1`, `web_port=10081`, `web_bind=127.0.0.1`. It backs up changed config files, checks `nginx -t`, restarts `omega_server`, and starts/reloads nginx. Re-running with the same arguments keeps the certificate and creates no new config backup. A changed public IP requires a deliberately rotated certificate or a matching operator certificate; the installer refuses a SAN mismatch.

For an operator-managed certificate whose SAN contains `IP:PUBLIC_IP`, supply both paths:

```sh
sudo sh install-web-admin.sh --public-ip PUBLIC_IP --admin-source-ip ADMIN_SOURCE_IP/32 \
  --cert /etc/omega_server/operator.crt --key /etc/omega_server/operator.key
```

The installer never copies a private key into the repository. Keep any operator key readable by root for nginx and rotate it through the operator's certificate process. The self-signed certificate is not automatically trusted by browsers. Compare its SHA-256 fingerprint through the established SSH connection before adding it to a local trust store or accepting the browser's certificate warning:

```sh
ssh omegaadmin@PUBLIC_IP 'sudo openssl x509 -in /etc/omega_server/web_admin.crt -noout -fingerprint -sha256 -ext subjectAltName'
echo | openssl s_client -connect PUBLIC_IP:8443 2>/dev/null | openssl x509 -out ./omega-web-admin.crt
openssl x509 -in ./omega-web-admin.crt -noout -fingerprint -sha256 -ext subjectAltName
```

Then browse `https://PUBLIC_IP:8443/`. The existing admin token or admin account controls sign-in; this proxy does not create credentials. Verify the page and `/api/session` from the allowed address. A different address should be rejected by both the NSG and nginx. The certificate will expire after 365 days unless replaced or renewed.

## Request checks

The backend's Host and CSRF checks stay enabled. nginx accepts only `Host: PUBLIC_IP:8443`, rejects nonmatching Origin values, and requires the exact `Origin: https://PUBLIC_IP:8443` on POST. Only after that check does it forward to loopback with `Host: 127.0.0.1:10081` and `Origin: http://127.0.0.1:10081`, which are the values the unchanged backend accepts. nginx discards client-supplied forwarding headers, adds `Secure` to the admin session cookie, and uses the actual TCP peer address for its allowlist. The backend still requires `X-Omega-Admin: 1`, a session cookie, and its CSRF token for authenticated POST actions.

The default nginx site may remain installed on port 80; this script does not alter existing nginx sites. Keep port 80 closed in the NSG unless separately needed. The backend remains directly accessible on the VM through SSH port forwarding for diagnosis.

## DNAS service controls

The patched [Go companion](../dnas-go/README.md) uses `omega_dnas.service`. Install the restricted socket
helper with `tools/deploy/dnas/install-control.sh`, then set `dnas_control=1` in the game server configuration.
The authenticated dashboard exposes status, start, stop and restart. These operations affect DNAS only;
they do not restart the lobby or disconnect existing port sessions. DNAS is used only by original clients.
The socket helper preserves the game server's existing privilege restrictions and does not grant shell access.
