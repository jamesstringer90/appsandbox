#!/usr/bin/env bash
set -euo pipefail
resources="$TARGET_BUILD_DIR/$UNLOCALIZED_RESOURCES_FOLDER_PATH"
helpers="$TARGET_BUILD_DIR/$CONTENTS_FOLDER_PATH/Helpers"
build="$TARGET_TEMP_DIR/metal-gpu"
MACOSX_DEPLOYMENT_TARGET="$MACOSX_DEPLOYMENT_TARGET" bash "$SRCROOT/tools/gpu-worker-mac/build.sh" "$build"
rm -rf "$resources/gpu" "$resources/gpu-candidate" "$resources/gpu-candidate-host"
mkdir -p "$resources/metal-gpu" "$helpers"
for name in asb-metal-gpu-worker libasb-metal-core.dylib libmetalirconverter.dylib; do
    install -m 755 "$build/$name" "$resources/metal-gpu/$name"
done
converter="$SRCROOT/vendor/metal-shader-converter"
install -m 644 "$converter/License.rtf" "$resources/metal-gpu/License.rtf"
for component in metal_irconverter metal_irconverter_runtime; do
    install -m 644 "$converter/include/$component/LICENSE.txt" "$resources/metal-gpu/$component-LICENSE.txt"
    install -m 644 "$converter/include/$component/Acknowledgements.rtf" "$resources/metal-gpu/$component-Acknowledgements.rtf"
done
install -m 755 "$build/asb-gpu-launch" "$helpers/asb-gpu-launch"
codesign --force --sign - "$resources/metal-gpu/libasb-metal-core.dylib"
codesign --force --sign - "$resources/metal-gpu/asb-metal-gpu-worker"
codesign --force --sign - "$helpers/asb-gpu-launch"

rm -rf "$resources/linux-gpu"
driver="$SRCROOT/vendor/d3d12-ubuntu-umd/prebuilt/ubuntu-26.04-arm64"
manifest="$driver/source-version.json"
destination="$resources/linux-gpu/driver"
(
    cd "$SRCROOT"
    /usr/bin/jq -er --slurpfile pins tools/gpu-umd/build-inputs.json '
        select(.target == "ubuntu-26.04-arm64" and .wdkPackages == [$pins[0].headerPackages[].Hash | ascii_downcase]) |
        .sources | to_entries[] | "\(.value)  \(.key)"' "$manifest" | shasum -a 256 -c -s
) || { echo "Ubuntu GPU driver is stale. Rebuild asb-d3d12-ubuntu-umd against these sources." >&2; exit 1; }
mkdir -p "$destination"
for file in asb_umd12.so libdxcompiler.so libdxcore.so; do
    test -f "$driver/$file" && test ! -L "$driver/$file" && test -s "$driver/$file" || exit 1
    install -m 755 "$driver/$file" "$destination/$file"
    expected=$(/usr/bin/jq -er --arg file "$file" '.binaries[$file]' "$manifest")
    test "$(shasum -a 256 < "$destination/$file" | awk '{print $1}')" = "$expected" || {
        echo "Invalid prebuilt Ubuntu GPU library: $file" >&2
        exit 1
    }
done
install -m 644 "$manifest" "$destination/source-version.json"
