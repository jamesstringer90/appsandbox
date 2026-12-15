

A fork of [jamesstringer90/appsandbox](https://github.com/jamesstringer90/appsandbox), a
virtual machine app for Windows and macOS. See the upstream project for what App Sandbox
is and how to use it. This page covers only what the fork adds, all for Windows hosts.

Builds are on this fork's [Releases](https://github.com/atrobp/appsandbox/releases) page.
Unzip one anywhere and run `AppSandbox.exe`; it needs no installer.

## What this fork adds

- **Your own answer file.** Install a Windows VM with your own `autounattend.xml` instead
  of the generated one.
- **A data folder you choose** instead of `C:\ProgramData\AppSandbox`.
- **Setups.** Keep several data folders, each with its own VM list, and switch between them.
- **Builds and releases from GitHub Actions.**

Existing VMs and the old `C:\ProgramData\AppSandbox` data are left as they are.

## Custom answer file

![New Sandbox dialog with the Answer File field](assets/answer-file.png)

By default App Sandbox writes its own answer file for a Windows guest. To use your own
`autounattend.xml`, pick it in **Answer File** in the New Sandbox dialog (or pass
`unattendPath` to the API's `vm_create`). It works when the VM is built from a Windows ISO,
not from a template, and it cannot be used to build a template.

App Sandbox applies the image to the virtual disk itself, so your file is staged as
`C:\Windows\Panther\unattend.xml`. Windows Setup then runs its `specialize` and
`oobeSystem` passes, and ignores any `windowsPE` pass (disk partitioning, image
selection). Your file must create the user account. You can leave Username/Password blank,
or fill them in with the same account so SSH logins use it. The App Sandbox guest agent and
drivers are still installed from `SetupComplete.cmd`.

## Data folder

App Sandbox keeps its data (VM list `vms.cfg`, templates, SSH key, `host.json`, logs,
WebView2 profiles and, by default, new VM disks) in a folder you choose. It asks on first
launch, again if that folder goes missing, and whenever you start it with:

```
AppSandbox.exe --choose-data-dir
```

The choice is stored in `HKLM\SOFTWARE\AppSandbox\DataDirectory`, which the headless
daemon and the Python SDK also read. When you switch folders, App Sandbox offers to copy
the VM list and SSH key. VM disks stay where they are.

## Setups

![Setups dialog listing three data folders](assets/setups.png)

You can keep several data folders side by side, each with a name and its own VM list, for
example "Working" and "Fresh". The **Setup** button next to **+ New Sandbox** shows the one
in use and lists the others with what each holds ("3 VMs: Dev, Test, Gaming" or "Empty").
From there you can:

- add a setup (an empty folder starts fresh),
- switch to another one (stop all VMs first; App Sandbox restarts),
- remove one from the list, which never deletes files.

The list is stored under `HKLM\SOFTWARE\AppSandbox\Setups`.

A suggested layout:

```
D:\AppSandbox\
  App\            AppSandbox.exe and its files
  Setups\
    Working\      a data folder: vms.cfg, SSH key, logs and VM disks
    Fresh\
  ISOs\           Windows and Ubuntu installer images
  AnswerFiles\    your autounattend.xml files
```

By default a new VM's disk goes into the active setup folder. If you pick another
**HDD Location**, for example a faster or bigger drive, App Sandbox creates a subfolder named
after the VM there (`E:\VMs\Gaming\`). Deleting a VM removes only that subfolder.

## Building and releasing

The **App Sandbox Windows Build** workflow (`.github/workflows/main.yml`) builds the Windows
app on every push to `main`, and whenever you run it by hand. It uploads the build as an
artifact. To publish a release:

1. Open **Actions**, pick **App Sandbox Windows Build** and choose **Run workflow**.
2. Pick the branch and enter a **release_tag**, for example `v0.1.15-custom.2`.

The workflow builds the app, zips `bin\Release` as `AppSandbox-<tag>-win-x64.zip` and
publishes it as a pre-release on the Releases page.

## License

App Sandbox is licensed under the [MIT License](LICENSE), Copyright (c) 2026 James Stringer.
This fork's changes are under the same license.

Guest drivers and bundled third-party components keep their own licenses, including
[asb-dxgkrnl](https://github.com/jamesstringer90/asb-dxgkrnl),
[asb-mesa](https://github.com/jamesstringer90/asb-mesa) and QEMU. The Linux DRM module
(`tools/linux/asb_drm/`) is dual-licensed MIT OR GPL-2.0. See
[THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) for component licenses and source links.
