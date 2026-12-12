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
linux_gpu="${ASB_LINUX_GPU_PAYLOAD_DIR:-$SRCROOT/tools/linux/dist/linux-gpu}"
if [ -d "$linux_gpu" ]; then
    python3 "$SRCROOT/tools/gpu-umd/linux-build.py" verify "$linux_gpu/driver"
    mkdir -p "$resources/linux-gpu/driver"
    for file in asb_umd12.so libdxcompiler.so libdxcore.so; do
        test -f "$linux_gpu/driver/$file" && test ! -L "$linux_gpu/driver/$file" && test -s "$linux_gpu/driver/$file" || {
            echo "Invalid Ubuntu GPU driver payload file: $file" >&2
            exit 1
        }
        install -m 755 "$linux_gpu/driver/$file" "$resources/linux-gpu/driver/$file"
    done
    install -m 644 "$linux_gpu/driver/source-version.json" "$resources/linux-gpu/driver/source-version.json"
elif [ "${CONFIGURATION:-}" = Release ]; then
    echo "Missing Ubuntu ARM64 GPU driver payload; stage tools/linux/dist/linux-gpu using make install-gpu-umd on ARM64 Linux." >&2
    exit 1
fi
