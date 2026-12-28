# Omarchy 4.6.x on Windows

## Start here

Test on a Windows x64 host and a Windows ARM64 host with Hyper-V enabled. The Windows build VM on the Mac reports no virtualization extensions or second-level address translation. Building a VHDX there verifies disk construction only.

Use the full development package for the host architecture. Run the packaged AppSandbox executable with its resources, drivers and matching iso-patch.exe together. Keep the normal test signing and versioning workflow.

The released AppSandbox v0.1.19 source archive predates Omarchy. For development use the standard Ubuntu source cache. Run the following from this checkout in PowerShell with $package set to the extracted package directory. Preserve any existing development archive first.

```powershell
$tag = (Select-String -Path src/core/linux_deps.h -Pattern '^#define ASB_LINUX_CLIENT_TAG_A "([^"]+)"').Matches[0].Groups[1].Value
$archive = Join-Path $package "appsandbox-$tag.tar.gz"
if (Test-Path $archive) { throw "Move the existing development archive aside first" }
git archive --format=tar.gz "--prefix=appsandbox-$($tag.TrimStart('v'))/" "--output=$archive" HEAD
```

For release, use the normal AppSandbox tag and client pin, then test with an empty cache. Keep the existing Mesa and dxgkrnl pins. Both kernel modules and all five guest daemons compile in the VM. The asb_drm kernel compatibility change is in this repository.

## Verified on this branch

- macOS ARM64 Release build and local signature verification. Fresh Omarchy 4.6.3 and Ubuntu 26.04.1 installs reached their desktops, built both DKMS modules, and returned screenshots in software mode and with Metal. Both reported HDR on and off. Omarchy reconnected with shared GPU textures.
- Windows ARM64 and x64 development packages built with test certificates. Each packaged worker selected the architecture-specific 4.6.3 ISO and built a 40 GB VHDX. Both rejected an Omarchy source archive missing session-socket.h. The ARM64 worker handled a changed omarchy.db and verified the kernel against the ISO.
- The ARM64 and x64 workers both ran inside Windows ARM64 on a Mac. Native Windows host VM boot, the NAT transaction and physical GPU and USB devices remain unverified. The extra.db drift and x64 archive fallback paths still need a real upstream change to exercise.

## Run on both architectures

1. Create a fresh Omarchy VM in the GUI with NAT, SSH and key deployment enabled. Leave the image path empty. Expect a stable 4.6.x ISO matching the host. Repeat through the API with a local ISO. Reject 4.7.x, prereleases and wrong-architecture images. Linux templates remain unsupported. Check that git, http, alpm and greeter are rejected before disk creation.
2. Confirm HCS starts the VM, first boot installs the guest components, the VM reboots and the desktop opens. On ARM64 verify the installer loads hv_vmbus, scsi_transport_fc and hv_storvsc and that the regenerated initramfs can boot without the temporary modules. Check a second cold start.
3. Check the host log for the NAT configuration reply. The host records install completion before configuring NAT. Require an ok reply and check IPv4, gateway and DNS inside the guest. SSH uses the host proxy and can succeed even if NAT is broken. Repeat after reconnect, shutdown and network-mode changes. Check External and Internal modes separately.
4. Test software and GPU modes where available. Confirm the actual renderer and display transport after resize, 4K playback, HDR on and off where supported, and reconnect. Verify cursor position, Unicode input, clipboard, file transfer, audio, microphone, gamepad, USB storage attach and safe eject, and disk growth. Repeat the shared paths on Ubuntu 26.04 LTS and start an older Linux VM.
5. Record host CPU, GPU and driver versions, ISO filename, first boot result, NAT reply, display transport and the first failing command or log line. Run these commands inside Omarchy. Ubuntu uses Netplan and GNOME instead of the Hyprland session service.

```sh
uname -r
dkms status
systemctl is-active appsandbox-{agent,input,audio,display}
systemctl --user is-active appsandbox-session
journalctl -u appsandbox-firstboot -u appsandbox-agent -u appsandbox-display --no-pager
nmcli -f GENERAL.DEVICE,IP4.ADDRESS,IP4.GATEWAY,IP4.DNS device show
ip -4 route
getent hosts github.com
ls -l /dev/dri /dev/dxg
```

## Where to investigate

- Windows disk creation uses src/backend_win/asb_core.c and tools/iso-patch/ubuntu_vhdx.c. Keep media selection, package resolution and root staging in tools/iso-patch/omarchy_media.c for both hosts.
- The shared set_ip handler is in tools/linux/agent/appsandbox-agent.c. Ubuntu retains Netplan. Omarchy uses a temporary NetworkManager profile. Check the reply in src/backend_win/vm_agent.c before investigating DNS or driver shares.
- Windows x64 stages the amd64 Linux Mesa archive. Windows ARM64 inherits Ubuntu's omission of that archive in tools/iso-patch/prefetch_repo.c. Confirm actual acceleration on hardware before changing the dependency set.
- If a mirror advances, the ISO's Pacman database still determines the required package files and hashes. A missing or replaced payload can still block installation. Capture the ISO buildinfo, repository, exact filename and HTTP result. Never substitute a different kernel or disable hash checks.
- The existing VM upgrade archives target Windows and macOS guests. They do not upgrade installed Linux agents, Mesa or Hyprland integration. Linux in-place upgrades remain separate work.
