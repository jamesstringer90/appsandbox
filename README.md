[![Animated demo of Codex testing playback and saving a track in Windows 11, Ubuntu and macOS VMs on one Mac](docs/app-sandbox-demo.gif)](docs/app-sandbox-demo.mp4?raw=true)

<p align="center"><em>One Mac, three VMs. Codex tests the same build on Windows 11, Ubuntu and macOS.</em><br>
<a href="docs/app-sandbox-demo.mp4?raw=true">Download the demo with audio (MP4, 8.5 MB)</a></p>

<h1 align="center">
  <img src="docs/app-sandbox.svg" width="100%" alt="App Sandbox — A little space to try anything.">
</h1>

<p align="center">
  <strong>GPU-accelerated desktop VMs for Windows 11 and Apple silicon Macs.</strong><br>
  Give your build a clean machine. Give your agent its own mouse and keyboard.
</p>

<p align="center">
  <a href="https://github.com/jamesstringer90/appsandbox/releases/latest"><strong>Download App Sandbox ↓</strong></a> &nbsp;·&nbsp;
  <a href="https://appsandbox.io/">Try the interactive demo</a> &nbsp;·&nbsp;
  <a href="tools/headless-api/README.md">API &amp; MCP</a> &nbsp;·&nbsp;
  <a href="https://discord.gg/gzKH2C3yzD">Discord</a>
</p>

