<h1 align="center">App Sandbox</h1>

<p align="center">
  <strong>Run GPU-accelerated virtual machines on Windows 11 or macOS.</strong><br>
  Play games, run 3D apps or give each AI agent its own desktop.<br>
  Free and open source · <a href="LICENSE">MIT license</a> · <a href="https://discord.gg/gzKH2C3yzD">Discord</a>
</p>

<p align="center">
  <a href="https://github.com/jamesstringer90/appsandbox/releases/download/v0.1.19/AppSandbox-0.1.19-win-x64.zip"><img src="docs/download-windows.svg" width="230" alt="Download App Sandbox for Windows 11 on Intel or AMD"></a>
  <a href="https://github.com/jamesstringer90/appsandbox/releases/download/v0.1.19/AppSandbox-0.1.19-mac-arm64.zip"><img src="docs/download-mac.svg" width="230" alt="Download App Sandbox for macOS on Apple silicon"></a>
</p>

<p align="center">
  <a href="https://github.com/jamesstringer90/appsandbox/releases/download/v0.1.19/AppSandbox-0.1.19-win-arm64.zip">Windows on Arm</a> · <a href="https://github.com/jamesstringer90/appsandbox/releases">Release notes</a> · <a href="#get-started">Get started</a>
</p>

[![Codex testing one 3D app on Windows 11, Ubuntu and macOS in App Sandbox Swarm Manager](docs/app-sandbox-demo.gif)](docs/app-sandbox-demo.mp4?raw=true)

## Share the GPU you already own

Keep using your PC or Mac while one or more VMs share its CPU, memory and GPU.

<p align="center">
  <picture>
    <source media="(max-width: 540px)" srcset="docs/gpu-sharing-mobile.png">
    <img src="docs/gpu-sharing.png" width="768" alt="Your desktop and two VMs share one physical GPU through the host graphics driver. The Windows 11 and Ubuntu VMs each have a virtual GPU.">
  </picture>
</p>

