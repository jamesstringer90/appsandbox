# Keyboard test handoff for macOS and Windows

Branch `feature/keyboard-unicode` starts at `0ead3e6` on main. The initial implementation is in `ec6be13`. The changes below follow the original handoff at `3171d45`. Record the full SHA you build with `git rev-parse HEAD`.

**Start with the viewer.** Verify that real-time typing from Skydive reaches both Windows and Ubuntu exactly once, and that ordinary physical typing and shortcuts still work. Test MCP separately. A passing MCP test does not exercise either host's viewer event handlers.

## Windows handoff

Pull `feature/keyboard-unicode` and use the normal Windows Release build and packaging process for x64 and ARM64. Rebuild the host and refresh the Ubuntu guest from this checkout. Verify both `appsandbox-input` and the running GNOME extension are current. The Windows guest agent and wire protocol are unchanged since `3171d45`. A public 0.1.18 guest and a branch guest can report the same version. Compare installed files with the build artifacts.

### What changed since the original handoff

- **Ordering on Ubuntu** (`9e4c9ab`). Physical keys and mouse buttons go through Linux input devices. Unicode goes through GNOME's input method. A Unicode character could overtake a key or land in the field that had focus before a click. The old 40 ms wait in `src/core/api_contract.c` covered adjacent actions in one API/MCP request. Viewer input bypassed it.
- **Both hosts now use the guest rule.** In `tools/linux/agent/appsandbox-input.c`, the first Unicode character waits out any time left in the 40 ms interval after the last physical key or mouse button on that connection. Consecutive Unicode characters incur no such delay. The GNOME extension reads at idle priority and yields to the event loop after each commit before replying. This gives pending events time to run. It cannot confirm what the target application inserted. Check actual field contents before changing timing or adding a Windows delay.
- **Mac viewer** (`6088626`). The viewer uses the input session's negotiated keyboard and mouse versions. A second handshake could leave it without Unicode support. Posted Unicode consumes the matching synthetic release and no longer falls through to a physical key when delivery fails. On Windows, check the existing `VK_PACKET` handling in `src/backend_win/vm_display_idd.c`, including emoji and focus changes.
- **Keyboard at VM creation** (`81afc45`). An elevated Mac host could read the elevated account's US layout instead of the desktop user's selection. It now queries the desktop session at creation and logs a fallback to guest defaults if lookup fails. On Windows, verify the captured `input_locale` reaches template deployment as well as fresh installation. Use different display and keyboard languages to expose a wrong selection.

The Windows host already uses the shared API/MCP executor in `src/core/api_contract.c`. The Linux readiness check before a mixed request remains in place. Keyboard protocol v3 supports Unicode error reporting. Keep v2 physical keys and the existing older Windows API path working when testing compatibility.

### Windows checks still needed

1. Run the viewer and API/MCP checks below on both host architectures. For viewer automation, send actual Windows Unicode input events. Check physical shortcuts, paired releases, emoji, and focus changes between standalone viewers and between Swarm Manager panes.
2. On Ubuntu, alternate clicks between two fields and immediately type distinct Unicode characters. Repeat mixed keys and Unicode across separate requests and under load. Confirm each field independently. Test extension failure and recovery as described below.
3. Repeat first-login checks for Windows and Ubuntu with a non-US layout. Create a template with US selected and deploy with German selected. Check Y/Z before changing guest settings. Include an older guest in the compatibility pass.

## Get the right Mac build

Run `$asb-setup feature/keyboard-unicode` on the Mac if the setup skill is available. Otherwise use the usual development build and cache workflow below. Work from a clean checkout of the branch, using the logged-in desktop account.

1. Run `python3 tools/dev-launcher.py status` and MCP `vm_list`. Record the current binary, arguments and running guests. Use an authorized development builder and leave protected VMs off.
2. Build the Mac app with the branch's pinned dependencies. Produce a fresh full Release ARM64 Windows development package at the same SHA on the development builder. Use the normal test signatures and compare ZIP hashes after transfer. The public 0.1.18 package lacks the branch changes.

```sh
out="$PWD/.build/mac-keyboard"
mkdir -p "$out"
xcodebuild -project AppSandbox.xcodeproj -scheme AppSandbox \
  -configuration Release -derivedDataPath "$out/DerivedData" \
  SYMROOT="$out/Products" OBJROOT="$out/Intermediates.noindex" \
  CODE_SIGN_IDENTITY=- CODE_SIGN_STYLE=Manual DEVELOPMENT_TEAM="" build
app="$out/Products/Release/AppSandbox.app"
codesign --verify --deep --strict "$app"
git archive --format=tar.gz --prefix=appsandbox-0.1.18/ \
  --output="$out/appsandbox-v0.1.18.tar.gz" HEAD
```

3. Verify the Windows ZIP with `"$app/Contents/Resources/iso-patch-mac" stage-windows-gpu "$zip" "$(mktemp -d "$out/gpu.XXXXXX")"`. Set `zip` to the absolute ZIP path first. Stop on validation failure.
4. With provisioning idle, back up the old cache files and hashes. Atomically install the two branch artifacts under `~/Library/Application Support/AppSandbox/` as `AppSandbox-0.1.18-win-arm64.zip` and `appsandbox-v0.1.18.tar.gz`. Keep the pinned `asb-dxgkrnl-2026-12-12.tar.gz`. Verify hashes and check the Ubuntu install log for a client cache hit. If testing local edits, include them in the source archive. The command above only includes committed files.
5. Shut down guests before switching binaries. Close the previous launcher with `python3 tools/dev-launcher.py close`, then run `python3 tools/dev-launcher.py start --binary "$app"` and `python3 tools/dev-launcher.py status`. Verify the path, PID, ready flag, last error and MCP `vm_list`.

