# Third-Party Notices

AppSandbox is licensed under the MIT License (see [LICENSE](LICENSE)). That MIT
grant covers **only AppSandbox's own source code**. Bundled and downloaded
third-party components retain their own licenses and copyrights; AppSandbox's
MIT License does not replace those terms. Per-file license notices govern the
corresponding source files.

To find the sources for a particular build, open the matching version under
[AppSandbox releases](https://github.com/jamesstringer90/appsandbox/releases)
and download its source archive. File paths below are relative to that archive.
The release packages include this index and selected license texts in
`resources/THIRD-PARTY-NOTICES.txt` on Windows and
`AppSandbox.app/Contents/Resources/THIRD-PARTY-NOTICES.txt` on macOS.
The index covers both platforms, including components fetched during VM creation.

---

## asb-dxgkrnl — Linux guest GPU driver

- **License:** GNU General Public License, version 2 (`SPDX: GPL-2.0`).
  A verbatim copy of the license text is provided at
  [`tools/linux/dxgkrnl/COPYING`](tools/linux/dxgkrnl/COPYING).
- **Copyright:** Copyright (c) Microsoft Corporation.
- **Source:** [asb-dxgkrnl, 2026-12-12](https://github.com/jamesstringer90/asb-dxgkrnl/tree/afca5ac974e173f70b0ccdac5504928aa78c8bbc),
  based on [Microsoft's WSL2 kernel](https://github.com/microsoft/WSL2-Linux-Kernel/tree/a989171929bed4ea681be8d77333845ce1c1732a).
  The user-space interface header `d3dkmthk.h` carries the
  [Linux syscall exception](https://github.com/torvalds/linux/blob/master/LICENSES/exceptions/Linux-syscall-note).
  Linux guest provisioning downloads the source version selected by
  [`src/core/linux_deps.h`](src/core/linux_deps.h) and builds it in the guest.
  Source files carry their own GPL-2.0 notices; this driver is not relicensed
  under AppSandbox's MIT License.

## tools/iso-patch/engine/xz/ — XZ Embedded decoder

- **License:** BSD Zero Clause License (`SPDX: 0BSD`).
- **Copyright:** Lasse Collin and the XZ Embedded contributors.
- An embedded XZ/LZMA decompressor. Every file carries its own
  `SPDX-License-Identifier: 0BSD` header. 0BSD is a public-domain-equivalent,
  MIT-compatible permissive license.

## vendor/mesa-d3d12/ — AppSandbox Mesa D3D12 build

- **License:** MIT License (the Mesa project's overall license; some bundled
  components are under other compatible permissive licenses, e.g. the SGI Free
  Software License B). The headline MIT license text is shipped at
  [`vendor/mesa-d3d12/MESA-LICENSE.txt`](vendor/mesa-d3d12/MESA-LICENSE.txt);
  the full per-component listing is at <https://docs.mesa3d.org/license.html>.
- **Copyright:** Mesa contributors include Brian Paul, Microsoft Corporation,
  Advanced Micro Devices, Inc., VMware, Inc., Thomas Balling Sørensen, Orasanu
  Lucian, Younes Manton and Felix Kuehling. See the individual source files
  and the [Mesa license directory](https://github.com/jamesstringer90/asb-mesa/tree/2026-12-27/licenses).
- **Source:** [asb-mesa, 2026-12-27](https://github.com/jamesstringer90/asb-mesa/tree/2026-12-27),
  based on Mesa 26.2.6 with AppSandbox D3D12 display integration. The source
  revision and archive checksum are recorded in
  [`vendor/mesa-d3d12/source-version.json`](vendor/mesa-d3d12/source-version.json).
  The prebuilt archive is cached under `vendor/mesa-d3d12/prebuilt/` or downloaded
  from the release selected by [`src/core/linux_deps.h`](src/core/linux_deps.h).
  LLVM is an external guest package dependency, not bundled in that archive.
  The Windows OpenGL and Vulkan build uses [asb-mesa, 2026-12-14](https://github.com/jamesstringer90/asb-mesa/tree/2026-12-14). Its source pin is in
  [the Windows Mesa manifest](tools/win-mesa-gl/source-version.json).
  The [Ubuntu ARM64 manifest](vendor/mesa-d3d12/prebuilt/ubuntu-26.04-arm64/source-version.json)
  identifies the separate ARM64 archive.
- The Windows graphics package also includes [zlib 1.3.1](https://github.com/madler/zlib/tree/v1.3.1)
  by Jean-loup Gailly and Mark Adler under the [zlib license](https://zlib.net/zlib_license.html)
  and Microsoft's Windows SDK DXIL validator (`dxil.dll`).

## Direct3D guest drivers and shader tools

- The Ubuntu ARM64 driver for Mac hosts comes from
  [asb-d3d12-ubuntu-umd](https://github.com/jamesstringer90/asb-d3d12-ubuntu-umd/tree/608d0cda081074912a1b3f55666d9e8884f397f4).
  The [driver manifest](vendor/d3d12-ubuntu-umd/prebuilt/ubuntu-26.04-arm64/source-version.json)
  identifies the AppSandbox sources and binary hashes. Its `libdxcore.so`
  incorporates [Microsoft libdxg](https://github.com/microsoft/libdxg/tree/5c28ebb4ead460c23ec5e87decb7d1af7285bb59)
  with [AppSandbox changes](https://github.com/jamesstringer90/asb-d3d12-ubuntu-umd/blob/608d0cda081074912a1b3f55666d9e8884f397f4/linux-dxg.patch).
  Copyright (c) Microsoft Corporation. The MIT license is embedded in the library.
- The Windows ARM64 package includes x64 and ARM64 compiler DLLs from
  [Microsoft.Direct3D.DXC 1.10.2605.37-preview](https://www.nuget.org/packages/Microsoft.Direct3D.DXC/1.10.2605.37-preview).
  The Ubuntu ARM64 package includes `libdxcompiler.so` built from
  [DirectX Shader Compiler](https://github.com/microsoft/DirectXShaderCompiler/tree/01b62ad47db7dee3dd33f90e7339cf9e860b3f93).
  See the [LLVM release license and component terms](vendor/dxilconv/LICENSE.TXT)
  and [additional notices](https://github.com/microsoft/DirectXShaderCompiler/blob/01b62ad47db7dee3dd33f90e7339cf9e860b3f93/ThirdPartyNotices.txt).
  The [DXBC converter declaration](vendor/dxilconv/SOURCE.md) comes from the same project.
- The Windows and Ubuntu ARM64 drivers compile the
  [DirectStorage GDeflate shaders](vendor/microsoft-gdeflate/).
  Copyright (c) 2020, 2021, 2022 NVIDIA CORPORATION & AFFILIATES.
  Copyright (c) Microsoft Corporation. All rights reserved.
  [Apache License 2.0](vendor/microsoft-gdeflate/LICENSE).
- Ubuntu provisioning downloads Microsoft Direct3D Linux and, on Windows hosts,
  Microsoft DXCore Linux from Microsoft's WSL package feed. The
  [download code](tools/iso-patch/prefetch_wsl_deps.c) records the package versions.
  These Microsoft binaries have separate terms from the open-source drivers above.

## Metal GPU support on Mac hosts

- [Microsoft DirectX-Headers](vendor/microsoft-DirectX-Headers/).
  Copyright (c) Microsoft Corporation. [MIT license](vendor/microsoft-DirectX-Headers/LICENSE).
- [xxHash 0.8.1](https://github.com/Cyan4973/xxHash/tree/35b0373c697b5f160d3db26b1cbb45a0d5ba788c).
  Copyright (c) 2012-2020 Yann Collet. [BSD 2-Clause](vendor/xxhash-v0.8.1/LICENSE).
- [Apple Metal Shader Converter](https://developer.apple.com/metal/shader-converter/).
  The dynamic library is distributed under [Apple's license](vendor/metal-shader-converter/License.rtf).
  The converter and runtime headers use Apache License 2.0. The Mac app includes
  Apple's license, both header licenses and acknowledgments in
  `Contents/Resources/metal-gpu/`.

## tools/vdd/ThirdParty/wdf/ — Microsoft Windows Driver Framework (WDF)

- **License:** Microsoft Software License Terms for the Windows Driver Kit
  (redistributable SDK headers). See
  <https://learn.microsoft.com/en-us/legal/windows-sdk/>.
- **Copyright:** Copyright (c) Microsoft Corporation.

## vendor/webview2/ — Microsoft Edge WebView2 SDK

- **License:** Microsoft Software License Terms — Microsoft Edge WebView2 SDK
  (redistributable). See
  <https://learn.microsoft.com/en-us/microsoft-edge/webview2/>.
- **Copyright:** Copyright (c) Microsoft Corporation.

## vendor/devcon/devcon.exe — Microsoft DevCon utility

- **License:** Microsoft Software License Terms for the Windows Driver Kit
  (WDK).
- **Copyright:** Copyright (c) Microsoft Corporation.

## vendor/qemu-ivshmem/ — QEMU + its runtime dependencies (bundled macOS VMM)

- **License:** QEMU — GNU General Public License, version 2 (`SPDX: GPL-2.0`);
  GLib and gettext/libintl — GNU Lesser General Public License, version 2.1
  (`SPDX: LGPL-2.1-or-later`); PCRE2 — BSD-3-Clause WITH PCRE2-exception, with
  separate BSD terms for JIT support. EDK2/TianoCore guest UEFI
  firmware — BSD-2-Clause-Patent (`SPDX: BSD-2-Clause-Patent`).
- **Copyright:** the QEMU, GLib, GNU gettext, PCRE2 (University of Cambridge,
  Philip Hazel, Zoltan Herczeg and other contributors),
  and TianoCore/EDK2 contributors.
- **Source:** [asb-qemu, 2026-12-27](https://github.com/jamesstringer90/asb-qemu/tree/2026-12-27).
  The exact revision and runtime dependency versions are recorded in
  [`vendor/qemu-ivshmem/dist/VERSIONS.txt`](vendor/qemu-ivshmem/dist/VERSIONS.txt).
- The macOS host runs Windows and Ubuntu guests on a vendored, patched build of **QEMU
  11.1.3** (ivshmem-plain on HVF) together with its GLib / gettext / PCRE2
  runtime and the EDK2 UEFI firmware, embedded under
  `AppSandbox.app/Contents/Resources/qemu/`. QEMU runs as a separate process
  (aggregated with, not linked into, the app). Its bundled `vmnet-io` networking
  helper incorporates `libvhost-user` (GPL-2.0-or-later), runs as a separate process,
  and is built from the same QEMU revision. QEMU dynamically links GLib, which
  uses GNU gettext's libintl. The Mac app includes the
  [component notices](vendor/qemu-ivshmem/LICENSES/NOTICE.md) and
  [written source offer](vendor/qemu-ivshmem/WRITTEN_OFFER.txt) as
  `LICENSES/NOTICE.md` and `WRITTEN_OFFER.txt` under `Contents/Resources/qemu/`.
  The script `vendor/qemu-ivshmem/fetch-sources.sh` retrieves the source tarballs.

## vendor/virtio-win/ — NetKVM and VirtIO SCSI guest drivers

- **License:** BSD 3-Clause (`SPDX: BSD-3-Clause`). License text:
  [`vendor/virtio-win/virtio-win_license.txt`](vendor/virtio-win/virtio-win_license.txt).
- **Copyright:** Copyright (c) Red Hat, Inc. and the virtio-win contributors.
- `vendor/virtio-win/netkvm-arm64.zip` is the unmodified, WHQL-signed ARM64
  NetKVM virtio-net guest driver, JIT-staged into a Mac-hosted Windows guest for
  NAT networking. Redistributed unmodified; the license text is staged alongside
  the driver in the guest.
- `vendor/virtio-win/vioscsi-arm64-0.1.302.zip` contains the unmodified,
  Microsoft-signed ARM64 VirtIO SCSI guest driver from Fedora's
  `virtio-win-0.1.302-1` release. It is JIT-staged into Mac-hosted Windows guests
  configured for VirtIO SCSI storage. The archive includes the upstream license
  text and a `source.json` provenance record; the license text is staged alongside
  the driver in the guest.

---

## AppSandbox's own Linux kernel module (not third-party)

`tools/linux/asb_drm/` is **AppSandbox's own** code, intentionally dual-licensed
under **MIT OR GPL-2.0** (`SPDX-License-Identifier: (GPL-2.0 OR MIT)`) and
declaring `MODULE_LICENSE("Dual MIT/GPL")`. The dual license lets the module
resolve GPL-only kernel symbols (`EXPORT_SYMBOL_GPL` DRM/KMS helpers) when it is
built into or loaded by the Linux kernel, while keeping the source available
under MIT for everyone else. It is listed here only for clarity — it is covered
by AppSandbox's own copyright, not a third party's.
