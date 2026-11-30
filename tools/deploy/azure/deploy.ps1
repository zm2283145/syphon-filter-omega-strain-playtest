<#
.SYNOPSIS
omega_server on one small Azure Linux VM for real PS2s (134az1; research/ONLINE_DEPLOY.md "Cloud VM (Azure)").

.DESCRIPTION
PORT-ONLY. Prints the az / ssh commands that create the deployment; runs them only with -Execute. Steps:
  1. a resource group tagged purpose=omega_server (teardown.ps1 deletes only such a group);
  2. a static Standard public IPv4 (its address goes into cloud-init and omega_server.cfg as public_ip);
  3. cloud-init.yaml rendered with that address, and a parameters file for main.bicep;
  4. az deployment group create with main.bicep (VNet, NSG, NIC, Ubuntu 24.04 LTS VM);
  5. the server's sources: a `git archive` of only the server's files copied with scp and built on the VM
     (or -SourceRepo URL: the VM fetches only those files itself).
Requires the Azure CLI logged in (az login) for -Execute; this script never logs in or out.

.EXAMPLE
pwsh tools/deploy/azure/deploy.ps1 -ResourceGroup omega-rg -Location eastus -SshSourceIp 198.51.100.7 -AdminKey ~/.ssh/id_ed25519.pub
(prints the commands; add -Execute to run them)
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string]$ResourceGroup,
    [Parameter(Mandatory)] [string]$Location,
    # The operator's own public address (A.B.C.D or A.B.C.D/NN): the only source allowed to SSH.
    [Parameter(Mandatory)] [string]$SshSourceIp,
    # An SSH public key file (*.pub) or the key text itself.
    [Parameter(Mandatory)] [string]$AdminKey,
    # Matching local PRIVATE key used by SSH/SCP; never uploaded or embedded in deployment files.
    [string]$SshIdentityFile = '',
    [string]$Name = 'omega',
    [string]$VmName = '',
    [string]$VmSize = 'Standard_B2ls_v2',
    [string]$AdminUser = 'omegaadmin',
    # Who may reach the game ports: Internet, or the players' address / CIDR (recommended when you know it).
    [string]$GameSourcePrefix = 'Internet',
    # Optional: an address for the DNS responder's DNAS-name answers (dns_dnas_ip). Default: unset (the DNAS-off codes skip DNAS).
    [string]$DnasIp = '',
    # Kept for compatibility; DNAS is off by default (TCP 443 opens only with -WithDnas).
    [switch]$NoDnas,
    # Optional prepared DNASrep companion on this VM. Bundle prepared with tools/deploy/dnas/prepare.py.
    [switch]$WithDnas,
    [string]$DnasBundle = '',
    # HTTPS reverse proxy on 8443; backend stays loopback. Only ONE operator IPv4 is accepted.
    [switch]$WithWebAdmin,
    [string]$WebAdminSourceIp = '',
    # Optional: a repository holding the server's sources (src/port/online, src/port/app/omega_server_*.cpp,
    # tools/deploy). Without it the source tarball below is copied to the VM.
    [string]$SourceRepo = '',
    [string]$SourceRef = 'main',
    # Optional: an existing public IP's address (you ran step 2 yourself); lets print mode render everything.
    [string]$PublicIp = '',
    # Where the rendered cloud-init, the parameters file and the source tarball go.
    [string]$WorkDir = '',
    [switch]$Execute
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3

$here = $PSScriptRoot
$repo = (Resolve-Path (Join-Path $here '..\..\..')).Path
if (-not $WorkDir) { $WorkDir = Join-Path $repo "local\deploy\azure-$Name" }
$WorkDir = [IO.Path]::GetFullPath($WorkDir)
[void][IO.Directory]::CreateDirectory($WorkDir)

