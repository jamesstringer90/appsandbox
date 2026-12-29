#!/bin/bash
#
# make-release-mac.sh -- Build, sign, notarize, staple, and zip the macOS app.
#
# Mirrors the Windows tools/sign/make-release.ps1 flow. Reads tunable settings
# from mac-release-config.json (committed, no secrets) and private notarization
# details from mac-signing.local.json (git-ignored; matches tools/sign/*.local.*).
#
# Build-time signing identity/team come from src/app_mac/xcconfig/LocalUser.xcconfig
# (also git-ignored). See tools/sign/SIGNING_MAC.md for the full setup.
#
# Usage:
#   tools/sign/make-release-mac.sh [--no-notarize]
#
#   --no-notarize   Build, sign, verify, and zip only (skip Apple notarization).
#                   Useful for a quick local Developer ID build.
#
set -euo pipefail

# --- locate repo root (script lives in tools/sign/) ---
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
cd "$ROOT"

CONFIG="$SCRIPT_DIR/mac-release-config.json"
LOCAL="$SCRIPT_DIR/mac-signing.local.json"

NOTARIZE=1
[[ "${1:-}" == "--no-notarize" ]] && NOTARIZE=0

# --- helpers ---
die() { printf '\033[31merror:\033[0m %s\n' "$*" >&2; exit 1; }
step() { printf '\n\033[36m==> %s\033[0m\n' "$*"; }
# read a key from a json file via plutil (built into macOS); empty string if absent
jget() { plutil -extract "$2" raw -o - "$1" 2>/dev/null || true; }

[[ -f "$CONFIG" ]] || die "missing $CONFIG"
if [[ ! -f "$LOCAL" ]]; then
    cat >&2 <<EOF
error: missing $LOCAL

Create it (git-ignored) with your notarization details, e.g.:

  {
    "notaryKeychainProfile": "appsandbox-notary",
    "appleId": "you@example.com",
    "teamId": "YOURTEAMID",
    "signingIdentity": "Developer ID Application: Your Org (YOURTEAMID)"
  }

The keychain profile is created once with:
  xcrun notarytool store-credentials appsandbox-notary \\
      --apple-id you@example.com --team-id YOURTEAMID --password <app-specific-password>

Alternatively omit notaryKeychainProfile and provide appleId + teamId +
appSpecificPassword directly in this file. See tools/sign/SIGNING_MAC.md.
EOF
    exit 1
fi

PROJECT="$(jget "$CONFIG" project)"
SCHEME="$(jget "$CONFIG" scheme)"
CONFIGURATION="$(jget "$CONFIG" configuration)"
APP_PATH="$(jget "$CONFIG" appPath)"
PACKAGE_DIR="$(jget "$CONFIG" packageDir)"
PRODUCT_NAME="$(jget "$CONFIG" productName)"
OS_TAG="$(jget "$CONFIG" os)"
PLATFORM="$(jget "$CONFIG" platform)"
EXPECTED_IDENTITY="$(jget "$CONFIG" expectedIdentity)"

PROFILE="$(jget "$LOCAL" notaryKeychainProfile)"
APPLE_ID="$(jget "$LOCAL" appleId)"
TEAM_ID="$(jget "$LOCAL" teamId)"
APP_PW="$(jget "$LOCAL" appSpecificPassword)"

[[ -n "$PROJECT" && -n "$SCHEME" && -n "$CONFIGURATION" && -n "$APP_PATH" \
   && -n "$PACKAGE_DIR" && -n "$PRODUCT_NAME" && -n "$OS_TAG" && -n "$PLATFORM" ]] \
    || die "mac-release-config.json missing required keys"

# Working zip used only for notarization submission; never shipped.
SUBMIT_ZIP="$(dirname "$APP_PATH")/.notarize-submit.zip"
# PKG_ZIP is set after the version sync (it embeds the version in the name).
PKG_ZIP=""
UPGRADE_WORK=""
UPGRADE_APP=""
trap 'if [[ -n "$UPGRADE_WORK" ]]; then rm -rf "$UPGRADE_WORK"; fi' EXIT

