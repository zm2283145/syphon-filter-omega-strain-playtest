// omega_server on one small Azure Linux VM for real PS2s (134az1; research/ONLINE_DEPLOY.md "Cloud VM (Azure)").
// PORT-ONLY deployment kit. deploy.ps1 creates the static public IP first (so cloud-init can carry its address),
// then deploys this template into the same resource group with a parameters file:
//   az deployment group create -g RG -n omega-server -f main.bicep -p @omega.parameters.json
// The NSG opens exactly the listeners an original PS2 needs from omega_server (checked against omega_server_main.cpp):
//   UDP 53    the DNS responder (dns_port; the PS2's manual DNS)      TCP 10075  the original client (original_port, SCE-RT)
//   UDP 10075 the NAT service (nat_port 0 = original_port over UDP)  TCP 10080  the port clients' framing (port) and admin
//   TCP 22 from sshSourceIp only. TCP 443 stays shut unless openDnas=true (the port ships no DNAS server).
// Nothing else: the DNS responder has no TCP listener, the relay (relay_port) is off by default and PS2 sessions are
// never offered it, and the in-level game traffic (UDP 3658) is peer to peer between the players, not via the VM.

@description('Base name for every resource (letters, digits and hyphens).')
param name string = 'omega'

@description('Exact VM and computer name; defaults to the resource prefix plus -vm.')
param vmName string = '${name}-vm'

@description('Region; defaults to the resource group\'s.')
param location string = resourceGroup().location

@description('VM size. Standard_B1s (1 vCPU, 1 GiB) runs the server; Standard_B1ms / B2s build faster.')
param vmSize string = 'Standard_B2ls_v2'

@description('The VM\'s admin user (SSH key only, no password).')
param adminUsername string = 'omegaadmin'

@description('The operator\'s SSH public key (the text of an id_ed25519.pub / id_rsa.pub).')
param adminPublicKey string

@description('The operator\'s own address for SSH: A.B.C.D or A.B.C.D/NN. Never Internet / *.')
param sshSourceIp string

@description('Who may reach the game ports: Internet (any PS2), or a players\' address / CIDR.')
param gameSourcePrefix string = 'Internet'

@description('Open TCP 443 (off: the port ships no DNAS server; the tested path is the DNAS-off codes, ONLINE_DEPLOY.md 13.3).')
param openDnas bool = false

@description('Expose the HTTPS web-admin proxy on 8443, only to webAdminSourceIp. Backend stays loopback.')
param openWebAdmin bool = false

@description('One operator public IPv4 /32 allowed to the HTTPS web admin. Never Internet or a broad CIDR.')
param webAdminSourceIp string = '127.0.0.1/32'

@description('The static Standard public IP deploy.ps1 created in this resource group.')
param publicIpName string

@description('The NIC\'s fixed private address (omega_server binds it).')
param privateIp string = '10.42.0.10'

@description('The rendered cloud-init (cloud-init.yaml after deploy.ps1 filled it in).')
param cloudInit string

@description('OS disk type: Standard_LRS (cheapest) or StandardSSD_LRS.')
param osDiskType string = 'StandardSSD_LRS'

var gamePorts = concat([
  { name: 'dns-udp-53', protocol: 'Udp', port: '53' }
  { name: 'original-rt-tcp-10075', protocol: 'Tcp', port: '10075' }
  { name: 'nat-service-udp-10075', protocol: 'Udp', port: '10075' }
  { name: 'port-framing-tcp-10080', protocol: 'Tcp', port: '10080' }
], openDnas ? [
  { name: 'dnas-tcp-443', protocol: 'Tcp', port: '443' }
] : [])

var sshRule = {
  name: 'ssh-operator-only'
  properties: {
    priority: 100
    direction: 'Inbound'
    access: 'Allow'
    protocol: 'Tcp'
    sourceAddressPrefix: sshSourceIp
    sourcePortRange: '*'
    destinationAddressPrefix: privateIp
    destinationPortRange: '22'
  }
}

var gameRules = [for (p, i) in gamePorts: {
  name: p.name
  properties: {
    priority: 110 + i * 10
    direction: 'Inbound'
    access: 'Allow'
    protocol: p.protocol
    sourceAddressPrefix: gameSourcePrefix
    sourcePortRange: '*'
    destinationAddressPrefix: privateIp
    destinationPortRange: p.port
  }
}]

var webAdminRules = openWebAdmin ? [{
  name: 'web-admin-https-operator-only'
  properties: {
    priority: 105
    direction: 'Inbound'
    access: 'Allow'
    protocol: 'Tcp'
    sourceAddressPrefix: webAdminSourceIp
    sourcePortRange: '*'
    destinationAddressPrefix: privateIp
    destinationPortRange: '8443'
  }
}, {
  name: 'web-admin-https-deny-others'
  properties: {
    priority: 106
    direction: 'Inbound'
    access: 'Deny'
    protocol: 'Tcp'
    sourceAddressPrefix: '*'
    sourcePortRange: '*'
    destinationAddressPrefix: privateIp
    destinationPortRange: '8443'
  }
}] : []

resource publicIp 'Microsoft.Network/publicIPAddresses@2023-09-01' existing = {
  name: publicIpName
}

resource nsg 'Microsoft.Network/networkSecurityGroups@2023-09-01' = {
  name: '${name}-nsg'
  location: location
  properties: {
    // Azure's default rules after these deny every other inbound connection.
    securityRules: concat([sshRule], gameRules, webAdminRules)
  }
}

resource vnet 'Microsoft.Network/virtualNetworks@2023-09-01' = {
  name: '${name}-vnet'
  location: location
  properties: {
    addressSpace: {
      addressPrefixes: ['10.42.0.0/24']
    }
    subnets: [
      {
        name: 'default'
        properties: {
          addressPrefix: '10.42.0.0/24'
          networkSecurityGroup: { id: nsg.id }
        }
      }
    ]
  }
}

resource nic 'Microsoft.Network/networkInterfaces@2023-09-01' = {
  name: '${name}-nic'
  location: location
  properties: {
    networkSecurityGroup: { id: nsg.id }
    ipConfigurations: [
      {
        name: 'ipconfig1'
        properties: {
          privateIPAllocationMethod: 'Static'
          privateIPAddress: privateIp
          subnet: { id: vnet.properties.subnets[0].id }
          publicIPAddress: { id: publicIp.id }
        }
      }
    ]
  }
}

resource vm 'Microsoft.Compute/virtualMachines@2023-09-01' = {
  name: vmName
  location: location
  properties: {
    hardwareProfile: { vmSize: vmSize }
    osProfile: {
      computerName: vmName
      adminUsername: adminUsername
      customData: base64(cloudInit)
      linuxConfiguration: {
        disablePasswordAuthentication: true
        ssh: {
          publicKeys: [
            {
              path: '/home/${adminUsername}/.ssh/authorized_keys'
              keyData: adminPublicKey
            }
          ]
        }
      }
    }
    storageProfile: {
      imageReference: {
        publisher: 'Canonical'
        offer: 'ubuntu-24_04-lts'
        sku: 'server'
        version: 'latest'
      }
      osDisk: {
        createOption: 'FromImage'
        diskSizeGB: 64
        managedDisk: { storageAccountType: osDiskType }
        deleteOption: 'Delete'
      }
    }
    networkProfile: {
      networkInterfaces: [
        {
          id: nic.id
          properties: { deleteOption: 'Delete' }
        }
      ]
    }
  }
}

output publicIpAddress string = publicIp.properties.ipAddress
output sshCommand string = 'ssh ${adminUsername}@${publicIp.properties.ipAddress}'