# --- checks ---
$cidr = '^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})(/(\d{1,2}))?$'
function Test-Cidr([string]$v) {
    if ($v -notmatch $cidr) { return $false }
    foreach ($i in 1..4) { if ([int]$Matches[$i] -gt 255) { return $false } }
    return -not $Matches[6] -or [int]$Matches[6] -le 32
}
if (-not (Test-Cidr $SshSourceIp) -or $SshSourceIp -match '^0\.0\.0\.0' -or $SshSourceIp -match '/([0-7])$') {
    throw "-SshSourceIp must be your own address (A.B.C.D or a narrow A.B.C.D/NN), not '$SshSourceIp'"
}
if ($GameSourcePrefix -ne 'Internet' -and -not (Test-Cidr $GameSourcePrefix)) {
    throw "-GameSourcePrefix must be Internet or A.B.C.D[/NN], not '$GameSourcePrefix'"
}
if ($WithDnas -and ($NoDnas -or $DnasIp)) { throw '-WithDnas cannot be combined with -NoDnas or external -DnasIp' }
if ($WithDnas) {
    if (-not $DnasBundle) { throw '-WithDnas requires -DnasBundle pointing to a prepared local DNAS folder' }
    $DnasBundle = (Resolve-Path -LiteralPath $DnasBundle).Path
    foreach ($file in @('manifest.json', 'compose.yaml', 'context/Dockerfile', 'certs/cert-us.pem')) {
        if (-not (Test-Path -LiteralPath (Join-Path $DnasBundle $file) -PathType Leaf)) { throw "Incomplete DNAS bundle: $file" }
    }
    $dnasManifest = Get-Content -LiteralPath (Join-Path $DnasBundle 'manifest.json') -Raw | ConvertFrom-Json
    if ($dnasManifest.revision -ne 'aa05e10c07d1c241e8324a0e563952bace0fe608' -or
        $dnasManifest.region -ne 'us' -or $dnasManifest.force_success -ne 'off') {
        throw 'DNAS bundle is not the expected pinned US captured-response setup'
    }
}
if ($WithWebAdmin) {
    if (-not $WebAdminSourceIp) { $WebAdminSourceIp = $SshSourceIp }
    if (-not (Test-Cidr $WebAdminSourceIp) -or $WebAdminSourceIp -match '/(?!32$)' -or
        $WebAdminSourceIp -match '^(0\.|127\.|255\.)') {
        throw '-WebAdminSourceIp must be ONE public IPv4 address, optionally /32 (never a broad CIDR)'
    }
    if ($WebAdminSourceIp -notmatch '/') { $WebAdminSourceIp += '/32' }
}
if ($DnasIp -and $DnasIp -notmatch '^\d{1,3}(\.\d{1,3}){3}$') { throw "-DnasIp must be A.B.C.D" }
if ($PublicIp -and $PublicIp -notmatch '^\d{1,3}(\.\d{1,3}){3}$') { throw "-PublicIp must be A.B.C.D" }
if ($Name -notmatch '^[a-z][a-z0-9-]{1,20}$') { throw "-Name: lower-case letters, digits and hyphens (2-21)" }
if (-not $VmName) { $VmName = "$Name-vm" }
if ($VmName -notmatch '^[a-z][a-z0-9-]{1,62}$') { throw '-VmName: lower-case letters, digits and hyphens (2-63)' }
$keyText = if (Test-Path -LiteralPath $AdminKey) { (Get-Content -LiteralPath $AdminKey -Raw).Trim() } else { $AdminKey.Trim() }
if ($keyText -notmatch '^(ssh-ed25519|ssh-rsa|ecdsa-sha2-nistp\d+) [A-Za-z0-9+/=]+') {
    throw '-AdminKey must be an SSH PUBLIC key (a *.pub file or its text); never pass a private key'
}
if ($SshIdentityFile) {
    $SshIdentityFile = (Resolve-Path -LiteralPath $SshIdentityFile).Path
    if (-not (Test-Path -LiteralPath $SshIdentityFile -PathType Leaf)) { throw '-SshIdentityFile must be a local key file' }
}

$ipName = "$Name-ip"
$deployName = "$Name-server"
$privateIp = '10.42.0.10'
$paramsFile = Join-Path $WorkDir "$Name.parameters.json"
$cloudInitFile = Join-Path $WorkDir "$Name.cloud-init.yaml"
$tarball = Join-Path $WorkDir 'omega_server_src.tar.gz'
$bicep = Join-Path $here 'main.bicep'

function Show([string]$text) { Write-Host $text }
function Step([string]$title, [string[]]$command) {
    Show ""
    Show "# $title"
    Show ("az " + ($command -join ' '))
    if ($Execute) {
        $out = & az @command
        if ($LASTEXITCODE -ne 0) { throw "az $($command[0]) $($command[1]) failed ($LASTEXITCODE)" }
        return $out
    }
}

Show "omega_server Azure deployment (134az1) - $(if ($Execute) { 'EXECUTING' } else { 'print only; add -Execute to run' })"
Show "  resource group $ResourceGroup in $Location, VM $VmName ($VmSize, Ubuntu 24.04 LTS), SSH from $SshSourceIp only"
Show "  game ports from $GameSourcePrefix : UDP 53, TCP 10075, UDP 10075, TCP 10080"
if ($WithDnas) { Show '  DNAS companion: TCP 443 (real PS2 validation still required)' }
if ($WithWebAdmin) { Show "  web admin: HTTPS 8443 ONLY from $WebAdminSourceIp; login required" }
Show "  work folder $WorkDir"
Show '  isolation: NEW resource group, dedicated VNet/subnet, new NIC and static public IP; no peering/VPN/existing VNet'

