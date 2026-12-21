# App Sandbox

Create multiple **GPU-accelerated virtual machines** on Windows 11 Home, Windows 11 Pro or macOS. Set them up in a few clicks or ask your AI agent to do it through MCP.

**Free and open source** · [MIT license](LICENSE) · [Discord](https://discord.gg/gzKH2C3yzD)

**Download App Sandbox** · [v0.1.19](https://github.com/jamesstringer90/appsandbox/releases/tag/v0.1.19)

| [**Windows**](https://github.com/jamesstringer90/appsandbox/releases/download/v0.1.19/AppSandbox-0.1.19-win-x64.zip) | [**Mac**](https://github.com/jamesstringer90/appsandbox/releases/download/v0.1.19/AppSandbox-0.1.19-mac-arm64.zip) | [**Windows ARM**](https://github.com/jamesstringer90/appsandbox/releases/download/v0.1.19/AppSandbox-0.1.19-win-arm64.zip) |
| :---: | :---: | :---: |
| Intel, AMD | Apple silicon | ARM64 |

[![Codex testing one 3D app on Windows 11, Ubuntu and macOS in App Sandbox Swarm Manager](docs/app-sandbox-demo.gif)](docs/app-sandbox-demo.mp4?raw=true)

## Get started

- **Windows 11** — Extract the ZIP, run **AppSandbox.exe** as administrator and enable **Virtual Machine Platform** if prompted.
- **macOS 27+** — Extract the ZIP and open **AppSandbox.app** on your Apple silicon Mac.

![The App Sandbox toolbar with Swarm Manager, MCP online and New Sandbox](docs/app-sandbox-list.jpg)

### Create a VM yourself

![New Sandbox with Windows 11, Ubuntu and macOS on a Mac](docs/new-sandbox.png)

Choose **New Sandbox**, select an installer and click **Create Sandbox**. App Sandbox installs the OS and boots the VM for you.

- **Windows 11** — [Intel / AMD ISO](https://www.microsoft.com/software-download/windows11) or [ARM64 ISO](https://www.microsoft.com/software-download/windows11arm64) for Macs and Windows on Arm.
- **Ubuntu** — [26.04 LTS Desktop ISO](https://ubuntu.com/download/desktop) for your processor.
- **macOS** — On a Mac, App Sandbox downloads the installer from Apple.

### Set up VMs with AI

[![Connect an AI client from MCP online](docs/connect-mcp.png)](tools/headless-api/README.md#mcp)

Click **MCP online**, choose your [AI client](tools/headless-api/README.md#mcp) and follow the steps. Then paste this prompt.

```text
Use App Sandbox MCP to check my PC or Mac.
Help me create Windows 11 and Ubuntu VMs
with GPU acceleration. Ask for any missing
ISOs and confirm the settings with me first.
```

### Swarm Manager

[![Two agents working in Windows 11 and Ubuntu VMs on one Windows PC](docs/swarm-windows.jpg)](tools/headless-api/README.md#swarm-manager)

```text
Open Swarm Manager with App Sandbox MCP.
Have one subagent test my app in each VM.
Compare screenshots. Leave failures open.
```

Watch every desktop live on one monitor. Drag to rearrange them or take control of any VM.

## GPU acceleration

On Windows 11 Home or Pro, share your graphics card across VMs with **GPU-PV**. Run DirectX 9–12, OpenGL and Vulkan apps in a Windows VM.

On supported Macs, new Windows and Ubuntu VMs use **App Sandbox Metal GPU** by default.

![Graphics selection and dedicated memory for a new VM on Mac](docs/metal-gpu.png)

| Host | Guests | Match window size |
| --- | --- | --- |
| Windows 11 Home or Pro | Windows 11, Ubuntu 26.04 LTS | Up to **240 Hz** |
| Apple silicon Mac | Windows 11, Ubuntu 26.04 LTS, macOS 27 | Up to **120 Hz** |

Refresh rates apply to supported GPU-accelerated Windows and Ubuntu guests.

<details>
<summary><strong>Graphics APIs, HDR and video acceleration</strong></summary>

| Guest | Windows host | Mac host |
| --- | --- | --- |
| Windows 11 | DirectX 9–12, OpenGL, Vulkan, OpenCL | Direct3D 12, OpenGL, experimental Vulkan via Dozen |
| Ubuntu 26.04 LTS | OpenGL, Vulkan | OpenGL, Vulkan |
| macOS 27 | — | Metal |

Compatible NVIDIA GPUs also support CUDA and DLSS in Windows guests on Windows. HDR and hardware video encoding and decoding depend on the hardware, driver and app.

</details>

## Guides

[API & Python SDK](tools/headless-api/README.md) · [MCP tools](tools/headless-api/README.md#mcp-tools) · [File transfers](tools/headless-api/README.md#file-transfers) · [SSH](tools/headless-api/README.md#streaming-ssh-sessions) · [Snapshots](tools/headless-api/README.md#templates-snapshots-and-branches) · [All releases](https://github.com/jamesstringer90/appsandbox/releases)

<details>
<summary><strong>Already have a VM? Upgrade the guest components</strong></summary>

Save your work first. The Windows and macOS upgrade utilities restart the VM automatically.

1. Open the latest App Sandbox on your host and start the VM.
2. Copy the release ZIP into the guest. Choose the package matching the **guest** OS and architecture. For Windows on a Mac, use the **Windows ARM64** ZIP.
3. In the guest, extract the ZIP, open `vm-upgrade` and extract the ZIP inside it.
4. On Windows, run `appsandbox-upgrade.exe`, approve the prompt and press **Y**. On macOS, open **AppSandbox VM Upgrade.app**, select **Install and restart** and approve the prompt.

For **Ubuntu**, create a new VM to get the latest guest components.

</details>

<details>
<summary><strong>Viewer controls and gamepads</strong></summary>

The viewer supports stereo audio, keyboard shortcuts and two-way copy and paste. You can turn off **Share clipboard** per VM.

- **Copy files and folders** with **File transfer** in the viewer menu. It works without networking or clipboard sharing and never overwrites existing files.
- **Resize the desktop** with **Match window size**. On Windows, right-click the viewer title bar for **Borderless fullscreen**. Hover at the top center to exit.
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
- **Mac hosts** run macOS guests with [Virtualization.framework](src/backend_mac/vz_vm.m). Windows and Ubuntu guests run on [QEMU with HVF](src/backend_mac/qemu_vm.m). The [Windows D3D12 driver](tools/gpu-umd) sends commands over [shared memory](tools/transport) to a [Metal worker](tools/gpu-worker-mac) on the Mac.
- The HTTP API and [MCP server](src/core/mcp_server.c) share one [operation catalog](src/core/api_operations.c).

**D3D12 test results** · Windows 11 ARM64 on an M5 Max · [Windows HLK](reports/HLK-PASS-LIST.md) · [vkd3d-proton](reports/VKD3D-PROTON-PASS-LIST.md)

</details>

## Community

Built by [James Stringer](https://www.linkedin.com/in/jamesstringerphotography/), author of [Easy-GPU-PV](https://github.com/jamesstringerparsec/Easy-GPU-PV). Thanks to [NanaBox](https://github.com/M2Team/NanaBox) for the HCS reference.

Share what you’re running on [Discord](https://discord.gg/gzKH2C3yzD). I welcome [pull requests](CONTRIBUTING.md), including AI-assisted work, as suggestions. I rarely review or merge them directly, but I credit contributions that shape a change.

[MIT](LICENSE) © 2026 James Stringer. The [Linux DRM module](tools/linux/asb_drm) is dual-licensed MIT or GPL-2.0. Bundled components retain their own licenses. See [third-party notices](THIRD-PARTY-NOTICES.md) and [QEMU source and build notes](vendor/qemu-ivshmem/README.md).

[![All-time downloads](https://img.shields.io/github/downloads/jamesstringer90/appsandbox/total?label=Downloads&color=4ea6f5)](https://github.com/jamesstringer90/appsandbox/releases)