# Publish ONLY the final zip into a clean package dir — nothing else (no dSYMs,
# no loose products, no build scratch) ever lands there. This is a production
# release; the folder must contain only what the public should see.
publish_package() {
    rm -rf "$PACKAGE_DIR"
    mkdir -p "$PACKAGE_DIR"
    # Zip the (already signed/notarized/stapled) .app alongside the headless-api SDK
    # so BOTH sit at the zip root -- AppSandbox.app + headless-api/ -- with no tools/
    # parent. ditto copies the bundle verbatim, preserving its signature and staple.
    local stage; stage="$(mktemp -d)"
    ditto "$APP_PATH" "$stage/$(basename "$APP_PATH")"
    local sdk="$ROOT/tools/headless-api"
    local dst="$stage/headless-api"
    mkdir -p "$dst"
    cp "$sdk/asb.py" "$sdk/README.md" "$dst/"
    ditto "$sdk/examples" "$dst/examples"
    ditto "$sdk/tests"    "$dst/tests"
    # __pycache__/*.pyc are local build cruft, never shipped.
    find "$dst" -type d -name __pycache__ -prune -exec rm -rf {} +
    find "$dst" -type f -name '*.pyc' -delete
    mkdir -p "$stage/vm-upgrade"
    ditto -c -k --keepParent "$UPGRADE_APP" "$stage/vm-upgrade/VM-Upgrade-${VERSION}-${OS_TAG}-${PLATFORM}.zip"
    ditto -c -k "$stage" "$PKG_ZIP"
    rm -rf "$stage"
    rm -f "$SUBMIT_ZIP"
}

# --- 1. build ---
# The build itself stamps the version into the bundle (the "Stamp version" build
# phase reads Directory.Build.props). Here we only need the version string to
# compose the public zip name, matching the Windows convention:
#   <productName>-<version>-<os>-<platform>.zip   e.g. AppSandbox-0.1.1-mac-arm64.zip
VERSION="$("$SCRIPT_DIR/asb-version.sh" short)"
[[ -n "$VERSION" ]] || die "could not read version from Directory.Build.props"
PKG_ZIP="$PACKAGE_DIR/${PRODUCT_NAME}-${VERSION}-${OS_TAG}-${PLATFORM}.zip"

step "Building $SCHEME ($CONFIGURATION)"
xcodebuild -project "$PROJECT" -scheme "$SCHEME" -configuration "$CONFIGURATION" clean >/dev/null
xcodebuild -project "$PROJECT" -scheme "$SCHEME" -configuration "$CONFIGURATION" build >/dev/null
[[ -d "$APP_PATH" ]] || die "build produced no app at $APP_PATH"