# This helper creates a new isolated deployment; never repurpose an existing tenant resource group.
if ($Execute) {
    $exists = & az group exists --name $ResourceGroup --output tsv
    if ($LASTEXITCODE -ne 0) { throw 'Could not check resource group availability; no resources created' }
    if ("$exists".Trim() -ne 'false') {
        throw "Resource group '$ResourceGroup' already exists. Choose a fresh name for this isolated deployment."
    }
}

# 1. resource group
[void](Step '1. resource group (teardown.ps1 deletes only groups with this tag)' @('group', 'create', '--name', $ResourceGroup,
        '--location', $Location, '--tags', 'purpose=omega_server', '--output', 'none'))

# 2. static public IP
[void](Step '2. static Standard public IPv4' @('network', 'public-ip', 'create', '--resource-group', $ResourceGroup,
        '--name', $ipName, '--location', $Location, '--sku', 'Standard', '--allocation-method', 'Static', '--version', 'IPv4',
        '--output', 'none'))
$ip = Step '   its address' @('network', 'public-ip', 'show', '--resource-group', $ResourceGroup, '--name', $ipName,
    '--query', 'ipAddress', '--output', 'tsv')
if ($Execute) { $PublicIp = "$ip".Trim() }
$ipText = if ($PublicIp) { $PublicIp } else { '__PUBLIC_IP__' }
if ($PublicIp) { Show "   public IP: $PublicIp" }

# 3. cloud-init and the parameters
$dnas = if ($WithDnas) { $ipText } elseif ($NoDnas) { '' } elseif ($DnasIp) { $DnasIp } else { '' }
$script = [IO.File]::ReadAllText((Join-Path $here 'omega-server-install.sh')).Replace("`r`n", "`n")
$cloud = [IO.File]::ReadAllText((Join-Path $here 'cloud-init.yaml')).Replace("`r`n", "`n")
$cloud = $cloud.Replace('__INSTALL_SCRIPT_B64__', [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($script)))
$cloud = $cloud.Replace('__PUBLIC_IP__', $ipText).Replace('__PRIVATE_IP__', $privateIp).Replace('__DNAS_IP__', $dnas)
$cloud = $cloud.Replace('__SOURCE_REPO__', $SourceRepo).Replace('__SOURCE_REF__', $SourceRef)
[IO.File]::WriteAllText($cloudInitFile, $cloud, (New-Object Text.UTF8Encoding($false)))
$params = [ordered]@{
    '$schema'        = 'https://schema.management.azure.com/schemas/2019-04-01/deploymentParameters.json#'
    contentVersion   = '1.0.0.0'
    parameters       = [ordered]@{
        name             = @{ value = $Name }
        vmName           = @{ value = $VmName }
        location         = @{ value = $Location }
        vmSize           = @{ value = $VmSize }
        adminUsername    = @{ value = $AdminUser }
        adminPublicKey   = @{ value = $keyText }
        sshSourceIp      = @{ value = $SshSourceIp }
        gameSourcePrefix = @{ value = $GameSourcePrefix }
        openDnas         = @{ value = [bool]$WithDnas }
        openWebAdmin     = @{ value = [bool]$WithWebAdmin }
        webAdminSourceIp = @{ value = $(if ($WithWebAdmin) { $WebAdminSourceIp } else { '127.0.0.1/32' }) }
        publicIpName     = @{ value = $ipName }
        privateIp        = @{ value = $privateIp }
        cloudInit        = @{ value = $cloud }
    }
}
[IO.File]::WriteAllText($paramsFile, ($params | ConvertTo-Json -Depth 5), (New-Object Text.UTF8Encoding($false)))
Show ""
Show "# 3. rendered cloud-init: $cloudInitFile"
Show "#    parameters file:    $paramsFile$(if (-not $PublicIp) { '  (re-run with -PublicIp A.B.C.D after step 2 to fill in __PUBLIC_IP__)' })"
if ($Execute -and -not $PublicIp) { throw 'no public IP address came back from step 2' }

# 4. the VM
[void](Step '4. VNet, NSG, NIC and the VM (main.bicep)' @('deployment', 'group', 'create', '--resource-group', $ResourceGroup,
        '--name', $deployName, '--template-file', $bicep, '--parameters', "@$paramsFile", '--output', 'none'))

