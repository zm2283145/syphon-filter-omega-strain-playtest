# Isolated Azure test server: lobby, DNS, DNAS and private-access web admin

Use a **new resource group**. The deployment creates one Ubuntu 24.04 VM, its own VNet/subnet, NIC and static
public IPv4. It accepts no existing VNet/subnet parameter and creates no peering, VPN, gateway or private endpoint.
The helper refuses to execute against an existing resource group. A VNet is required by Azure; this one is
dedicated to this VM and is not connected to other tenant networks.

User-selected names: resource group **stena-dev-test**, VM **stena-dev-sfos**, new network
**stena-dev-sfos-vnet**. If you precreate these in Azure Portal, **do not run this new-infrastructure helper**;
use a separate installation-only session on that VM after checking its dedicated network and NSG. No existing
resource is adopted or reconfigured automatically by `deploy.ps1`.

The lobby and DNS run in `omega_server`. The optional DNASrep companion runs in its own Docker container.
The existing web admin stays bound to loopback behind a modern HTTPS proxy on **8443**. Azure permits that port
only from the operator's single public IPv4 `/32`, then explicitly denies other sources, including the default
VNet allow rule. The admin login is still required. DNAS keeps TCP 443.

**Current deployment (2026-11-03):** the user's precreated `stena-dev-sfos` VM was configured in the actual
resource group recorded in the operator's private deployment notes, with its dedicated, unpeered VNet. The live DNAS companion was subsequently
switched to the patched [Go implementation](../dnas-go/README.md); the new-infrastructure wrapper below still
prepares the PHP companion. The live Go service passed a legacy handshake and captured-response probe;
unmodified PS2 authentication and gameplay still need an actual console test. See
[deployment handoff](../../../research/SERVER_DEPLOYMENT_HANDOFF_20261103.md) for the live installation.

## 1. Prepare locally

Open PowerShell in the private port repository. Ensure the deployment changes are committed: the helper sends
server code from Git HEAD, never your ISO or extracted game assets.

Select the intended subscription yourself (especially if Azure CLI was previously logged into a work tenant):

```powershell
az login
az account list --output table
az account set --subscription '<YOUR SUBSCRIPTION ID>'
```

Use an existing SSH key or create a new dedicated one without overwriting another key:

```powershell
ssh-keygen -t ed25519 -f "$env:USERPROFILE/.ssh/omega_azure"
```

Prepare a fresh local DNAS folder. Only the local bundle contains the downloaded upstream captures/certificates:

```powershell
python tools/deploy/dnas/prepare.py --out local/deploy/dnas-azure-1
$operatorIp = (Invoke-RestMethod 'https://api.ipify.org').Trim()
```

The discovered address is your current outbound public IP, not a LAN address. If you use a VPN, capture the
address of the connection you will use to administer the VM. It is not committed to the repository.

## 2. Preview the isolated deployment

```powershell
$deployment = @{
    ResourceGroup = 'stena-dev-test'
    Name = 'stena-dev-sfos'
    VmName = 'stena-dev-sfos'
    Location = 'eastus'
    SshSourceIp = "$operatorIp/32"
    WebAdminSourceIp = "$operatorIp/32"
    AdminKey = "$env:USERPROFILE/.ssh/omega_azure.pub"
    SshIdentityFile = "$env:USERPROFILE/.ssh/omega_azure"
    VmSize = 'Standard_B2ls_v2'
    GameSourcePrefix = "$operatorIp/32"
    WithDnas = $true
    DnasBundle = 'local/deploy/dnas-azure-1'
    WithWebAdmin = $true
}
& tools/deploy/azure/deploy.ps1 @deployment
```

Preview creates local configuration files and prints the commands; it does not contact Azure to create resources.
The VM size is an example for testing all services; check current availability and pricing in your subscription.
The recommended setup is 2 vCPUs / 4 GiB, Canonical Ubuntu Server 24.04 LTS x64 Gen2, a 64 GiB Standard SSD,
and a Standard static public IPv4. See the [Bsv2 size table](https://learn.microsoft.com/en-us/azure/virtual-machines/sizes/general-purpose/bsv2-series).
Initially `GameSourcePrefix` also limits game/DNS/DNAS traffic to your public IP. You can deliberately use
`Internet` for game access when inviting outside testers; **it does not broaden web admin or SSH access**.

To actually create billable resources, run the same command with **`-Execute`** after reviewing the preview:

```powershell
& tools/deploy/azure/deploy.ps1 @deployment -Execute
```

The helper creates a new static public IP, renders the VM configuration with that IP, builds/starts the lobby,
uploads the prepared DNAS bundle, and installs the companion and HTTPS admin proxy. It does not join existing
tenant networks. Do not use this new-deployment helper to update a live server: it refuses an existing group.
An installation failure does not delete the resource group; inspect the reported stage before retrying anything.

Azure operations follow the [Azure CLI VM workflow](https://learn.microsoft.com/en-us/azure/virtual-machines/linux/quick-create-cli).
The companion installer uses [Docker's Ubuntu apt repository](https://docs.docker.com/engine/install/ubuntu/).

## 3. Access and verify

- Web UI: `https://<VM-PUBLIC-IP>:8443/`, from the allowed address. See
  [HTTPS admin setup](WEB_ADMIN_AZURE.md) for the initial TLS certificate fingerprint/trust and sign-in.
- Port clients: `<VM-PUBLIC-IP>:10080`.
- Original PS2: manual primary DNS = `<VM-PUBLIC-IP>`. DNAS goes to the same public IP on 443;
  the original lobby uses TCP 10075 and NAT discovery uses UDP 10075.
- Original discs additionally require the operator-supplied Medius private key configured as `original_rt_key`.
  The deployment does not supply that key. See `research/ONLINE_DEPLOY.md` section 10.1.
- PS2 in-game traffic remains peer-to-peer UDP 3658 between players. Hosting this lobby does not relay original
  PS2 gameplay or solve every home-router NAT configuration.

From PowerShell, use your dedicated SSH key:

```powershell
ssh -i "$env:USERPROFILE/.ssh/omega_azure" omegaadmin@<VM-PUBLIC-IP>
```

On the VM, inspect status without showing account credentials:

```sh
sudo systemctl status omega_server --no-pager
sudo journalctl -u omega_server -n 40 --no-pager
sudo nginx -t
sudo sh -c 'cd "$(cat /etc/omega_dnas/current)" && docker compose -p omega-dnas logs --tail 40 dnas'
```

Verify an unpatched original client gets through DNAS, encrypted lobby login, then create/join and in-level
play in both host directions. A running container or a reachable web page is not sufficient proof.

## Network rules

| Service | Public port | Allowed source |
|---|---|---|
| SSH | TCP 22 | Operator public IP only |
| Web admin HTTPS | TCP 8443 | Operator public IP only; explicit deny for all others |
| DNS | UDP 53 | `GameSourcePrefix` |
| DNAS | TCP 443 | `GameSourcePrefix`, only with `-WithDnas` |
| Original PS2 lobby / NAT | TCP / UDP 10075 | `GameSourcePrefix` |
| Port lobby | TCP 10080 | `GameSourcePrefix` |
| Web admin backend | TCP 10081 | Loopback only; no public NSG rule |

If your home public IP changes, update the SSH and web-admin allow rules in the VM's dedicated NSG through
Azure Portal, and update the proxy's matching source restriction using the web-admin installer instructions.
Keep the explicit web-admin deny rule. Do not set the admin source to Internet or an entire home-ISP range.

The DNS responder has no upstream resolver by default, so it answers the game's configured names without
becoming an unrestricted public DNS relay. No cross-VNet connection is part of this template.