Create Windows 11 and Ubuntu VMs on either platform. Macs also support [up to two macOS VMs](https://www.apple.com/legal/sla/docs/macOS27.pdf#page=2). No separate Linux, Proxmox or QEMU installation required.

### Gaming and 3D on Windows 11

**Windows 11 Home is enough.** Pro and Enterprise work too. GPU paravirtualization (GPU-PV) shares your NVIDIA, AMD or Intel GPU and its installed driver with your VMs.

<p align="center"><img src="docs/windows-gpu.png" width="570" alt="Choosing an NVIDIA GeForce RTX 5080 in New Sandbox on Windows"></p>

- **Gaming** — Fullscreen, HDR, up to **240 Hz** and up to four gamepads with rumble.
- **Upscaling** — NVIDIA DLSS, AMD FSR and Intel XeSS in supported games.
- **3D graphics** — DirectX (D3D9, D3D10, D3D11, D3D12), Vulkan and OpenGL.
- **Compute and video** — NVIDIA CUDA, OpenCL and hardware video encoding and decoding.

### GPU acceleration on Apple silicon

Run GPU-accelerated apps and enjoy a smooth desktop at up to **120 Hz** in Windows 11 and Ubuntu VMs. Our custom **App Sandbox Metal GPU** driver lets them share your Mac’s GPU.

<p align="center"><img src="docs/metal-gpu.png" width="570" alt="App Sandbox Metal GPU selected in New Sandbox on Mac"></p>

- **Display and input** — Fullscreen, HDR and up to four gamepads with rumble.
- **3D graphics** — D3D12 and D3D11 in Windows, plus OpenGL and Vulkan in Windows and Ubuntu.
- **Video** — Hardware video encoding and decoding in Windows and Ubuntu.

Vulkan via Mesa’s Dozen driver is experimental. Features vary by GPU, driver, display and application.

<details>
<summary><strong>Compare graphics support by host and guest</strong></summary>

| Guest | Windows 11 PC | Apple silicon Mac |
| --- | --- | --- |
| Windows 11 | DirectX 9–12, OpenGL, Vulkan, OpenCL | D3D12, D3D11, OpenGL, Vulkan via Dozen |
| Ubuntu 26.04 LTS | OpenGL, Vulkan | OpenGL, Vulkan |
| macOS 27 | — | Metal |

</details>

## Get started

- **Windows 11 Home or higher** — Extract the ZIP, run **AppSandbox.exe** as administrator and enable **Virtual Machine Platform** if prompted.
- **macOS 27+ on Apple silicon** — Extract the ZIP and open **AppSandbox.app**.

<p align="center"><img src="docs/app-sandbox-list.png" width="720" alt="App Sandbox on Mac with Windows, Ubuntu and macOS running"></p>

### Create a virtual machine

Click **New Sandbox**, choose an OS and select its installer. Click **Create Sandbox** to install and boot it automatically.

<p align="center"><img src="docs/new-sandbox.png" width="640" alt="New Sandbox with Windows 11, Ubuntu and macOS on a Mac"></p>

- **Windows 11** — [Intel or AMD ISO](https://www.microsoft.com/software-download/windows11) or [ARM64 ISO](https://www.microsoft.com/software-download/windows11arm64) for Macs and Windows on Arm.
- **Ubuntu** — [26.04 LTS Desktop ISO](https://ubuntu.com/download/desktop) for your processor.
- **macOS** — App Sandbox downloads the installer from Apple on your Mac.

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

Watch your AI agents test different features of the same build in parallel, each in its own VM.

[![Eight agents test materials, orbit, move, scale, roughness, zoom, subdivision and export in separate Windows 11 VMs](docs/swarm-windows.gif)](tools/headless-api/README.md#swarm-manager)

```text
Open Swarm Manager with App Sandbox MCP.
Test the same build of my app in each VM.
Give each subagent a different feature
to test. Leave failures open for me.
```

## Guides

[API & Python SDK](tools/headless-api/README.md) · [MCP tools](tools/headless-api/README.md#mcp-tools) · [File transfers](tools/headless-api/README.md#file-transfers) · [SSH](tools/headless-api/README.md#streaming-ssh-sessions) · [Snapshots](tools/headless-api/README.md#templates-snapshots-and-branches) · [All releases](https://github.com/jamesstringer90/appsandbox/releases)

<details>
<summary><strong>Viewer controls and gamepads</strong></summary>

The viewer supports stereo audio, keyboard shortcuts and two-way copy and paste. You can turn off **Share clipboard** per VM.

- **Copy files and folders** with **File transfer** in the viewer menu. It works without networking or clipboard sharing and never overwrites existing files.
- For **borderless fullscreen** on Windows, right-click the viewer title bar. Hover at the top center to exit.
- **Use up to four gamepads** with rumble in Windows and Ubuntu VMs. Connect them to the host, click inside the viewer and press a face button on each controller to join.
- **Connect over SSH** through a local port, even without guest networking. Enable **SSH Server** during setup.

</details>

<details>
<summary><strong>Templates, disk space and Windows tips</strong></summary>

- [Build a template](tools/headless-api/README.md#templates-snapshots-and-branches) for Windows guests on either host or macOS guests on Mac.
- Grow the disk in **Edit** with the VM stopped and no snapshots or branches. Growth is permanent. The system volume expands on the next boot.
- On Windows hosts with nested virtualization, run Docker or Claude Cowork inside a Windows VM. For driver development, **Test Mode** enables test-signing inside the guest.
- Download [gpu-test.zip](https://github.com/jamesstringer90/appsandbox/releases/download/v0.1.2/gpu-test.zip) and run `gpu-test.exe` in a Windows guest on a Windows PC. Each rotating cube tests one graphics API. Game compatibility varies.
- For remote access to a Windows VM, try [Phaze](https://phaze.app).

</details>

<details>
<summary><strong>Under the hood and graphics test results</strong></summary>

- On **Windows**, App Sandbox creates the VM and attaches its GPU through [HCS](src/backend_win/hcs_vm.c). [HCN](src/backend_win/hcn_network.c) manages networking. Ubuntu guests use [dxgkrnl, Mesa and the App Sandbox DRM driver](tools/linux) for graphics and display.
- **Mac hosts** run macOS guests with [Virtualization.framework](src/backend_mac/vz_vm.m). Windows and Ubuntu guests run on [QEMU with HVF](src/backend_mac/qemu_vm.m). The [Windows D3D11 and D3D12 driver](tools/gpu-umd) sends commands over [shared memory](tools/transport) to a [Metal worker](tools/gpu-worker-mac) on the Mac.
- The HTTP API and [MCP server](src/core/mcp_server.c) share one [operation catalog](src/core/api_operations.c).

**D3D12 test results** · Windows 11 ARM64 on an M5 Max · [Windows HLK](reports/HLK-PASS-LIST.md) · [vkd3d-proton](reports/VKD3D-PROTON-PASS-LIST.md)

</details>

## Community

Built by [James Stringer](https://www.linkedin.com/in/jamesstringerphotography/), author of [Easy-GPU-PV](https://github.com/jamesstringerparsec/Easy-GPU-PV). Thanks to [NanaBox](https://github.com/M2Team/NanaBox) for the HCS reference.

Share what you’re running on [Discord](https://discord.gg/gzKH2C3yzD). I welcome [pull requests](CONTRIBUTING.md), including AI-assisted work, as suggestions. I rarely review or merge them directly, but I credit contributions that shape a change.

[MIT](LICENSE) © 2026 James Stringer. The [Linux DRM module](tools/linux/asb_drm) is dual-licensed MIT or GPL-2.0. Bundled components retain their own licenses. See [third-party notices](THIRD-PARTY-NOTICES.md) and [QEMU source and build notes](vendor/qemu-ivshmem/README.md).

[![All-time downloads](https://img.shields.io/github/downloads/jamesstringer90/appsandbox/total?label=Downloads&color=4ea6f5)](https://github.com/jamesstringer90/appsandbox/releases)
