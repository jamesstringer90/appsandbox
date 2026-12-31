<h1 align="center"><img src="src/app_mac/Assets.xcassets/AppIcon.appiconset/icon_256x256.png" width="56" height="56" align="absmiddle" alt=""> App Sandbox</h1>

<p align="center">
  <strong>Local GPU-accelerated virtual machines for Windows 11 Home or Pro and Apple silicon Macs.</strong><br>
  <a href="https://discord.gg/gzKH2C3yzD"><img src="https://cdn.prod.website-files.com/6257adef93867e50d84d30e2/66e3d80db9971f10a9757c99_Symbol.svg" width="20" align="absmiddle" alt="">&nbsp;Discord</a> &nbsp;<a href="https://github.com/jamesstringer90/appsandbox/releases"><img align="absmiddle" alt="All-time downloads" src="https://img.shields.io/github/downloads/jamesstringer90/appsandbox/total?label=Downloads&amp;color=326fda&amp;cacheSeconds=300"></a> &nbsp; Free&nbsp;and&nbsp;open&nbsp;source&nbsp;·&nbsp;<a href="LICENSE">MIT&nbsp;license</a>
</p>

<p align="center">
  <a href="https://github.com/jamesstringer90/appsandbox/releases/download/v0.1.21/AppSandbox-0.1.21-win-x64.zip"><img src="docs/download-windows.svg" width="230" alt="Download for Windows x64"></a>
  <a href="https://github.com/jamesstringer90/appsandbox/releases/download/v0.1.21/AppSandbox-0.1.21-mac-arm64.zip"><img src="docs/download-mac.svg" width="230" alt="Download for Apple silicon"></a>
</p>

<p align="center">
  <a href="https://github.com/jamesstringer90/appsandbox/releases/download/v0.1.21/AppSandbox-0.1.21-win-arm64.zip">Windows on Arm</a> · <a href="https://github.com/jamesstringer90/appsandbox/releases">Release notes</a> &nbsp; <a href="#get-started">Get&nbsp;started</a>&nbsp;·&nbsp;<a href="#quick-tips">Quick&nbsp;tips</a>&nbsp;·&nbsp;<a href="#ai-driven-game-and-app-testing">AI&nbsp;testing</a>
</p>

[![Codex testing Orbit Studio across three VMs](docs/app-sandbox-demo.gif)](docs/app-sandbox-demo.mp4?raw=true)

## What can I do with App Sandbox?

- **Run a second desktop.** Download Windows 11 Home or Ubuntu directly in App Sandbox. Your VM keeps its apps and files between sessions.
- **Use your USB devices.** Connect a yubikey, controller or work with files on an external drive in a Windows or Ubuntu VM.
- **Join a call or talk to your AI agent** Share your microphone with one Windows, Ubuntu or macOS VM at a time.
- **Play games on Windows 11 Home.** Share one GPU without dedicated passthrough. Play DirectX 12 games with DLSS on compatible NVIDIA RTX hardware.
- **Keep your mouse and keyboard free.** Run ChatGPT Skydive inside a Windows VM if available, or connect Codex CLI or Claude Code from your computer over MCP.
- **Playtest while you work.** Let an agent play your game with a virtual controller while you edit.
- **Test in parallel.** Watch Windows and Ubuntu side by side in Swarm Manager on a PC or Mac. On Apple silicon, add a macOS VM too.

## Share your GPU across virtual machines on your PC or Mac

Play a Windows game in one VM and try Ubuntu in another while you keep working on your own desktop. Open either VM in a window or switch to fullscreen.

<p align="center">
  <picture>
    <source media="(max-width: 540px)" srcset="docs/gpu-sharing-mobile.png">
    <img src="docs/gpu-sharing.png" width="768" alt="Your desktop and two VMs share one physical GPU through the host graphics driver. The Windows 11 and Ubuntu VMs each have a virtual GPU.">
  </picture>
</p>

