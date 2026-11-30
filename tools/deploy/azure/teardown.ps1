<#
.SYNOPSIS
Deletes the omega_server Azure deployment made by deploy.ps1 (134az1; research/ONLINE_DEPLOY.md "Cloud VM (Azure)").

.DESCRIPTION
PORT-ONLY. Prints the commands; runs them only with -Execute. The whole resource group goes (VM, disk, NIC, NSG, VNet
and the static public IP, which stops costing money only once deleted), so deploy.ps1 always makes a group of its own.
With -Execute the group must carry deploy.ps1's tag purpose=omega_server, or nothing is deleted. Save the accounts
and statistics first if you want them (the scp line below). Never logs in or out of az.

.EXAMPLE
pwsh tools/deploy/azure/teardown.ps1 -ResourceGroup omega-rg            (prints)
pwsh tools/deploy/azure/teardown.ps1 -ResourceGroup omega-rg -Execute   (deletes)
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string]$ResourceGroup,
    [string]$AdminUser = 'omegaadmin',
    [string]$PublicIp = '',
    [switch]$Execute
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3

$target = "$AdminUser@$(if ($PublicIp) { $PublicIp } else { '<the VM''s public IP>' })"
Write-Host "omega_server Azure teardown (134az1) - $(if ($Execute) { 'EXECUTING' } else { 'print only; add -Execute to run' })"
Write-Host ""
Write-Host "# optional: keep the accounts, statistics, contacts and log"
Write-Host "ssh $target 'sudo systemctl stop omega_server && sudo tar -czf /tmp/omega_data.tgz -C /var/lib omega_server'"
Write-Host "scp ${target}:/tmp/omega_data.tgz ."
Write-Host ""
Write-Host "# 1. check that the group is deploy.ps1's"
Write-Host "az group show --name $ResourceGroup --query tags.purpose --output tsv     (must print omega_server)"
Write-Host "# 2. delete it and everything in it"
Write-Host "az group delete --name $ResourceGroup --yes --no-wait"
if (-not $Execute) { return }

$purpose = & az group show --name $ResourceGroup --query tags.purpose --output tsv
if ($LASTEXITCODE -ne 0) { throw "resource group $ResourceGroup not found (or az is not logged in)" }
if ("$purpose".Trim() -ne 'omega_server') {
    throw "resource group $ResourceGroup is not tagged purpose=omega_server (tag: '$purpose'); refusing to delete it"
}
& az group delete --name $ResourceGroup --yes --no-wait
if ($LASTEXITCODE -ne 0) { throw "az group delete failed ($LASTEXITCODE)" }
Write-Host "deleting $ResourceGroup (runs in Azure for a few minutes; 'az group show --name $ResourceGroup' fails once it is gone)"
