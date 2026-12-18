<img width="1028" height="446" alt="App Sandbox" src="https://github.com/user-attachments/assets/f66dcaff-201e-4cf5-8e23-bc480338f353" />


# App Sandbox

App Sandbox is a virtual machine app for Windows and macOS that's focused on performance and ease of use.

[![All-time downloads](https://img.shields.io/github/downloads/jamesstringer90/appsandbox/total?style=for-the-badge&label=All-time%20downloads)](https://github.com/jamesstringer90/appsandbox/releases) [![Discord](https://img.shields.io/badge/Discord-Join%20the%20community-5865F2?style=for-the-badge&logo=discord&logoColor=white)](https://discord.gg/gzKH2C3yzD)

Windows features:
- Works on Windows 11 Home or Pro, without Hyper-V
- Windows 11 or Ubuntu 26.04 LTS VM Support
- Zero touch install
- Copy and Paste
- 2 Channel Audio
- GPU Acceleration via Paravirtualization (GPU-PV) with support for DirectX 12, 11, 10, 9 (Windows only), OpenGL, Vulkan, CUDA, OpenCL
- When an NVIDIA GPU is shared, DLSS and CUDA is supported
- GPU Hardware Video Decoder/Encoder support
- HDR (Windows and Ubuntu 26.04 Guests)
- Up to four gamepads with rumble in Windows and Ubuntu VMs
- **Match window size** follows your display's refresh rate up to **240 Hz** in GPU-enabled Windows and Ubuntu VMs
- SSH via Hyper-V socket proxy (no network required)
- File Transfer
- [Attach USB storage to a VM](#usb-storage-on-windows)
- Snapshots
- Multiple resolution options as well as optional dynamic resolution, and fullscreen mode
- Host to client hot-key support
- Provision and boot with / without internet
- Supports running Claude Cowork and Docker inside the VM thanks to Nested Virtualization Support
- Local API, MCP server, and Python SDK

Mac features:
- macOS or Windows 11 ARM, or Ubuntu 26.04 ARM VM support
- Zero touch install
- Copy and Paste
- GPU Acceleration via Paravirtualization (GPU-PV) with support for DirectX 12 (Windows only), OpenGL, Vulkan, Metal (macOS only)
- GPU Hardware Video Decoder/Encoder support
- HDR (Windows and Ubuntu 26.04 Guests)
- Up to four gamepads with rumble in Windows and Ubuntu VMs
- 2 Channel Audio
- SSH via virtio-vsock (no network required)
- File Transfer
- Host to client hot-key support
- Multiple resolution options as well as optional dynamic resolution, and fullscreen mode
- **Match window size** follows your display's refresh rate up to **120 Hz** in GPU-enabled Windows and Ubuntu VMs
- Provision and boot with / without internet
- Local API, MCP server, and Python SDK

Requirements:
Windows 11 with an x64 Processor or macOS 27 or newer (M Series)

## About App Sandbox

App Sandbox creates and runs full desktop virtual machines — Windows 11, Ubuntu, and
macOS. It is free and open-source (MIT), distributed as prebuilt binaries (EV-signed on
Windows, Apple-Developer-signed on macOS) on its
[Releases](https://github.com/jamesstringer90/appsandbox/releases) page. Use the graphical
UI or automate it through the API, MCP server, or Python SDK. Pick an OS and an installer
image, and App Sandbox provisions the disk, runs an unattended install, and boots the
guest. You supply a Windows or Ubuntu ISO; macOS guests download their restore image
automatically. It runs on a Windows 11 (x64) PC or an Apple Silicon Mac, including laptops.

**Runs on Windows 11 Home, without Hyper-V.** On Windows, App Sandbox does not use Hyper-V
or Hyper-V Manager; it creates and runs VMs through the Windows Host Compute System (HCS)
and Host Compute Network (HCN) APIs, which require only the *Virtual Machine Platform*
feature. Hyper-V is limited to Windows 11 Pro and Enterprise, while Virtual Machine
Platform is available on Windows 11 Home, so a Windows 11 Pro license is not required.
Virtual Machine Platform is the same Windows feature WSL2 uses.

**What you can use it for:**
- A full Windows or Ubuntu **desktop** VM — a complete graphical OS with GPU acceleration
  (OpenGL, Vulkan, CUDA, DLSS, D3D) — for building and testing your own software on a clean install.
- Running a program in a VM, kept separate from your main OS and files.
- Developing and testing Windows drivers: a built-in **Test Mode** enables test-signing
  inside the guest, so the host's Secure Boot and boot configuration are left unchanged.
- Running a computer-use AI agent (such as Claude's computer use model) in its own VM. App
  Sandbox provides the desktop and the VM; the agent's own model loop runs inside the guest.
  Several agents can run at once, each in its own VM, on a single laptop or desktop.
- Creating GPU-accelerated (**GPU-PV**) VMs, from the GUI or the headless API.
- Scripting the VM lifecycle from code — create, snapshot, branch, SSH into, and delete
  GPU-accelerated VMs — with the Python SDK.

**API and MCP.** App Sandbox supports automation through a local HTTP API, MCP
server, and Python SDK on Windows and macOS, with the GUI or in headless mode.
See the [API, MCP, and Python SDK documentation](tools/headless-api/README.md)
for setup and usage.

**How it works:** this repo also aims to be a working example of creating full desktop VMs
programmatically with the Windows HCS/HCN APIs and Apple's Virtualization.framework. On
Windows, App Sandbox submits a hand-built HCS machine document to `computecore.dll` /
`computenetwork.dll` — the HCS/HCN layer that also underlies WSL2 and Windows Sandbox —
rather than going through Hyper-V Manager. GPU acceleration uses GPU paravirtualization
(GPU-PV) to share the host's installed GPU with the guest — the same WSL2 path, not a
dedicated passthrough (no VFIO/IOMMU, no second GPU). Windows guests get DirectX 12, 11, 10, 9, OpenGL,
Vulkan, CUDA, and OpenCL; Ubuntu guests the same minus DirectX; macOS guests Metal. A custom
**IddCx** indirect display driver and a virtual audio device carry the screen and sound, and
guest↔host clipboard, audio, input, and SSH run over **Hyper-V sockets**. Guest disks are
built by an in-repo tool with support for ext4, squashfs, qcow2, and VHDX. On macOS, App
Sandbox uses Apple's **Virtualization.framework** (`VZVirtualMachine`, `VZMacOSInstaller`)
over **virtio-vsock**. On Windows, Linux (Ubuntu) guests reach the GPU through a custom
DRM/KMS kernel module (`asb_drm`), Microsoft's WSL2 `dxgkrnl`, and a custom Mesa build. The
apps are native C / Objective-C with an HTML/JS UI (WebView2 on Windows, WKWebView on macOS).

Windows guests on macOS use **QEMU 11.1.3** with HVF acceleration, built from our
public [asb-qemu fork](https://github.com/jamesstringer90/asb-qemu/tree/asb-ivshmem-11.1.3).
It preserves our four ivshmem changes, including support on macOS and the optional
`x-device-id` override. QEMU, its libraries, and firmware ship inside the macOS app.
See the [QEMU build notes](vendor/qemu-ivshmem/README.md) for the pinned source and
rebuild instructions.

# Tips:
The default username is `user` and the default password is `test123`

**How to upgrade an existing VM**

1. [Download the latest App Sandbox](https://github.com/jamesstringer90/appsandbox/releases/latest) for your computer.
2. Extract and open the new version of App Sandbox, then launch your existing VM.
3. Copy the ZIP you downloaded and paste it into the VM. For a Windows VM on a Mac, use the **Windows ARM64 ZIP** from the same release instead.
4. Inside the VM, extract the ZIP, open `vm-upgrade` and extract the ZIP inside it. **Save your work before running the upgrader. The VM will restart automatically.**
   - **Windows** — Run `appsandbox-upgrade.exe`, approve the prompt and press **Y**.
   - **macOS** — Open `AppSandbox VM Upgrade.app`, click **Install and restart** and approve the prompt.

**Ubuntu** — Create a new VM to get the latest guest components, or ask Claude or Codex to help you update them manually in your existing VM.

[Windows] Enter fullscreen mode my right clicking the title bar and selecting borderless fullscreen mode.  To exit this mode hold your mouse up on the top of the screen for about 1 second, then you'll see an option to exit.

**Gamepads** — Connect your controllers to your computer, click inside the VM window and press a face button (A, B, X, Y or equivalent) on each controller to join.

When your VM is running and open, right clicking its title bar will show several options like transmit hotkeys, mute audio and match window size where your VM display dynamically resizes to your viewers size.

[Windows] Need a high performance remote desktop to remotely access your VM? [Phaze](https://phaze.app) works well  

[Windows] You can check if the GPU-PV driver setup is working by running gpu-test.exe inside your App Sandbox Windows VM, gpu-test.exe will show a box with 6 rotating cubes, each using a different rendering engine (D3D9, D3D10, D3D11, D3D12, OpenGL and Vulkan).  If one or more fail, they will not correctly show a rotating cube for that rendering API.  [gpu-test.zip](https://github.com/jamesstringer90/appsandbox/releases/download/v0.1.2/gpu-test.zip). Note: The rendering API succeeding means that the GPU-PV worked, but sometimes games or apps are coded in such a way that they will not detect the GPU-PV system correctly and still show an error.

## USB storage on Windows

After installing the guest, select **USB** in its row. Close any files on the
host, select the disk and confirm **Allow writes**. Attach it while the VM is
running, queue it for the next start in this app session, or opt in to automatic
attachment at every start. No additional driver or Windows feature is required.

The guest gets exclusive write access to the **whole physical disk**, including
hidden partitions. It appears as a SCSI disk and may have a different drive
letter. Only use trusted guests. VM snapshots cannot undo changes to this disk.

To return the disk, shut down the guest. To keep the VM running, first take the
disk offline in Windows Disk Management or unmount all its volumes in Linux.
Then select **USB → Disconnect**. Wait until the disk is back on the host before
unplugging it. **Remove assignment** only cancels future attachments.

Up to four USB storage disks can be attached per VM. Windows must support
taking the device offline. Boot, system, clustered and write-protected disks
are excluded from attachment. Other USB devices such as cameras are unsupported.
If attachment fails, check the log and close any open files. If the disk helper
was forcibly terminated, stop the VM before reconnecting the disk or restarting
the host.

## How to support the project

Show people on Reddit, Twitter, Youtube, Tiktok or your favorite forum how you use App Sandbox to do something cool.  Even if you just mention it's one of the tools in your workflow that would be super helpful, and will bring a lot of awareness to the project!  

## Sharing fixes and features

Thank you for sharing fixes and ideas! Pull requests, including AI-assisted changes
from your own fork, are welcome as suggestions. They are unlikely to be formally
reviewed or merged, but contributions that help shape a change will be credited.
See the [contribution guidelines](CONTRIBUTING.md) for details.

## License

AppSandbox is licensed under the [MIT License](LICENSE) — Copyright (c) 2026 James Stringer.

Guest drivers and bundled third-party components retain their own licenses,
including [asb-dxgkrnl](https://github.com/jamesstringer90/asb-dxgkrnl),
[asb-mesa](https://github.com/jamesstringer90/asb-mesa), and QEMU.
AppSandbox's Linux DRM module (`tools/linux/asb_drm/`) is dual-licensed MIT OR
GPL-2.0. See [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) for component
licenses and source links.

## Acknowledgements

Beyond my own experience building [Easy-GPU-PV](https://github.com/jamesstringerparsec/Easy-GPU-PV), I found [NanaBox](https://github.com/M2Team/NanaBox) to be a really helpful resource for understanding HCS.

## Author

[James Stringer](https://www.linkedin.com/in/jamesstringerphotography/) — author of [Easy-GPU-PV](https://github.com/jamesstringerparsec/Easy-GPU-PV).
