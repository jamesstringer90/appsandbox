<h1 align="center"><img src="src/app_mac/Assets.xcassets/AppIcon.appiconset/icon_256x256.png" width="56" height="56" align="absmiddle" alt=""> App Sandbox</h1>

<p align="center">
  <strong>GPU-accelerated virtual machines for Windows 11 Home or Pro and macOS.</strong><br>
  Play games, run 3D apps or give each AI agent its own desktop.<br>
  <a href="https://discord.gg/gzKH2C3yzD"><img src="https://cdn.prod.website-files.com/6257adef93867e50d84d30e2/66e3d80db9971f10a9757c99_Symbol.svg" width="20" align="absmiddle" alt="">&nbsp;Discord</a> &nbsp;<a href="https://github.com/jamesstringer90/appsandbox/releases"><img align="absmiddle" alt="All-time downloads" src="https://img.shields.io/github/downloads/jamesstringer90/appsandbox/total?label=Downloads&amp;color=326fda"></a> &nbsp; Free&nbsp;and&nbsp;open&nbsp;source&nbsp;·&nbsp;<a href="LICENSE">MIT&nbsp;license</a>
</p>

<p align="center">
  <a href="https://github.com/jamesstringer90/appsandbox/releases/download/v0.1.19/AppSandbox-0.1.19-win-x64.zip"><img src="docs/download-windows.svg" width="230" alt="Download App Sandbox for Windows 11 Home or Pro on Intel or AMD"></a>
  <a href="https://github.com/jamesstringer90/appsandbox/releases/download/v0.1.19/AppSandbox-0.1.19-mac-arm64.zip"><img src="docs/download-mac.svg" width="230" alt="Download App Sandbox for macOS on Apple silicon"></a>
</p>

<p align="center">
  <a href="https://github.com/jamesstringer90/appsandbox/releases/download/v0.1.19/AppSandbox-0.1.19-win-arm64.zip">Windows on Arm</a> · <a href="https://github.com/jamesstringer90/appsandbox/releases">Release notes</a> &nbsp; <a href="#get-started">Get&nbsp;started</a>&nbsp;·&nbsp;<a href="#quick-tips">Quick&nbsp;tips</a>
</p>

[![Codex testing one 3D app on Windows 11, Ubuntu and macOS in App Sandbox Swarm Manager](docs/app-sandbox-demo.gif)](docs/app-sandbox-demo.mp4?raw=true)

## Use your PC or Mac to easily spawn multiple VMs that share your GPU

Keep using your PC or Mac while one or more VMs share its CPU, memory and GPU.

<p align="center">
  <picture>
    <source media="(max-width: 540px)" srcset="docs/gpu-sharing-mobile.png">
    <img src="docs/gpu-sharing.png" width="768" alt="Your desktop and two VMs share one physical GPU through the host graphics driver. The Windows 11 and Ubuntu VMs each have a virtual GPU.">
  </picture>
</p>