## Viewer and input checks

Use a focused editable field in Edge on Windows and a native GNOME text field on Ubuntu after login. Start with a US layout on both sides. Repeat in a standalone viewer and in Swarm Manager. Leave a second VM visible to catch misrouted keys.

- [ ] Type physically, hold a key to repeat, use Shift, punctuation, arrows, Backspace and a selection shortcut. Release modifiers after switching panes. Verify the next letter is unmodified and only the focused guest receives it.
- [ ] Use Skydive to type `a 你好 日本語 한국어 😀b` in real time. Check spaces, order, duplicates and stray letters. Repeat with individual characters and a short phrase. Avoid clipboard paste. Try an accented character and a combining sequence.
- [ ] Switch focus to another pane, a menu and a sheet. Verify posted text never reaches the previous guest. Check that a synthetic key-up does not release a physically held key.
- [ ] Test manual IME composition separately. Record the selected input source and whether candidates appear on the host or in the guest. Direct Unicode delivery alone does not establish full marked-text support.

## MCP and headless API

Use `input_request_control` with the VM ID, identity, vendor, model and purpose. Check `input_status` and wait for control if needed. Send the following `actions` to MCP `input` or `POST /vm-ids/{vm_id}/input`. Always call `input_finish` afterward.

```json
{
  "actions": [
    {"type":"key","scan":30,"down":true},
    {"type":"key","scan":30,"down":false},
    {"type":"unicode","text":" 你好 日本語 한국어 😀"},
    {"type":"key","scan":48,"down":true},
    {"type":"key","scan":48,"down":false}
  ]
}
```

- [ ] Expect exactly `a 你好 日本語 한국어 😀b` on US layouts. Compare the actual field contents. An injector acknowledgment alone is insufficient. Test `text` with simple ASCII separately because it generates layout-dependent physical keys.
- [ ] On a disposable Ubuntu guest, disable `appsandbox-pointer@appsandbox` with `gnome-extensions disable` in the desktop session. Repeat the mixed request. Expect a readiness error and an unchanged field, including no leading `a`. Re-enable the extension immediately and repeat successfully without restarting the viewer.
- [ ] Verify the same Ubuntu checks with and without shared GPU access. Inspect `systemctl status appsandbox-input`, `gnome-extensions info appsandbox-pointer@appsandbox` and `$XDG_RUNTIME_DIR/appsandbox-text.sock` if delivery fails.

## Provisioning and compatibility

For each supported creation route, test a fresh install and deployment from a newly created template. Select the host input source before creation and leave the display language unchanged. Try US first, then a non-US layout such as German or French. Create a template under one source and deploy with another. Record the actual layout before manually changing anything.

| Guest | First login and regression checks |
| --- | --- |
| Windows ARM64 | Use test mode for development drivers. Check `(Get-WinUserLanguageList).InputMethodTips` and the active layout. Verify physical Y/Z or A/Q and punctuation, then literal Unicode in Edge. |
| Ubuntu | Check `gsettings get org.gnome.desktop.input-sources sources` in the user session. Verify physical keys and an available input method such as Pinyin, Mozc or Hangul. Record missing ISO components separately. |
| macOS | Check the selected source and `/Library/AppSandbox/keyboard-source`. Verify the clipboard helper applies the initial choice once. Change it inside the guest, reboot and confirm the change persists. Physical input should work. Direct guest Unicode is out of scope. |

Keep untouched **0.1.18 release** guests for comparison. Verify normal typing, shortcuts, mouse, display and SSH before any upgrade. Older Ubuntu agents should reject a mixed Unicode request before injecting any keys. Check posted text for stray fallback keys. Preserve existing Windows input behavior and record what its older agent actually accepts. Use a separate copy for upgrade testing.

## Evidence and open risks

The original handoff recorded Windows x64 MCP checks with two Windows guests in Edge and Ubuntu service failure and recovery. Those runs predate `9e4c9ab`. The updated Windows host has yet to be built and exercised on x64 and ARM64.

On macOS Release `4fd0de5`, posted viewer events, API and MCP produced the expected mixed text in Windows Edge and Ubuntu GNOME fields in Swarm Manager. Ubuntu also passed 40 alternating field clicks and a 518-character API comparison at 99.97% CPU utilization. These checks used a branch Windows ARM64 guest package from `3171d45`. They do not establish manual IME behavior or coverage of every application.

For failures, record the host build SHA, guest OS and agent version, ISO or template, active layouts, input method, viewer mode, exact expected and received text, and any stuck keys. Check `src/backend_mac/idd_display.m` for posted-event classification and key-up handling, `src/core/api_contract.c` for mixed requests, and `src/backend_mac/iso_patch_mac.m` for provisioning. Restore the host input source and leave the Ubuntu extension enabled.