> [!TIP]
> **[December 2026 · v0.1.16](https://github.com/jamesstringer90/appsandbox/releases/tag/v0.1.16)**<br>
> Windows and Ubuntu VMs now support GPU acceleration, hardware video encoding and decoding, and HDR on Apple silicon. Select **App Sandbox Metal GPU** when creating a VM or editing a stopped one.

## What can I run?

App Sandbox is free and open source. Your computer and the guest desktop share one GPU.

| Guest | Windows 11 Home or Pro · x64 or ARM64 | macOS 27+ · Apple silicon |
| --- | --- | --- |
| **Windows 11** | DirectX 9–12, OpenGL, Vulkan, OpenCL | Direct3D 12, OpenGL, Vulkan |
| **Ubuntu 26.04 LTS** | OpenGL, Vulkan | OpenGL, Vulkan |
| **macOS 27** | — | Metal |

- **Windows hosts** use GPU paravirtualization (GPU-PV). Windows and Ubuntu guests support HDR and hardware video acceleration. With a compatible NVIDIA GPU, Windows guests can also use CUDA and DLSS.
- **Mac hosts** run ARM64 guests. The Metal GPU starts with a configurable 2 GiB budget. Direct3D 12 works with native ARM64 and emulated x64 Windows apps. Vulkan via Mesa’s Dozen driver is experimental.

Graphics features and [video codecs](https://github.com/jamesstringer90/appsandbox/releases/tag/v0.1.16) depend on your hardware and application.

## Start your first sandbox

1. **[Download and extract the ZIP](https://github.com/jamesstringer90/appsandbox/releases/latest)** for your host. On Mac, open `AppSandbox.app`. On Windows, run `AppSandbox.exe` as administrator and enable **Virtual Machine Platform** if prompted. Windows 11 Home works without a Pro upgrade or Hyper-V Manager.
2. Select **+ New Sandbox**. Pick a Windows 11 or Ubuntu 26.04 LTS Desktop ISO matching your host’s architecture. For macOS, App Sandbox fetches the restore image from Apple.
3. **Choose your GPU and set a password.** The form defaults to `user` / `test123`. Select **Create Sandbox** to install and boot the guest automatically.

<details>
<summary><strong>Already have a VM? Upgrade the guest components</strong></summary>

Save your work first. The Windows and macOS upgrade utilities restart the VM automatically.

1. Open the latest App Sandbox on your host and start the VM.
2. Copy the release ZIP into the guest. Choose the package matching the **guest** OS and architecture. For Windows on a Mac, use the **Windows ARM64** ZIP.
3. In the guest, extract the ZIP, open `vm-upgrade` and extract the ZIP inside it.
4. On Windows, run `appsandbox-upgrade.exe`, approve the prompt and press **Y**. On macOS, open **AppSandbox VM Upgrade.app**, select **Install and restart** and approve the prompt.

For **Ubuntu**, create a new VM to get the latest guest components.

</details>

## Give your agent its own desktop

Opening App Sandbox starts the local HTTP API and MCP server. [Connect your MCP client](tools/headless-api/README.md#mcp), then try this with a build on the desktop of a running VM named `dev`.

> Launch the build on the desktop in the dev VM. Make the window as narrow as possible and try to save a file. Show me a screenshot if any controls overlap. Leave the app open so I can reproduce it.

When the agent requests desktop control, the viewer shows its name, model and task in the upper right. Its cursor appears when it moves the mouse. SSH and screenshots alone leave the overlay hidden. Choose **Take control** to try it yourself, **Return control** to resume or **Stop agent** to cancel. You can also close the viewer or [run headless](tools/headless-api/README.md#start-appsandbox).

<details>
<summary><strong>Capture the guest desktop from Python</strong></summary>

With `dev` running, save this script alongside [asb.py](tools/headless-api/asb.py). It uses only the Python standard library.

```python
import base64
from pathlib import Path

import asb

status, capture = asb.connect().screenshot("dev")
if status != 200:
    raise RuntimeError(capture)
Path("desktop.png").write_bytes(base64.b64decode(capture["image"]["data"]))
```

[SDK examples](tools/headless-api/examples) · [Desktop input](tools/headless-api/README.md#desktop-input-and-user-control) · [SSH sessions](tools/headless-api/README.md#streaming-ssh-sessions)

</details>

## Everyday controls

The viewer supports stereo audio, keyboard shortcuts and two-way copy and paste. You can turn off **Share clipboard** per VM.

- **Copy files and folders** with **File transfer** in the viewer menu. It works without networking or clipboard sharing and never overwrites existing files.
- **Compare builds** on a Windows host. Shut down the VM, take a snapshot and boot a fresh branch from it for each build.
- **Resize the desktop** with **Match window size**. On supported GPU-accelerated Windows and Ubuntu VMs, the viewer follows your monitor up to 240 Hz on Windows hosts and 120 Hz on Macs. On Windows, right-click the viewer title bar for **Borderless fullscreen**. Hover at the top center to exit.
- **Use up to four gamepads** with rumble in Windows and Ubuntu VMs. Connect them to the host, click inside the viewer and press a face button on each controller to join.
- **Connect over SSH** through a local port, even without guest networking. Enable **SSH Server** during setup.

<details>
<summary><strong>Templates, disk space and Windows tips</strong></summary>

- [Build a template](tools/headless-api/README.md#templates-snapshots-and-branches) for Windows guests on either host or macOS guests on Mac.
- Grow the disk in **Edit** with the VM stopped and no snapshots or branches. Growth is permanent. The system volume expands on the next boot.
- On Windows hosts with nested virtualization, run Docker or Claude Cowork inside a Windows VM. For driver development, **Test Mode** enables test-signing inside the guest.
- Download [gpu-test.zip](https://github.com/jamesstringer90/appsandbox/releases/download/v0.1.2/gpu-test.zip) and run `gpu-test.exe` in a Windows guest on a Windows PC. Each rotating cube tests one graphics API. Game compatibility varies.
- For remote access to a Windows VM, try [Phaze](https://phaze.app).

</details>

## Under the hood

- On **Windows**, App Sandbox creates the VM and attaches its GPU through [HCS](src/backend_win/hcs_vm.c). [HCN](src/backend_win/hcn_network.c) manages networking. Ubuntu guests use [dxgkrnl, Mesa and the App Sandbox DRM driver](tools/linux) for graphics and display.
- **Mac hosts** run macOS guests with [Virtualization.framework](src/backend_mac/vz_vm.m). Windows and Ubuntu guests run on [QEMU with HVF](src/backend_mac/qemu_vm.m). The [Windows D3D12 driver](tools/gpu-umd) sends commands over [shared memory](tools/transport) to a [Metal worker](tools/gpu-worker-mac) on the Mac.
- The HTTP API and [MCP server](src/core/mcp_server.c) share one [operation catalog](src/core/api_operations.c).

**D3D12 test results** · Windows 11 ARM64 on an M5 Max · [Windows HLK](reports/HLK-PASS-LIST.md) · [vkd3d-proton](reports/VKD3D-PROTON-PASS-LIST.md)

## Community

Built by [James Stringer](https://www.linkedin.com/in/jamesstringerphotography/), author of [Easy-GPU-PV](https://github.com/jamesstringerparsec/Easy-GPU-PV). Thanks to [NanaBox](https://github.com/M2Team/NanaBox) for the HCS reference.

Share what you’re running on [Discord](https://discord.gg/gzKH2C3yzD). I welcome [pull requests](CONTRIBUTING.md), including AI-assisted work, as suggestions. I rarely review or merge them directly, but I credit contributions that shape a change.

[MIT](LICENSE) © 2026 James Stringer. The [Linux DRM module](tools/linux/asb_drm) is dual-licensed MIT or GPL-2.0. Bundled components retain their own licenses. See [third-party notices](THIRD-PARTY-NOTICES.md) and [QEMU source and build notes](vendor/qemu-ivshmem/README.md).

[![All-time downloads](https://img.shields.io/github/downloads/jamesstringer90/appsandbox/total?label=Downloads&color=4ea6f5)](https://github.com/jamesstringer90/appsandbox/releases)
