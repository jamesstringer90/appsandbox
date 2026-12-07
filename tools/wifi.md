# External networking over Wi-Fi on Windows

External networking exposes the guest to the LAN. Use a trusted network
with DHCP and check the guest firewall. Client isolation on the access
point can prevent other devices from reaching the guest.

For internet access alone, select **NAT**. For a separate LAN address,
select **External** and an existing external switch or the Wi-Fi adapter.
Normal startup, NAT and working direct connections do not trigger optional
feature installation.

The recovery dialog and embedded PowerShell helper ship only in the Windows
desktop build. The macOS host keeps its existing networking behavior. Only
the Windows backend requests DHCP migration in a Linux guest.

## If Windows rejects direct Wi-Fi binding

When HCN returns `0x80070057` while creating a network on Wi-Fi, the Windows
desktop app offers recovery. An existing VM stays stopped and retains its
selection. The headless API never installs features.

1. Choose **Use NAT** to save shared internet access and optionally start
   the VM immediately. Cancel leaves External selected. For a separate LAN
   address, choose an existing switch if possible. The VM editor lists all available
   HCN Transparent switches. This path needs no additional components.
2. On supported editions, **Check shared switch options** checks Windows
   locally. Windows Home can still use NAT and compatible existing switches.
3. Review the missing components before approving installation. Windows
   may download Hyper-V Platform, the Hyper-V PowerShell module and their
   dependencies. The app does not install Hyper-V Manager or restart Windows.
   If a restart is needed, reopen the desktop app afterwards to continue.
4. Creating a persistent switch requires separate confirmation. **Do this
   locally with backup connectivity available.** Sharing the adapter with
   Windows can interrupt Wi-Fi. Cancel if this is your only remote connection.
5. The app waits up to 30 seconds for HCN to expose the new switch. Check
   connectivity on the host before choosing **Keep connection**. If HCN
   cannot see the switch, you choose Undo, or the 60-second countdown expires,
   the local helper attempts to remove only the switch it created.
6. For a stopped, editable VM the app saves the switch and offers to start
   the VM. If initial VM creation failed, repeat creation with the new switch.

Rollback requires the local helper to remain running. A Windows or driver
failure can require manual recovery. Enabled features remain installed.
To remove a retained switch, stop dependent VMs, verify its exact name and
ID with `Get-VMSwitch` and remove that switch in an elevated PowerShell
session. Removing a switch can also interrupt connectivity.

After a successful start, verify the guest address with `ip -4 -br addr`,
`ip route` and the router's DHCP leases. A running VM alone does not confirm
that the router issued a lease.

## Ubuntu previously used NAT

The updated Linux agent converts the generated static NAT profile to DHCP.
It leaves customized profiles alone and reports the observed Ethernet IPv4
address in the host log. Updating the Windows executable does
not update existing guests. New installations also depend on the pinned
Linux source archive containing the updated agent.

For an older agent, copy [restore-dhcp.sh](linux/agent/restore-dhcp.sh)
into Ubuntu and run `sudo sh restore-dhcp.sh` after switching to External.
Repeat after returning from NAT. Exit 3 means no matching generated profile
was found. Inspect `sudo netplan get` if the guest still lacks a lease.
The script backs up the matching profile as `99-appsandbox.yaml.nat-backup`.