Create Windows 11 and Ubuntu VMs on either platform. Macs also support [up to two macOS VMs](https://www.apple.com/legal/sla/docs/macOS27.pdf#page=2). You don’t need to enable the Hyper-V role or install Linux, Proxmox or QEMU separately.

### Gaming and 3D on Windows 11 Home or Pro

GPU paravirtualization (GPU-PV) shares your NVIDIA, AMD or Intel GPU and its installed driver with your VMs.

<p align="center"><img src="docs/windows-gpu.png" width="570" alt="Choosing an NVIDIA GeForce RTX 5080 in New Sandbox on Windows"></p>

- **Gaming** — Fullscreen, HDR, up to **240 Hz** and up to four gamepads with rumble.
- **Upscaling** — NVIDIA DLSS, AMD FSR and Intel XeSS in supported games.
- **3D graphics** — DirectX (D3D9, D3D10, D3D11, D3D12) in Windows, plus Vulkan and OpenGL in Windows and Ubuntu.
- **Compute and video** — NVIDIA CUDA, OpenCL and hardware video encoding and decoding.

### GPU acceleration on Apple silicon

Run GPU-accelerated apps and enjoy a smooth desktop at up to **120 Hz** in Windows 11 and Ubuntu VMs. Our custom **App Sandbox Metal GPU** driver lets them share your Mac’s GPU.

<p align="center"><img src="docs/metal-gpu.png" width="570" alt="App Sandbox Metal GPU selected in New Sandbox on Mac"></p>

- **Display and input** — Fullscreen, HDR and up to four gamepads with rumble in Windows and Ubuntu.
- **3D graphics** — D3D12 and D3D11 in Windows, plus OpenGL and Vulkan in Windows and Ubuntu.
- **macOS VMs** — Metal graphics with Apple’s built-in virtual GPU.
- **Video** — Hardware encoding and decoding in macOS, Windows and Ubuntu VMs.

Vulkan via Mesa’s Dozen driver is experimental. Features vary by GPU, driver, display and application.

## Get started

- **Windows 11 Home or Pro** — Extract the ZIP, run **AppSandbox.exe** as administrator and enable **Virtual Machine Platform** if prompted.
- **macOS 27+ on Apple silicon** — Extract the ZIP and open **AppSandbox.app**.

<p align="center"><img src="docs/app-sandbox-list.png" width="720" alt="App Sandbox on Mac with Windows, Ubuntu and macOS running"></p>

### Create a virtual machine

Click **New Sandbox**, choose an OS and select its installer. Click **Create Sandbox** to install and boot it automatically.

<p align="center"><img src="docs/new-sandbox.png" width="640" alt="New Sandbox with Windows 11, Ubuntu and macOS on a Mac"></p>

- **Windows 11** — [Intel or AMD ISO](https://www.microsoft.com/software-download/windows11) or [ARM64 ISO](https://www.microsoft.com/software-download/windows11arm64) for Macs and Windows on Arm.
- **Ubuntu** — [26.04 LTS Desktop ISO](https://ubuntu.com/download/desktop) for your processor.
- **macOS** — App Sandbox downloads the installer from Apple on your Mac.

> **Default VM login** — Username `user` · Password `test123`<br>
> You can change both under **Guest access** during setup.

### Ask your AI agent to do it

Click **MCP online**, choose your [AI client](tools/headless-api/README.md#mcp) and follow the connection steps. Then paste this into your AI chat.

<p align="center"><a href="tools/headless-api/README.md#mcp"><img src="docs/connect-mcp.png" width="570" alt="Connect an AI client to App Sandbox using the local MCP URL"></a></p>

```text
Use App Sandbox MCP to create Windows 11
and Ubuntu VMs with GPU acceleration.
Check my hardware, ask me for the ISOs
and confirm the settings before starting.
```

## App Sandbox Swarm Manager

Watch your AI agents work in parallel, each in its own VM.

[![Animation of eight simulated agents building different 3D models in Blender-style editors across eight Windows 11 VMs](docs/swarm-windows.gif)](tools/headless-api/README.md#swarm-manager)

```text
Use App Sandbox MCP to open
Swarm Manager. Assign one subagent
per VM to build a different Blender
model for a space scene. Export
each model as a GLB file.
```

## Quick tips

**Right-click the VM window’s title bar** to open the viewer menu. In Windows and Ubuntu VMs, you can mute audio, toggle clipboard sharing and use these controls.

- **Transmit Keyboard Hotkeys** sends shortcuts to the VM.
- **Match window size** adjusts the VM’s resolution as you resize the window.
- **File transfer** copies files and folders without networking or clipboard sharing. It never overwrites existing files.
- **Borderless fullscreen** is available on Windows. To exit, move the pointer to the very top center of the screen and click **Exit fullscreen** when it appears.

**Using a gamepad?** Connect it to your computer, click inside a Windows or Ubuntu VM and press a face button (A, B, X, Y or equivalent). Repeat for up to four controllers.

<details>
<summary><strong>Upgrade an App Sandbox VM</strong></summary>

**Windows and macOS VMs** — Save your work first. The upgrade restarts the VM automatically.

1. [Download App Sandbox](https://github.com/jamesstringer90/appsandbox/releases) for your computer. Extract it, open the new version and start your VM.
2. Copy the downloaded ZIP into the VM. **For a Windows VM on a Mac**, use the **Windows Arm64 ZIP** from the same release instead.
3. Inside the VM, extract the ZIP, open `vm-upgrade` and extract the ZIP inside.
4. Run the upgrader inside the VM.
   - **Windows** — Run `appsandbox-upgrade.exe`, approve the prompt and press **Y** to install.
   - **macOS** — Open `AppSandbox VM Upgrade.app`, click **Install and restart** and approve the prompt.

**Ubuntu VMs** — Create a new VM for the latest guest components, or ask your AI assistant to help update your existing VM manually.

</details>

<details>
<summary><strong>Test GPU acceleration on Windows</strong></summary>

On a Windows PC, download [gpu-test.zip](https://github.com/jamesstringer90/appsandbox/releases/download/v0.1.2/gpu-test.zip), extract it inside your Windows VM and run `gpu-test.exe`.

Look for **six rotating cubes**, one each for D3D9, D3D10, D3D11, D3D12, OpenGL and Vulkan. A missing or incorrectly rendered cube points to a problem with that graphics API. Individual games can still have compatibility issues even if all six pass.

</details>

<details>
<summary><strong>Connect over SSH or remote desktop</strong></summary>

- **SSH** — Enable **SSH server** when creating the VM. [Connect through a local port](tools/headless-api/README.md#ssh-and-key-deployment) even with guest networking disabled.
- **Remote desktop** — For remote access to a Windows VM, try [Phaze](https://phaze.app).

</details>

<details>
<summary><strong>Templates, disk space and Windows tools</strong></summary>

- [Build a template](tools/headless-api/README.md#templates-snapshots-and-branches) for Windows guests on either host or macOS guests on Mac.
- Grow the disk in **Edit** with the VM stopped and no snapshots or branches. Growth is permanent. The system volume expands on the next boot.
- On Windows hosts with nested virtualization, run Docker or Claude Cowork inside a Windows VM. For driver development, **Test Mode** enables test-signing inside the guest.

</details>

## Guides

[API & Python SDK](tools/headless-api/README.md) · [MCP tools](tools/headless-api/README.md#mcp-tools) · [File transfers](tools/headless-api/README.md#file-transfers) · [SSH](tools/headless-api/README.md#streaming-ssh-sessions) · [Snapshots](tools/headless-api/README.md#templates-snapshots-and-branches) · [All releases](https://github.com/jamesstringer90/appsandbox/releases)

<details>
<summary><strong>Technical deep dive · Why App Sandbox?</strong></summary>

**Free and [MIT-licensed](LICENSE).** [James Stringer](https://www.linkedin.com/in/jamesstringerphotography/), creator of [Easy-GPU-PV](https://github.com/jamesstringer90/Easy-GPU-PV) (5,000+ GitHub stars), has shipped [20+ App Sandbox releases](https://github.com/jamesstringer90/appsandbox/releases).

**Signed downloads.** App Sandbox LLC ships [EV-signed Windows binaries](tools/sign/SIGNING.md) for x64 and Arm64 with Microsoft-signed driver catalogs. The [Mac app](tools/sign/SIGNING_MAC.md) is signed with Developer ID and notarized by Apple.

**Windows 11 Home or Pro.** Run multiple VMs through [Host Compute System](src/backend_win/hcs_vm.c) and Virtual Machine Platform. Home users don’t need the [Hyper-V role](https://learn.microsoft.com/en-us/windows-server/virtualization/hyper-v/get-started/install-hyper-v) or a Pro upgrade.

**Games and 3D apps on Windows.** [GPU-PV](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/gpu-paravirtualization) shares your GPU with VMs while you keep using your PC. Windows 11 guests support D3D12, D3D11, Vulkan, OpenGL, HDR, up to 240 Hz and up to [four controllers with rumble](src/core/gamepad.h). [VirtualBox 7.2](https://docs.oracle.com/en/virtualization/virtualbox/7.2/user/guestadditions.html) lists Direct3D 11.0 or 11.1 for those guests. Game compatibility varies.

**Cross-platform testing on Mac.** Run [macOS](src/backend_mac/vz_vm.m), [Windows and Ubuntu](src/backend_mac/qemu_vm.m) side by side on Apple silicon. Our [Windows driver](tools/gpu-umd) sends D3D12 and D3D11 commands to [Metal](tools/gpu-worker-mac). [Parallels Desktop 27](https://www.parallels.com/blogs/parallels-desktop-power-user-tips/) lists up to DirectX 11.1 for Windows 11 on Arm.

**Persistent desktops.** [Windows Sandbox](https://learn.microsoft.com/en-us/windows/security/application-security/application-isolation/windows-sandbox/) discards changes on close. App Sandbox keeps each VM’s disk. On Windows hosts, [branch a snapshot](src/backend_win/snapshot.c) to test changes without copying the entire disk.

**Full MCP support and headless automation.** The built-in [MCP server](src/core/mcp_server.c) exposes the [HTTP API’s VM operations](src/core/api_operations.c). Create VMs, transfer files and run commands over SSH from your AI client or the [Python SDK](tools/headless-api/asb.py). Both work in [headless mode](tools/headless-api/README.md#start-appsandbox).

**Computer use in parallel.** Give each agent its own desktop. Agents can take screenshots and send mouse and keyboard input with viewers closed. Watch them in [Swarm Manager](tools/headless-api/README.md#swarm-manager) or [take over one VM](tools/headless-api/README.md#desktop-input-and-user-control) while the others keep working.

**D3D12 test results** · Windows 11 ARM64 on an M5 Max · [Windows HLK](reports/HLK-PASS-LIST.md) · [vkd3d-proton](reports/VKD3D-PROTON-PASS-LIST.md)

</details>

## Community

Thanks to [NanaBox](https://github.com/M2Team/NanaBox) for the HCS reference.

[Join App Sandbox on Discord](https://discord.gg/gzKH2C3yzD)

I welcome [pull requests](CONTRIBUTING.md), including AI-assisted work, as suggestions. I rarely review or merge them directly, but I credit contributions that shape a change.

[MIT](LICENSE) © 2026 James Stringer. The [Linux DRM module](tools/linux/asb_drm) is dual-licensed MIT or GPL-2.0. Bundled components retain their own licenses. See [third-party notices](THIRD-PARTY-NOTICES.md) and [QEMU source and build notes](vendor/qemu-ivshmem/README.md).
