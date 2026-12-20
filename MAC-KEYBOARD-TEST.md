# Mac keyboard test handoff

Branch `feature/keyboard-unicode` starts at `0ead3e6` on main. The keyboard changes are in `ec6be13`. Record the full SHA you build with `git rev-parse HEAD`.

**Start with the viewer.** Verify that real-time typing from Skydive reaches both Windows and Ubuntu exactly once, and that ordinary physical typing and shortcuts still work. Test MCP separately. A passing MCP test does not exercise the Mac viewer event handlers.

## Get the right build

Run `$asb-setup feature/keyboard-unicode` on the Mac if the setup skill is available. Otherwise use the usual development build and cache workflow below. Work from a clean checkout of the branch, using the logged-in desktop account.

1. Run `python3 tools/dev-launcher.py status` and MCP `vm_list`. Record the current binary, arguments and running guests. Keep the existing `win11-build` VM available until packaging is complete.
2. Build the Mac app with the branch's pinned dependencies. Produce a fresh full Release ARM64 Windows development package at the same SHA on `win11-build`. Use the normal test signatures and compare ZIP hashes after transfer. The public 0.1.18 package lacks the branch changes.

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

Windows x64 testing covered the shared API through MCP, two Windows guests in Edge, and Ubuntu exact-text checks including service failure and recovery. The final keyboard build still needs Mac runtime tests, real viewer automation, first-boot and template checks, and a release-guest comparison. The Windows Swarm Manager flicker fix is already on main.

For failures, record the host build SHA, guest OS and agent version, ISO or template, active layouts, input method, viewer mode, exact expected and received text, and any stuck keys. Check `src/backend_mac/idd_display.m` for posted-event classification and key-up handling, `src/core/api_contract.c` for mixed requests, and `src/backend_mac/iso_patch_mac.m` for provisioning. Restore the host input source and leave the Ubuntu extension enabled.
