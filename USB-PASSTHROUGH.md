# USB passthrough on the usb-passthrough branches

**Windows handoff · 27 December 2026**

Use `usb-passthrough` in [App Sandbox](https://github.com/jamesstringer90/appsandbox/tree/usb-passthrough). Compare with `origin/main` for release behavior and with `940fe86` for the changes since Windows testing. The release baseline at this handoff is `4e9a556`. Record the exact SHA used for each test. Keep the existing version from `Directory.Build.props`.

| App Sandbox commit | Scope for Windows review |
| --- | --- |
| `9fad735` | Mac runtime, notices and [QEMU pin](vendor/qemu-ivshmem/source-version.json). Windows uses HCS and needs no QEMU rebuild. |
| `e1cf668` | Shared port selection, transfer checks, Xbox GIP reset, arrival timing, USB ID validation, menu states and eject warnings. Review the WinUSB and HDV call sites against `940fe86`. |
| `998288d` | Shared shutdown messages in the native UI and WebView. App quit includes all VMs and downloads. A single VM shutdown checks only its own transfers and USB storage. |

## Windows verification in order

1. **Build both architectures.** Use the normal Release x64 and ARM64 development packaging workflow. Verify staged agents, helpers, graphics components, drivers and the nested VM upgrade archive against [make-release.ps1](tools/sign/make-release.ps1). Record builds separately from hardware runs. Keep the existing signing and staging checks.
2. **Check provisioning.** Run fresh Windows and Ubuntu guests and a Windows template deployment on matching hosts. Inspect first-boot logs, driver status, agent capability, display, input, SSH and file transfers. Repeat with an older guest before and after a supported upgrade. Verify the source cache and guest payload below before attributing missing storage support to the host.
3. **Exercise the product.** Use one dev launcher instance. Compare viewer, Swarm Manager, HTTP and MCP against the same running VMs. Check the 12-port inventory, stale and malformed IDs, cross-VM ownership, multiple connections and a forced disconnect without an ID. A malformed ID must return HTTP 400, a stale ID 404. Reopen the menu after hotplug.
4. **Use approved test media.** Check automatic host volume release, guest read/write hashes, busy eject, safe retry, host remount and original INF restoration. Verify the USB menu while ejecting and returning. Check Cancel and confirmation for VM shutdown and app quit during transfers and downloads. Only format disposable media specifically approved for that test. Leave security keys and unrelated disks alone.
5. **Exercise concurrent loads.** Run Windows and Ubuntu together. Mix USB changes with file transfers, display, input, SSH and API requests. Compare with USB detached. Check reset, controller readiness and host driver restoration after guest shutdown and restart. Review the unresolved findings below. Record failures and exact hardware, including any Windows ARM64 coverage gaps.

The historical Windows results below predate these changes. The earlier invalid GPU mode test expected `gpuMode` and received `Invalid GPU mode.` Keep unrelated issues separate.

## Build on Apple silicon

1. Use macOS 27 or later and a matching SDK. Keep a clean checkout of each branch. If you change QEMU, commit it in the fork, make that commit available to the build and update the exact App Sandbox pin. The build script manages its own source checkout under `vendor/qemu-ivshmem/qemu-build`.
2. The checked-in runtime is staged. When rebuilding the fork, run the normal dependency build and staging steps. The scripts check the source and dependency versions and stage the system emulator, `vmnet-io`, dylibs, firmware and version record. Keep libusb disabled. The bridge uses Apple's IOUSBHost and the existing QEMU character device transport.
3. Use the normal full Xcode build with local development signing. Check the embedded executable too. Xcode's [embed phase](vendor/qemu-ivshmem/embed-into-bundle.sh) reads `dist`. It never builds the fork.

```sh
bash vendor/qemu-ivshmem/build-qemu.sh
bash vendor/qemu-ivshmem/stage.sh
xcodebuild -project AppSandbox.xcodeproj -scheme AppSandbox -configuration Debug clean build
```

Check the built app's `Contents/Resources/qemu/VERSIONS.txt` against the pin. The bundled `bin/qemu-system-aarch64 -device usb-ip,help` must print `usb-ip options:`. [qemu_vm.m](src/backend_mac/qemu_vm.m) probes this on launch. With the older runtime the VM should still boot, the USB status should report `supported=false` and `capacity=0`, and no passthrough ports should be offered. Verify both paths in the actual app.

Keep changes to the fork pin, staged binaries, generated version record, [component notices](vendor/qemu-ivshmem/LICENSES/NOTICE.md), [source offer](vendor/qemu-ivshmem/WRITTEN_OFFER.txt) and [third-party notices](THIRD-PARTY-NOTICES.md) consistent when staging. Keep the existing version in [Directory.Build.props](Directory.Build.props). Use development builds only for this work.

## How the device reaches the VM

| Host and guest | Production path |
| --- | --- |
| Windows x64 or ARM64 → matching Windows 11 or Ubuntu 26.04 | [HCS](src/backend_win/hcs_vm.c) creates an HDV PCI device for each non-template VM. [usb_controller.c](src/backend_win/usb_controller.c) implements xHCI. The guest uses its inbox xHCI and device class drivers. [usb_device.c](src/backend_win/usb_device.c) uses SetupAPI, Configuration Manager and inbox WinUSB, saves the original INF, locks and takes host storage volumes offline, then restores the driver on release. No new host or guest kernel driver. |
| Apple silicon → Windows 11 ARM64 or Ubuntu 26.04 ARM64 | [usb_device.m](src/backend_mac/usb_device.m) captures the physical device with IOUSBHost. Each of 12 connections uses a private Unix socket and USB/IP messages to the fork's [usb-ip device](https://github.com/jamesstringer90/asb-qemu/blob/2490f56bb6773941feaf61e88f30ce17664df1e4/hw/usb/dev-usbip.c). It plugs into the existing QEMU xHCI controller on ports 4–15. The first three ports leave room for the keyboard, tablet and setup media. There is no network USB service. |
| Apple silicon → macOS | [vz_vm.m](src/backend_mac/vz_vm.m) configures VZ xHCI for interactive, non-template runs. Assign the accessory to App Sandbox in the macOS accessory menu, then choose the VM. After guest ejection and detach, return it to the host in the accessory menu. VZ headless sessions omit this controller. Failed validation retries without it. |
| Ubuntu | Supported as a guest on both hosts. There is no Linux host implementation or Windows QEMU execution path in App Sandbox. |

The host grants the VM exclusive access to the entire removable device, including its composite interfaces. Hubs, built-in devices and network adapters are excluded by device and interface checks. The Mac host uses Disk Arbitration to unmount eligible volumes and eject removable media before capture. If the drive is busy, close files and retry. VZ requires usable accessory configuration data to classify the device. Device IDs can change when the device returns. Refresh the inventory before reuse.

[usb_transfer.c](src/core/usb_transfer.c) shares descriptor parsing, control requests, endpoint mapping, alternate settings, storage state and GIP handling across the Windows and IOUSBHost paths. The bridge exposes one configuration, supports control, bulk, interrupt and isochronous transfers, and bounds individual bridge transfers to 1 MiB. Both hosts use the same GIP restart sequence with native packet I/O. The native VZ path delegates USB traffic to Virtualization. Do not assume equivalent device coverage without testing.

## Control, ejection and recovery

The viewer USB submenu and Swarm Manager shortcut use the selected VM's device operations. Windows routes through `hcs_set_usb` and macOS through `AsbUsbPort.setDevice`. The [operation schema](src/core/api_operations.c) and [HTTP routing](src/core/api_contract.c) also drive MCP. Use [the existing Python client](tools/headless-api/asb.py) with `operation(name, vm_id=..., **arguments)` or the same MCP tool names.

| Operation | HTTP on `/vm-ids/{vm_id}/usb` | What to verify |
| --- | --- | --- |
| `usb_status` | GET | Inspect `supported`, `capacity`, `available` and `connected`. Each device has `deviceId` and `name`. Connected entries include `storage` and drives include `storageState`. |
| `usb_connect` | POST with `deviceId` | Select only an authorized device. Guest enumeration is asynchronous. Verify the device inside the guest and its absence from other VMs' available lists. |
| `usb_disconnect` | DELETE with `deviceId` | Request safe ejection for storage. Poll until the drive leaves `connected`, then check the host driver and volume. An accepted request alone does not confirm return. |

- Both hosts use the existing agent control channel. [protocol.h](src/core/protocol.h) defines `usb_eject:supported`, `usb_watch:`, `usb_eject:` and `usb_storage:`. Each watch key combines an attachment token, vendor ID and product ID. USB payloads stay on the device path. [asb_usb_storage.h](tools/transport/asb_usb_storage.h) runs guest disk operations on workers so the main agent loop can still process other commands.
- [Windows](tools/agent/agent.c) observes Configuration Manager ejection, [Ubuntu](tools/linux/agent/appsandbox-agent.c) uses systemd device enumeration and UDisks, and [macOS](tools/agent_mac/appsandbox-agent.m) uses Disk Arbitration. Guest-initiated ejection can trigger automatic return. An ordinary filesystem unmount alone must leave the physical device attached.
- `connected` → `ejecting` → `ejected` → removal is the safe path. `releasing` covers forced return and removal. Close open files and retry `busy` or `failed`. The host gives a sent request 30 seconds. Check `offline` after agent loss. Identical vendor/product pairs or ambiguous guest disks can require `manual` ejection.
- The viewer offers **Disconnect anyway** with a data-loss warning. Use `force=true` with an explicit `deviceId` only after the user accepts the risk, including during file transfer. Check shutdown, force stop and app quit warnings separately. Automation clients should eject before stopping a VM.
- Ownership is runtime-only. Windows checks the controller session and macOS checks the VM run and port. Verify that an operation completing after a stop or restart cannot affect the next run. Check physical return even after the menu row disappears.

## Provisioning and upgrade inputs

**Check agent capabilities before testing storage.** Published `v0.1.19` predates USB. Branch builds can report the same version. A controller can still handle non-storage devices with an old agent. A storage attach without the capability should return `usb_agent_required`.

- **Windows guests.** Windows-host creation and template deployment use the normal resources and drivers. [Mac provisioning](src/backend_mac/iso_patch_mac.m) still obtains `AppSandbox-0.1.19-win-arm64.zip` for Windows ARM64. The [image builder](tools/iso-patch-mac/iso-patch-mac.m) takes the guest binaries from this payload. A new Mac host build by itself leaves that published guest agent unchanged. Use the matching branch ARM64 agent in the local test VM for storage coverage. Verify first boot for a fresh install and for a clone using `resources.iso`. The [Windows upgrade package](tools/sign/make-release.ps1) includes the six helpers, devcon and drivers. Preserve [the upgrader's signature checks](tools/agent/appsandbox-upgrade.c). Guest test signing does not satisfy those checks.
- **Ubuntu guests.** Install from ISO. Both hosts use [the source archive reader](tools/iso-patch/ubuntu_archive.c) and [the same file groups](tools/iso-patch/ubuntu_client.h). The new agent needs `transport/asb_usb_storage.h`. Older complete caches are accepted for compatibility, so a same-version cache can silently install the older agent. Ubuntu uses fresh creation or a manual guest update. There is no Ubuntu template or upgrade ZIP.
- **macOS guests.** Xcode embeds the agent in `Contents/Resources/agent_mac`. Check [first-boot staging](src/backend_mac/asb_core_mac.m) for a fresh installation and a template clone. The [Mac upgrade script](tools/sign/make-release-mac.sh) takes the agent, clipboard helper, plists and audio driver from that payload.

For a local Mac Ubuntu build, preserve any existing cache before replacing it. From the App Sandbox branch, generate the normal LF source archive directly from Git. For this version, place it at `~/Library/Application Support/AppSandbox/appsandbox-v0.1.19.tar.gz` under the invoking user's home, alongside the `VMs` directory. Leave the separately pinned dxgkrnl cache alone.

```sh
git -c core.autocrlf=false archive --format=tar.gz --prefix=appsandbox-0.1.19/ \
  -o appsandbox-v0.1.19.tar.gz HEAD \
  src/core/protocol.h tools/linux tools/transport vendor/mesa-d3d12
```

## Mac test results

The Mac ran Windows 11 ARM64 and Ubuntu 26.04 ARM64 with the staged [QEMU revision](https://github.com/jamesstringer90/asb-qemu/commit/2490f56bb6773941feaf61e88f30ce17664df1e4). The fork adds a direct path for eligible bulk storage interfaces and propagates xHCI resets to forwarded devices. The older `main` executable lacks `usb-ip`.

- Clean Debug and Release development builds passed with the restricted accessory entitlement omitted in a separate development checkout. The tracked configuration needs an Apple provisioning profile. Native macOS guest USB passthrough remains unverified.
- In the rebuilt Debug app, HTTP and MCP agreed on eight available devices and 12 ports in both guests. Malformed and stale IDs were rejected. The JetFlash returned safely from each guest. The native viewer showed the eject action and the same busy state as MCP while Ubuntu held the volume open. Closing the handle and retrying ejection via HTTP returned the drive. Cancelling Quit with storage attached and two VM builds in progress preserved the guests and builds. The viewer eject click and a simultaneous live download still need verification.
- With two existing VMs running, a fresh Ubuntu installation, a fresh Windows installation and a clone of an existing Windows template all reached agent and SSH readiness. Screenshots succeeded after startup. The Ubuntu agent was active with `asb_drm` and `xhci_hcd`. Both Windows VMs loaded the cached ARM64 development agent. The display, audio, gamepad, shared memory and xHCI devices reported code 0. Each guest mounted the 16 GB JetFlash and returned it via MCP. The three temporary VMs were removed.
- The local Ubuntu archive contained LF copies of the branch protocol, agent, Makefile and USB storage header. All 19 payload files in the cached Windows ARM64 development upgrade ZIP matched the package byte for byte. The archive also contained the upgrader. Running a release-signed upgrade is still outstanding.
- One attach to the new Ubuntu VM returned `usb_unavailable` after the host volume disappeared. The same USB ID succeeded on the next request and five further attach, mount and eject cycles passed. The cause remains unknown. If repeated, record the registry ID, media presence and Disk Arbitration result before reconnecting.
- Before the final UI consolidation, both guests formatted the disposable 16 GB JetFlash as exFAT. Each guest's 32 MiB test file matched its SHA-256 hash on the other guest and macOS. CHKDSK and macOS volume verification reported no errors. Busy rejection, retry and explicitly forced return with flushed writes were exercised separately.
- Earlier runs covered DualSense, Xbox, MIDI, Stream Deck Plus and a multi-slot reader. Ubuntu received raw Stream Deck button, dial and touch reports. Windows ran the Elgato application. The empty reader previously showed intermittent Code 10. Repeat initialization checks on Windows hosts.
- Two Mac kernel panics involved IOHIDFamily during earlier controller testing. One revised Xbox attach and release passed. Repeated Mac reconnect safety remains unresolved. Do not run an unattended Xbox reconnect loop on this Mac.
- Earlier multi-VM tests exposed intermittent API connection resets at 24 concurrent workers with USB detached too. Windows guest file operations could briefly return error 21 just after agent readiness. Recheck these separately from USB ownership.

## Earlier Windows host results

These results cover Windows HCS. They do not establish Mac behavior. The final review repeated full Windows builds, startup, device ownership, API checks and safe ejection. The earlier branch runs below used the actual product on the same PC.

| Scope | Result and limits |
| --- | --- |
| Full Windows builds | `AppSandbox.sln` Release Rebuild, x64 and ARM64, local WDK TestSign, packaging project skipped. Zero errors, three x64 warnings and four ARM64 warnings. Staged guest binaries, VDD, Pad, VAD and SHM file architectures, driver catalogs and test certificates checked. ARM64 runtime remains untested. |
| Existing Windows 11 and Ubuntu 26.04.1 x64 VMs | Both came online through the dev launcher with Swarm Manager, SSH and display ready. Windows guest test signing was enabled. Microsoft xHCI and Ubuntu `xhci_hcd` were present. HTTP and MCP inventories agreed. All 88 files in the tested Ubuntu cache matched the Git archive inputs. |
| Simultaneous devices | Windows mounted an exFAT volume while Ubuntu enumerated a separate USB device. Cross-VM disconnect returned `usb_unavailable`. Both guests separately ejected the drive. Verified host return and restoration of the original Windows drivers. An open host file produced `usb_busy` and stayed readable. |
| Fresh VMs and templates | Earlier runs created Windows 11 and Ubuntu 26.04.1 from ISO plus a Windows template and clone. Checked Windows first-boot helpers, driver start and storage in each guest. No Apple silicon or Windows-on-Arm VM creation was exercised. |
| Storage and concurrency | Earlier runs covered host busy refusal, guest busy reads, retry, native guest eject, Ubuntu unmount versus power-off, forced disconnect during reads, queued transfers, agent loss and reconnect, delayed ejection, shutdown and rapid restart. Checked file hashes, virtual gamepad slot 3, silent microphone injection, display/input and SSH alongside USB work. These tests did not establish write durability after a forced disconnect or physical microphone quality. |
| Peripheral coverage | Earlier runs covered physical unplug/replug, stale ID rejection, one-millisecond isochronous playback and game controller input. The user confirmed controller vibration. Sub-millisecond audio, extended duplex operation and authentication workflows remain unverified. Do not enroll credentials for testing. |
| Published guest compatibility | The published Windows x64 0.1.19 payload ran in a disposable VM. SSH, input, file transfer and a non-storage device worked. Storage required the new agent. Replacing the agent manually while retaining the older helpers and drivers enabled storage ejection. A newly release-signed upgrade package has not been tested. |
| UI coverage | Swarm pane reorder, enlargement and restoration ran through the product API. Direct clicks, warnings and menu refresh across windowed, fullscreen and Swarm views still need interactive verification. |

## Open findings from source review

These are code paths to follow up. The Windows runs above did not reproduce a failed driver restoration or a controller startup failure.

| Area | Finding and follow-up |
| --- | --- |
| Return to Windows | [`return_devices`](src/backend_win/usb_controller.c) ignores the result of `close_port` and removes the returning row. [`release_device`](src/backend_win/usb_device.c) logs a failed INF restore and queues recovery. The UI can lose the drive before recovery succeeds. Keep a visible recovery outcome and check the host driver and mount. |
| Controller availability | If arrival monitoring fails, `usb_device_open` returns `E_NOTIMPL`. [Windows USB status](src/app_win/headless.c) still derives support from the controller. Use one availability check for status, menus and attach. |
| Cross-VM latency | [Mac USB](src/backend_mac/usb_device.m) serializes connection changes, socket import and capture on one global queue. A slow device can delay another VM's USB changes. Measure this separately from agent and display latency. |
| Open menus | [Windows](src/backend_win/vm_display_idd.c) and [Mac](src/backend_mac/agent_overlay.m) refresh existing connected rows. Reopen the submenu to repopulate available devices. Verify how new arrivals and replugged IDs look while the menu is open. |
| Shared startup | [Windows startup](src/app_win/main.c) and [GPU discovery](src/backend_win/gpu_enum.c) both call [`CoInitializeSecurity`](https://learn.microsoft.com/en-us/windows/win32/api/combaseapi/nf-combaseapi-coinitializesecurity) with different levels. The setting is process-wide. Review the callers together before consolidating initialization. |
