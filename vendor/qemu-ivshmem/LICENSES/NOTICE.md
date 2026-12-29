# Third-party software notices — bundled QEMU + dependencies

AppSandbox bundles the following third-party components under
`AppSandbox.app/Contents/Resources/qemu/`. Full license texts are in this folder.
See `../VERSIONS.txt` in the app or `../dist/VERSIONS.txt` in the source tree.

## QEMU — GPL-2.0  (`GPL-2.0.txt`)
The hardware/firmware virtualizer. We ship a patched build (ivshmem-plain on
macOS/HVF). **Corresponding source:** our fork
`https://github.com/jamesstringer90/asb-qemu`, tag `2026-12-27` on branch `asb-ivshmem-11.1.3-r7`
(upstream tag `v11.1.3` with ivshmem, GPU-PV and USB passthrough changes). The exact source revision is recorded
in the bundled `VERSIONS.txt`. QEMU runs as a separate process on Mac hosts,
so it is aggregated with — not linked into — the AppSandbox application. The
`vmnet-io` networking helper is built from the same fork and revision, incorporates
`libvhost-user` (GPL-2.0-or-later), and runs as a separate process.

## GLib — libglib / libgobject / libgio / libgmodule — LGPL-2.1  (`LGPL-2.1.txt`)
QEMU's core dependency. We ship Homebrew's precompiled GLib **2.90.1** binaries,
**dynamically linked**. **Corresponding source:** the upstream tarball plus the one
patch Homebrew applies, both in `contrib/appsandbox/source-mirror/` of the pinned QEMU repository
(`glib-2.90.1.tar.xz` + `glib-2.90.1-homebrew-hardcoded-paths.diff`; the exact
build recipe is `glib.homebrew-formula.rb`).

## gettext (libintl) — `libintl.8.dylib` — LGPL-2.1  (`LGPL-2.1.txt`)
GLib's i18n runtime. We ship Homebrew's precompiled **gettext 1.0** `libintl.8.dylib`,
dynamically linked. We bundle only the LGPL **runtime** library (`libintl`), NOT the
GPL gettext tools (msgfmt etc.). **Corresponding source:** `gettext-1.0.tar.gz` in the pinned QEMU source mirror
(vanilla upstream, no Homebrew patch).

## PCRE2 — BSD ("PCRE2 Licence")  (`pcre2-LICENCE.txt`)
A GLib dependency. Copyright (c) 1997-2007 University of Cambridge and
2007-2024 Philip Hazel. JIT support and compiler copyright (c) 2010-2024
and 2009-2024 Zoltan Herczeg, respectively. See `pcre2-LICENCE.txt` for
the BSD terms, binary redistribution exception and separate JIT terms.

## EDK2 / TianoCore firmware — BSD-2-Clause-Patent  (`EDK2-licenses.txt`)
The guest UEFI firmware (`edk2-*.fd`). Permissive; notice only.

---
## Rebuilding QEMU with modified libraries

The signed Mac app uses hardened runtime. macOS can reject replacement
libraries in that bundle. For a local build, start from the AppSandbox
source tag matching your release. In `vendor/qemu-ivshmem/`, `fetch-sources.sh`
retrieves the library sources and patches. `build-qemu.sh` builds QEMU and
`vmnet-io` from the pinned fork using GLib selected through `pkg-config`.
`stage.sh` expects the pinned Homebrew versions and signs the local binaries
and libraries ad hoc. See `../WRITTEN_OFFER.txt` for source requests.
