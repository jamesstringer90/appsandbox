# vendor/vigem-client — ViGEmClient (git submodule)

Virtual gamepad client library for the ViGEmBus kernel driver. Pulled in as a
**git submodule** at [`vigem-client/`](vigem-client/) from
[nefarius/ViGEmClient](https://github.com/nefarius/ViGEmClient), pinned to
commit `b66d02d5` (`v1.21.222.0-38-gb66d02d`; the repository is archived
upstream). MIT licensed — see [`vigem-client/LICENSE`](vigem-client/LICENSE).

## Why a submodule

`tools/agent/appsandbox-gamepad.c` (the guest-side gamepad applier) compiles
this as a static library (`vigem-client.vcxproj`, C++17, /MT) so the guest
agent has no runtime DLL dependency on ViGEmClient. This mirrors how Sunshine
links the same client for its ViGEmBus gamepad backend. The sources are kept
as a submodule (rather than hand-copied files) so their provenance is tracked
by git at a pinned commit.

The ViGEmBus **kernel driver itself is not bundled here** — guest provisioning
downloads the production-signed multi-arch installer from
[nefarius/ViGEmBus v1.22.0](https://github.com/nefarius/ViGEmBus/releases/tag/v1.22.0)
(BSD-3-Clause) at provision time, the same pattern as the OpenSSH MSI
(`ensure_ssh_msi_cached` / `ensure_vigem_setup_cached` in
`src/backend_win/disk_util.c`). ViGEmBus has reached end of life; it is used
because it is free and its Xbox 360 emulation is what XInput-based games
expect — the same backend Sunshine uses for its `vigembus` gamepad mode.

## Checking out / updating

After cloning (or in an existing checkout), initialize the submodule:

```sh
git submodule update --init --recursive
```

(or clone with `git clone --recursive`). To move to a newer upstream commit,
check out the desired commit inside `vigem-client/`, then commit the updated
gitlink from the repo root.

## Files

- `vigem-client/` — the ViGEmClient git submodule (unmodified upstream sources:
  `include/ViGEm/`, `src/`, `LICENSE`)
- `vigem-client.vcxproj` — AppSandbox static-library build (the only added
  file; its paths point into `vigem-client/`)