Create Windows 11 and Ubuntu VMs on either platform. Windows 11 Home uses **Virtual Machine Platform** and needs no Pro upgrade or second GPU. Macs also support [up to two macOS VMs](https://www.apple.com/legal/sla/docs/macOS27.pdf#page=2). You don’t need to enable the Hyper-V role or install Linux, Proxmox or QEMU separately.

### Gaming and 3D on Windows 11 Home or Pro

GPU paravirtualization (GPU-PV) shares your NVIDIA, AMD or Intel GPU and its installed driver with your VMs.

<p align="center"><img src="docs/windows-gpu.png" width="570" alt="Choosing an NVIDIA GeForce RTX 5080 in New Sandbox on Windows"></p>

- **Gaming** — Play fullscreen, turn on HDR and connect up to four gamepads with rumble. With **Match window size** enabled, the Windows viewer requests the host monitor's refresh rate, including fractional rates, for compatible Windows GPU-PV guests.
- **Upscaling** — NVIDIA DLSS, AMD FSR and Intel XeSS in supported games.
- **3D graphics** — DirectX (D3D9, D3D10, D3D11, D3D12) in Windows, plus Vulkan and OpenGL in Windows and Ubuntu.
- **Compute and video** — NVIDIA CUDA, OpenCL and hardware video encoding and decoding.
- **GPU monitoring** — Run `nvidia-smi` in an x64 Windows VM when the host NVIDIA driver includes it.

### GPU acceleration on Apple silicon

Run GPU-accelerated apps and enjoy a smooth desktop at up to **120 Hz** in Windows 11 and Ubuntu VMs. Our custom **App Sandbox Metal GPU** driver lets them share your Mac’s GPU.

<p align="center"><img src="docs/metal-gpu.png" width="570" alt="App Sandbox Metal GPU selected in New Sandbox on Mac"></p>

- **Display and input** — Fullscreen, HDR and up to four gamepads with rumble in Windows and Ubuntu.
- **3D graphics** — D3D12 and D3D11 in Windows, plus OpenGL and Vulkan in Windows and Ubuntu.
- **macOS VMs** — Metal graphics with Apple’s built-in virtual GPU.
- **Video** — Hardware encoding and decoding in macOS, Windows and Ubuntu VMs.

## Get started

- **Windows 11 Home or Pro** — Extract the ZIP, run **AppSandbox.exe** as administrator and enable **Virtual Machine Platform** if prompted.
- **macOS 27+ on Apple silicon** — Extract the ZIP and open **AppSandbox.app**.

<p align="center"><img src="docs/app-sandbox-list.png" width="720" alt="App Sandbox on Mac with Windows, Ubuntu and macOS running"></p>

### Create a virtual machine

Click **New Sandbox**, choose an OS and name your VM. Leave **Download automatically** selected and click **Create Sandbox**. App Sandbox downloads the right image for your computer, installs the OS and starts the VM.

<p align="center"><img src="docs/new-sandbox.png" width="640" alt="New Sandbox with Windows 11, Ubuntu and macOS on a Mac"></p>

App Sandbox automatically downloads **Windows 11 Home**, **Ubuntu 26.04 LTS Desktop** and, on Apple silicon, **macOS 27** from Apple. 

> **Default VM login** — Username `user` · Password `test123`<br>
> You can change both under **Guest access** during setup.

## Quick tips

Use the **viewer toolbar** at the top of the VM window. If a control doesn't fit, open **Window options**. In fullscreen, move the pointer to the top edge on Windows or use the menu bar on Mac.

- **Share microphone** lets you choose an input for calls, recording or dictation. Sharing is off by default. It pauses when you switch away unless you enable background sharing.
- **USB devices** lets you connect up to 12 supported devices per Windows or Ubuntu VM without a restart. A drive and all its partitions go to one VM at a time. Choose **Eject and disconnect** and wait for the drive to return to the host before stopping the VM.
- **File transfer** copies files and folders in either direction without networking or clipboard sharing. It never overwrites existing files.
- **Match window size** adjusts the resolution of a Windows or Ubuntu VM as you resize it. For custom aspect ratios and monitor refresh matching on Windows GPU-PV, update both the guest display driver and display helper. With older components the viewer uses the existing display modes and refresh limits. **Transmit Keyboard Hotkeys** sends shortcuts to the guest. Use **Send Ctrl+Alt+Del** for the Windows security screen.

USB passthrough is unavailable in macOS VMs and excludes hubs and network adapters.

**Using a gamepad?** Connect it to your computer, click inside a Windows or Ubuntu VM and press a face button (A, B, X, Y or equivalent). Repeat for up to four controllers.

<details>
<summary><strong>Upgrade an App Sandbox VM</strong></summary>

**Windows and macOS VMs** — Run VM Upgrade for microphone support and, on Windows, USB controls and safe eject. Save your work first. The upgrade restarts the VM automatically.

1. [Download App Sandbox](https://github.com/jamesstringer90/appsandbox/releases/tag/v0.1.21) for your computer. Extract it, open the new version and start your VM.
2. Copy the downloaded ZIP into the VM. **For a Windows VM on a Mac**, use the **Windows Arm64 ZIP** from the same release instead.
3. Inside the VM, extract the ZIP, open `vm-upgrade` and extract the ZIP inside.
4. Run the upgrader inside the VM.
   - **Windows** — Run `appsandbox-upgrade.exe`, approve the prompt and press **Y** to install.
   - **macOS** — Open `AppSandbox VM Upgrade.app`, click **Install and restart** and approve the prompt.

**Ubuntu VMs** — Create a new VM for microphone sharing, USB controls, safe eject and the latest display and video fixes.

</details>

<details>
<summary><strong>Test GPU acceleration on Windows</strong></summary>

On a Windows PC, download [gpu-test.zip](https://github.com/jamesstringer90/appsandbox/releases/download/v0.1.2/gpu-test.zip), extract it inside your Windows VM and run `gpu-test.exe`.

Look for **six rotating cubes**, one each for D3D9, D3D10, D3D11, D3D12, OpenGL and Vulkan. A missing or incorrectly rendered cube points to a problem with that graphics API. Individual games can still have compatibility issues even if all six pass.

</details>

<details>
<summary><strong>Connect over SSH or remote desktop</strong></summary>

- **SSH** — When creating the VM, select **SSH server**, then **Deploy SSH key**. This lets your AI agent [run commands over SSH](tools/headless-api/README.md#ssh-and-key-deployment) without a password prompt, even with guest networking disabled.
- **Remote desktop** — For remote access to a Windows VM, try [Phaze](https://phaze.app).

</details>

<details>
<summary><strong>Templates, disk space and Windows tools</strong></summary>

- [Build a template](tools/headless-api/README.md#templates-snapshots-and-branches) for Windows guests on either host or macOS guests on Mac.
- Grow the disk in **Edit** with the VM stopped and no snapshots or branches. Growth is permanent. The system volume expands on the next boot.
- On Windows hosts with nested virtualization, run Docker or Claude Cowork inside a Windows VM. For driver development, **Test Mode** enables test-signing inside the guest.

</details>

## AI-driven game and app testing

Give your test build its own VM. Your agent can click, type and take screenshots with the viewer closed. Open it to watch live or step in when a test gets stuck.

### Set up computer use

**From the host**, open **MCP online** in App Sandbox. Choose [Codex CLI, Claude Code, ChatGPT desktop or another MCP client](tools/headless-api/README.md#mcp) and follow the connection steps. Start a new chat and try this first.

> Use App Sandbox MCP to list my VMs. In my running Windows test VM, open Calculator, calculate 37 × 12 and show me a screenshot of the result. Return control when you finish.

<p align="center"><a href="tools/headless-api/README.md#mcp"><img src="docs/connect-mcp.png" width="570" alt="Connect an AI client to App Sandbox using the local MCP URL"></a></p>

**For ChatGPT Skydive**, install and sign in to ChatGPT inside the Windows VM. If Skydive is available there, start it in that window. Its clicks and typing stay on the guest desktop while you work on your own PC. This path uses the copy of ChatGPT in the VM and needs no host MCP connection.

### Playtest a Windows game while you build

[Transfer the build](tools/headless-api/README.md#file-transfers) to a Windows VM. For example, export your Godot project for Windows and copy the entire export folder. Start the game in the guest or let your agent launch it over [SSH](tools/headless-api/README.md#streaming-ssh-sessions) if you enabled it during setup. Give the agent a save point and a specific failure to look for.

> Use App Sandbox MCP and a [virtual Xbox controller](tools/headless-api/README.md#virtual-gamepads) to test the gate in my DirectX 12 build. Load the courtyard save before each run. Approach straight on, along the left wall and jumping from the right. Check that the gate opens once and the player stays on the floor. If a route fails, repeat it and send me the steps and a screenshot.

[![Illustrated playtest with a Windows game in a VM beside the developer’s level editor](docs/game-playtest.jpg)](docs/game-playtest.jpg)

After a fix, run the same routes again. To test multiplayer, put two VMs in the same match. Open the gate on one client and check that the other player can walk through it, even after reconnecting.

### Test one app across operating systems

Use one VM per agent. On a Windows PC, test Windows and Ubuntu side by side. On an Apple silicon Mac with macOS 27 or later, add a macOS VM. Give each guest the matching installer for its OS and CPU architecture.

> Test the same commit in the Windows, Ubuntu and macOS VMs in parallel. Open the sample project, change the material to coral, save and reopen it. Send me one screenshot per OS and the first step that failed on each desktop.

**Automate desktop QA after each commit.** In a local software factory, your CI runner can use the [Python SDK or HTTP API](tools/headless-api/README.md#run-a-test-across-vms) to start the VMs, transfer each build and collect screenshots and logs. Keep the commit ID with each result so you can reproduce a failure.

**Compare two builds.** Put the original and recompiled builds in separate Windows VMs. Use your replay tools to pause both at the same checkpoint. Capture [native-resolution PNGs](tools/headless-api/README.md#viewers-and-screenshots) and compare the lighting, textures or layout.

**Test voice input.** Open the viewer and leave live microphone sharing off. Use MCP or the HTTP API to play up to 60 seconds of prerecorded audio through the VM’s microphone. Repeat the same dictation in both builds and compare the transcripts. Only the viewer can enable live microphone sharing.

### App Sandbox Swarm Manager

For an AI agent swarm, use your AI client to assign one agent to each VM and handle retries. Open [Swarm Manager](tools/headless-api/README.md#swarm-manager) in the desktop app to watch all your VMs in one window or full screen on a second monitor. Minimize it to keep the tests running out of sight.

[![Swarm Manager demo showing three agents working in parallel on a headphone design in Windows 11, Ubuntu and macOS](docs/swarm-second-display.webp)](docs/swarm-second-display.webp)

Use **Start VMs** to launch several desktops together. Choose a grid or give one desktop more room and stack the others beside it. Drag a VM’s title onto another pane to swap them. Each pane has its own controls for audio, microphone, clipboard and file transfer. Windows and Ubuntu panes also have **USB devices**.

Choose **Enlarge viewer** on one VM and [**Take control**](tools/headless-api/README.md#desktop-input-and-user-control) to try a step yourself. **Return control** hands input back to the agent. **Show all viewers** restores the layout. The other VMs keep working throughout.

<details>
<summary><strong>Example with eight Windows VMs</strong></summary>

[![Swarm Manager showing eight agents building different 3D models for a space scene across eight Windows 11 VMs](docs/swarm-windows.gif)](tools/headless-api/README.md#swarm-manager)

> Use App Sandbox MCP to open Swarm Manager. Assign one subagent per VM to build a different Blender model for a space scene. Export each model as a GLB file.

</details>

## Guides

[API & Python SDK](tools/headless-api/README.md) · [MCP tools](tools/headless-api/README.md#mcp-tools) · [File transfers](tools/headless-api/README.md#file-transfers) · [SSH](tools/headless-api/README.md#streaming-ssh-sessions) · [Snapshots](tools/headless-api/README.md#templates-snapshots-and-branches) · [All releases](https://github.com/jamesstringer90/appsandbox/releases)

<details>
<summary><strong>Technical deep dive · Why App Sandbox?</strong></summary>

**Free and [MIT-licensed](LICENSE).** [James Stringer](https://www.linkedin.com/in/jamesstringerphotography/), creator of [Easy-GPU-PV](https://github.com/jamesstringer90/Easy-GPU-PV) (5,000+ GitHub stars), has shipped [20+ App Sandbox releases](https://github.com/jamesstringer90/appsandbox/releases).

**Signed downloads.** App Sandbox LLC ships [EV-signed Windows binaries](tools/sign/SIGNING.md) for x64 and Arm64 with Microsoft-signed driver catalogs. The [Mac app](tools/sign/SIGNING_MAC.md) is signed with Developer ID and notarized by Apple.

**Windows 11 Home or Pro.** Run multiple VMs through [Host Compute System](src/backend_win/hcs_vm.c) and Virtual Machine Platform. Home users don’t need the [Hyper-V role](https://learn.microsoft.com/en-us/windows-server/virtualization/hyper-v/get-started/install-hyper-v) or a Pro upgrade.

**Games and 3D apps on Windows.** [GPU-PV](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/gpu-paravirtualization) shares your GPU with VMs while you keep using your PC. Windows 11 guests support D3D12, D3D11, Vulkan, OpenGL, HDR, monitor refresh matching and up to [four controllers with rumble](src/core/gamepad.h). [VirtualBox 7.2](https://docs.oracle.com/en/virtualization/virtualbox/7.2/user/guestadditions.html) lists Direct3D 11.0 or 11.1 for those guests. Game compatibility varies.

**Cross-platform testing on Mac.** Run [macOS](src/backend_mac/vz_vm.m), [Windows and Ubuntu](src/backend_mac/qemu_vm.m) side by side on Apple silicon. Our [Windows driver](tools/gpu-umd) sends D3D12 and D3D11 commands to [Metal](tools/gpu-worker-mac). [Parallels Desktop 27](https://www.parallels.com/blogs/parallels-desktop-power-user-tips/) lists up to DirectX 11.1 for Windows 11 on Arm.

**Persistent desktops.** [Windows Sandbox](https://learn.microsoft.com/en-us/windows/security/application-security/application-isolation/windows-sandbox/) discards changes on close. App Sandbox keeps each VM’s disk. On Windows hosts, [branch a snapshot](src/backend_win/snapshot.c) to test changes without copying the entire disk.

**Full MCP support and headless automation.** The built-in [MCP server](src/core/mcp_server.c) exposes the [HTTP API’s VM operations](src/core/api_operations.c). Create VMs, transfer files and run commands over SSH from your AI client or the [Python SDK](tools/headless-api/asb.py). Both work in [headless mode](tools/headless-api/README.md#start-appsandbox).

**Automate setup and USB testing.** Omit `imagePath` in `vm_create` to download Windows 11 Home or Ubuntu automatically. Check `host_status` for cached images. Use `usb_status`, `usb_connect` and `usb_disconnect` to test how your app handles a device arriving and leaving.

**AI computer use in parallel.** Give each AI agent its own desktop. Agents can take screenshots and send mouse and keyboard input with viewers closed. Watch them in [Swarm Manager](tools/headless-api/README.md#swarm-manager) or [take over one VM](tools/headless-api/README.md#desktop-input-and-user-control) while the others keep working.

**D3D12 test results** · Windows 11 ARM64 on an M5 Max · [Windows HLK](reports/HLK-PASS-LIST.md) · [vkd3d-proton](reports/VKD3D-PROTON-PASS-LIST.md)

</details>

## Community

Thanks to [NanaBox](https://github.com/M2Team/NanaBox) for the HCS reference.

[Join App Sandbox on Discord](https://discord.gg/gzKH2C3yzD)

I welcome [pull requests](CONTRIBUTING.md), including AI-assisted work, as suggestions. I rarely review or merge them directly, but I credit contributions that shape a change.

[MIT](LICENSE) © 2026 [James Stringer](https://www.linkedin.com/in/jamesstringerphotography/). The [Linux DRM module](tools/linux/asb_drm) is dual-licensed MIT or GPL-2.0. Bundled components retain their own licenses. See [third-party notices](THIRD-PARTY-NOTICES.md) and [QEMU source and build notes](vendor/qemu-ivshmem/README.md).