# --- 1b. sign the embedded QEMU (Resources/ Mach-O that Xcode does not sign) ---
# qemu + its dylibs live under Contents/Resources/qemu — not an Xcode code location, so the build
# left them ad-hoc. Sign them with Developer ID + hardened runtime + a secure timestamp (all
# required for notarization), then re-seal the .app so its resource envelope covers the re-signed
# qemu. This runs here (not in the Xcode build phase) because the build script-phase sandbox can't
# reach the signing keychain. The qemu binary keeps its HVF entitlement; the dylibs share the team.
step "Signing embedded QEMU + re-sealing the app"
SIGNID="$(jget "$LOCAL" signingIdentity)"
[[ -n "$SIGNID" ]] || SIGNID="$EXPECTED_IDENTITY"
[[ -n "$SIGNID" ]] || die "no signingIdentity in $LOCAL (or expectedIdentity in config)"
QDIR="$APP_PATH/Contents/Resources/qemu"
if [[ -d "$QDIR" ]]; then
    for d in "$QDIR"/lib/*.dylib; do
        [[ -e "$d" ]] && codesign --force --options runtime --timestamp --sign "$SIGNID" "$d"
    done
    codesign --force --options runtime --timestamp \
        --entitlements "$ROOT/vendor/qemu-ivshmem/qemu.entitlements" \
        --sign "$SIGNID" "$QDIR/bin/qemu-system-aarch64"
    codesign --force --options runtime --timestamp --sign "$SIGNID" "$QDIR/bin/vmnet-io"
    GPU_HOST="$APP_PATH/Contents/Resources/metal-gpu"
    GPU_LAUNCHER="$APP_PATH/Contents/Helpers/asb-gpu-launch"
    codesign --force --options runtime --timestamp --sign "$SIGNID" "$GPU_LAUNCHER"
    for f in libasb-metal-core.dylib asb-metal-gpu-worker; do
        codesign --force --options runtime --timestamp --sign "$SIGNID" "$GPU_HOST/$f"
    done
    codesign --verify --strict -R '=anchor apple and identifier "com.apple.libmetalirconverter"' \
        "$GPU_HOST/libmetalirconverter.dylib"
    {
        cat THIRD-PARTY-NOTICES.md
        for file in LICENSE vendor/mesa-d3d12/MESA-LICENSE.txt vendor/microsoft-DirectX-Headers/LICENSE \
                    vendor/microsoft-gdeflate/LICENSE vendor/dxilconv/LICENSE.TXT vendor/xxhash-v0.8.1/LICENSE; do
            printf '\n--- %s ---\n\n' "$file"
            cat "$file"
        done
    } > "$APP_PATH/Contents/Resources/THIRD-PARTY-NOTICES.txt"
    # re-seal the app bundle so CodeResources covers the re-signed qemu (preserve the app's own
    # entitlements/identifier/flags; nested frameworks keep their existing Developer ID signatures).
    codesign --force --options runtime --timestamp \
        --preserve-metadata=identifier,entitlements,flags \
        --sign "$SIGNID" "$APP_PATH"
    echo "    signed qemu + $(ls "$QDIR"/lib/*.dylib 2>/dev/null | wc -l | tr -d ' ') dylibs, re-sealed app"
fi

# --- 2. verify signature ---
step "Verifying signature"
codesign --verify --deep --strict --verbose=1 "$APP_PATH"
ACTUAL_AUTH="$(codesign -dvvv "$APP_PATH" 2>&1 | grep '^Authority=' | head -1 | sed 's/^Authority=//')"
echo "    identity: $ACTUAL_AUTH"
if [[ -n "$EXPECTED_IDENTITY" && "$ACTUAL_AUTH" != "$EXPECTED_IDENTITY"* ]]; then
    die "signing identity '$ACTUAL_AUTH' does not match expected '$EXPECTED_IDENTITY' (check LocalUser.xcconfig)"
fi

step "Assembling and signing macOS guest upgrade"
UPGRADE_WORK="$(mktemp -d)"
UPGRADE_APP="$UPGRADE_WORK/AppSandbox VM Upgrade.app"
UPGRADE_TOOL="$(dirname "$APP_PATH")/appsandbox-upgrade"
GUEST_PAYLOAD="$APP_PATH/Contents/Resources/agent_mac"
UPGRADE_PAYLOAD="$UPGRADE_APP/Contents/Resources/agent_mac"
[[ -f "$UPGRADE_TOOL" ]] || die "missing $UPGRADE_TOOL"
[[ "$(lipo -archs "$UPGRADE_TOOL")" == arm64 ]] || die "wrong architecture: guest upgrade tool"
mkdir -p "$UPGRADE_APP/Contents/MacOS" "$UPGRADE_PAYLOAD"
ditto "$UPGRADE_TOOL" "$UPGRADE_APP/Contents/MacOS/appsandbox-upgrade"
for component in appsandbox-agent appsandbox-clipboard; do
    [[ "$(lipo -archs "$GUEST_PAYLOAD/$component")" == arm64 ]] || die "wrong architecture: $component"
    codesign --verify --strict "$GUEST_PAYLOAD/$component"
    ditto "$GUEST_PAYLOAD/$component" "$UPGRADE_PAYLOAD/$component"
done
driver=AppSandboxAudio.driver
codesign --verify --strict --verbose=1 "$GUEST_PAYLOAD/$driver"
[[ "$(lipo -archs "$GUEST_PAYLOAD/$driver/Contents/MacOS/AppSandboxAudio")" == arm64 ]] || die "wrong architecture: $driver"
ditto "$GUEST_PAYLOAD/$driver" "$UPGRADE_PAYLOAD/$driver"
for component in com.appsandbox.agent.plist com.appsandbox.clipboard.plist; do
    plutil -lint "$GUEST_PAYLOAD/$component"
    ditto "$GUEST_PAYLOAD/$component" "$UPGRADE_PAYLOAD/$component"
done
cp "$ROOT/tools/agent_mac/AppSandboxUpgrade.icns" "$UPGRADE_APP/Contents/Resources/"
UPGRADE_INFO="$UPGRADE_APP/Contents/Info.plist"
"$SCRIPT_DIR/asb-version.sh" plist com.appsandbox.vm-upgrade > "$UPGRADE_INFO"
plutil -insert CFBundleExecutable -string appsandbox-upgrade "$UPGRADE_INFO"
plutil -insert CFBundleName -string 'AppSandbox VM Upgrade' "$UPGRADE_INFO"
plutil -insert CFBundleDisplayName -string 'AppSandbox VM Upgrade' "$UPGRADE_INFO"
plutil -insert CFBundlePackageType -string APPL "$UPGRADE_INFO"
plutil -insert CFBundleInfoDictionaryVersion -string 6.0 "$UPGRADE_INFO"
plutil -insert CFBundleIconFile -string AppSandboxUpgrade.icns "$UPGRADE_INFO"
plutil -insert LSMinimumSystemVersion -string 13.0 "$UPGRADE_INFO"
plutil -insert NSHighResolutionCapable -bool YES "$UPGRADE_INFO"
codesign --force --options runtime --timestamp --sign "$SIGNID" "$UPGRADE_APP"
codesign --verify --deep --strict --verbose=1 "$UPGRADE_APP"
for component in appsandbox-agent appsandbox-clipboard com.appsandbox.agent.plist com.appsandbox.clipboard.plist; do
    cmp -s "$GUEST_PAYLOAD/$component" "$UPGRADE_PAYLOAD/$component" || die "upgrade payload differs from release: $component"
done
diff -qr "$GUEST_PAYLOAD/$driver" "$UPGRADE_PAYLOAD/$driver" || die "upgrade payload differs from release: $driver"
"$UPGRADE_APP/Contents/MacOS/appsandbox-upgrade" --verify-package

if [[ "$NOTARIZE" -eq 0 ]]; then
    # Local signed build only — publish the signed (not notarized) zip.
    step "Packaging signed (NOT notarized) app to $PKG_ZIP"
    publish_package
    step "Done (--no-notarize): signed app at $APP_PATH, package at $PKG_ZIP"
    exit 0
fi

# --- 3. zip for notarization submission (working copy, not shipped) ---
step "Zipping for submission"
rm -f "$SUBMIT_ZIP"
ditto "$APP_PATH" "$UPGRADE_WORK/$(basename "$APP_PATH")"
ditto -c -k "$UPGRADE_WORK" "$SUBMIT_ZIP"

# --- 4. notarize (recursive — covers the framework + iso-patch-mac +
#         appsandbox-agent + appsandbox-clipboard nested in the .app) ---
step "Submitting to Apple notary service"
if [[ -n "$PROFILE" ]]; then
    xcrun notarytool submit "$SUBMIT_ZIP" --keychain-profile "$PROFILE" --wait
elif [[ -n "$APPLE_ID" && -n "$TEAM_ID" && -n "$APP_PW" ]]; then
    xcrun notarytool submit "$SUBMIT_ZIP" --apple-id "$APPLE_ID" --team-id "$TEAM_ID" --password "$APP_PW" --wait
else
    rm -f "$SUBMIT_ZIP"
    die "no notarization credentials: set notaryKeychainProfile, or appleId+teamId+appSpecificPassword in $LOCAL"
fi

# --- 5. staple + verify ---
step "Stapling ticket"
xcrun stapler staple "$APP_PATH"
xcrun stapler staple "$UPGRADE_APP"

step "Gatekeeper assessment"
spctl -a -t exec -vvv "$APP_PATH"
spctl -a -t exec -vvv "$UPGRADE_APP"

# --- 6. publish ONLY the final stapled zip into a clean package folder ---
step "Packaging release to $PKG_ZIP"
publish_package

step "Release complete: notarized + stapled. Public package: $PKG_ZIP"