# 5. the server's sources
$target = "$AdminUser@$ipText"
$sshOpts = @('-o', 'StrictHostKeyChecking=accept-new')
if ($SshIdentityFile) { $sshOpts += @('-i', $SshIdentityFile) }
Show ""
if ($SourceRepo) {
    Show "# 5. the VM builds omega_server from $SourceRepo ($SourceRef) during cloud-init; watch it with:"
    Show "ssh $target 'cloud-init status --wait; sudo journalctl -u omega_server --no-pager -n 30'"
} else {
    $paths = @('src/port/online', 'src/port/app/omega_server_main.cpp', 'src/port/app/omega_server_load.cpp', 'tools/deploy')
    Show '# 5. only the server''s sources (no game data) as a tarball, copied to the VM and built there'
    Show "git -C `"$repo`" archive --format=tar.gz -o `"$tarball`" HEAD $($paths -join ' ')"
    Show "ssh $($sshOpts -join ' ') $target cloud-init status --wait"
    Show "scp $($sshOpts -join ' ') `"$tarball`" ${target}:/tmp/omega_server_src.tar.gz"
    Show "ssh $target sudo omega-server-install --tarball /tmp/omega_server_src.tar.gz"
    if ($Execute) {
        & git -C $repo archive --format=tar.gz -o $tarball HEAD @paths
        if ($LASTEXITCODE -ne 0) { throw 'git archive failed' }
        $deadline = (Get-Date).AddMinutes(15)
        do {
            & ssh @sshOpts -o ConnectTimeout=10 $target 'cloud-init status --wait' 2>$null
            if ($LASTEXITCODE -eq 0 -or $LASTEXITCODE -eq 2) { break }  # 2: cloud-init done with a recoverable warning
            Start-Sleep -Seconds 10
        } while ((Get-Date) -lt $deadline)
        & scp @sshOpts $tarball "${target}:/tmp/omega_server_src.tar.gz"
        if ($LASTEXITCODE -ne 0) { throw 'scp failed' }
        & ssh @sshOpts $target 'sudo omega-server-install --tarball /tmp/omega_server_src.tar.gz'
        if ($LASTEXITCODE -ne 0) { throw 'the build / install on the VM failed' }
    }
}

if ($WithDnas -or $WithWebAdmin) {
    # Also wait in -SourceRepo mode before touching cloud-init's package manager or source install.
    Show "ssh $target cloud-init status --wait"
    if ($Execute) {
        & ssh @sshOpts $target 'cloud-init status --wait'
        if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 2) { throw 'cloud-init did not complete' }
    }
}
if ($WithDnas) {
    $dnasTar = Join-Path $WorkDir 'omega_dnas.tar.gz'
    $dnasInstaller = Join-Path $here '../dnas/install-azure.sh'
    Show '# DNASrep companion: separate container; does not restart omega_server'
    Show "tar -czf `"$dnasTar`" -C `"$DnasBundle`" compose.yaml context certs manifest.json"
    Show "scp `"$dnasTar`" `"$dnasInstaller`" ${target}:/tmp/"
    Show "ssh $target sudo sh /tmp/install-azure.sh /tmp/omega_dnas.tar.gz $privateIp"
    if ($Execute) {
        & tar -czf $dnasTar -C $DnasBundle compose.yaml context certs manifest.json
        if ($LASTEXITCODE -ne 0) { throw 'DNAS archive failed' }
        & scp @sshOpts $dnasTar $dnasInstaller "${target}:/tmp/"
        if ($LASTEXITCODE -ne 0) { throw 'DNAS upload failed' }
        & ssh @sshOpts $target "sudo sh /tmp/install-azure.sh /tmp/omega_dnas.tar.gz $privateIp"
        if ($LASTEXITCODE -ne 0) { throw 'DNAS companion install failed; inspect the VM log before retrying' }
    }
}
if ($WithWebAdmin) {
    $webInstaller = Join-Path $here 'install-web-admin.sh'
    Show "scp `"$webInstaller`" ${target}:/tmp/"
    Show "ssh $target sudo sh /tmp/install-web-admin.sh $ipText $WebAdminSourceIp"
    if ($Execute) {
        & scp @sshOpts $webInstaller "${target}:/tmp/"
        if ($LASTEXITCODE -ne 0) { throw 'Web admin installer upload failed' }
        & ssh @sshOpts $target "sudo sh /tmp/install-web-admin.sh $ipText $WebAdminSourceIp"
        if ($LASTEXITCODE -ne 0) { throw 'Web admin proxy install failed' }
    }
    Show "#   web admin: https://${ipText}:8443/ (restricted to $WebAdminSourceIp; verify TLS certificate over SSH)"
}

Show ""
Show "# Then"
Show "#   the log:        ssh $target sudo journalctl -u omega_server -f"
Show "#   health check:   ssh $target 'sudo sh -c ""/opt/omega_server/omega_server admin ${privateIp}:10080 --token `$(sed -n s/^admin_token=//p /var/lib/omega_server/omega_server.cfg) status""'"
Show "#   the PS2:        network configuration, DNS manual, Primary DNS = $ipText (ONLINE_DEPLOY.md 10.1 d)"
Show "#   tear down:      pwsh `"$here\teardown.ps1`" -ResourceGroup $ResourceGroup   (add -Execute)"
