#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "$0")" && pwd)"
out="${1:-$root/../../bin/Intermediates.noindex/metal-gpu}"
mkdir -p "$out"
sdk="$(xcrun --sdk macosx --show-sdk-path)"
headers="$root/../../vendor"
converter="$headers/metal-shader-converter"
converter_library="$converter/lib/libmetalirconverter.dylib"
if [ ! -r "$converter_library" ] || [ ! -d "$converter/include" ]; then
    printf '%s\n' 'The vendored Apple Metal Shader Converter dependency is missing.' >&2
    exit 1
fi
/usr/bin/codesign --verify --strict -R '=anchor apple and identifier "com.apple.libmetalirconverter"' "$converter_library"
xcrun lipo -verify_arch arm64 "$converter_library"
if ! xcrun -sdk macosx metal --version >/dev/null 2>&1 ||
   ! xcrun -sdk macosx metallib --version >/dev/null 2>&1; then
    echo "Installing Apple's Metal Toolchain for the selected Xcode..."
    unset TOOLCHAINS
    xcodebuild -downloadComponent MetalToolchain
    xcrun -sdk macosx metal --version
    xcrun -sdk macosx metallib --version
fi
set -- -arch arm64 -std=c++17 -O2 -isysroot "$sdk" -fno-objc-arc \
    -Wall -Wextra -Werror \
    -isystem "$headers/microsoft-DirectX-Headers/include/wsl/stubs" \
    -isystem "$headers/microsoft-DirectX-Headers/include/directx" \
    -isystem "$headers/xxhash-v0.8.1" \
    -isystem "$converter/include" \
    -I"$root/../transport" -I"$out" \
    -dynamiclib -Wl,-undefined,error -Wl,-no_fixup_chains \
    -Wl,-install_name,@rpath/libasb-metal-core.dylib \
    -framework Foundation -framework Metal -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework IOSurface \
    -L"$converter/lib" -lmetalirconverter -Wl,-rpath,@loader_path \
    "$root/metal-core.mm" \
    "$root/texture-resources.mm" \
    "$root/sampler-resources.mm" \
    "$root/resource-views.mm" \
    "$root/texture-copy.mm" \
    "$root/video-codec.mm" \
    "$root/dxva-avc.cpp" "$root/dxva-hevc.cpp" "$root/dxva-av1.cpp" \
    "$root/resolve-operations.mm" \
    "$root/clear-operations.mm" \
    "$root/native-utility-library.mm" "$out/native-utility-library-data.cpp" \
    "$root/indirect-operations.mm" \
    "$out/format-table.o" \
    "$out/application-profiles.o" \
    "$root/sparse-resources.mm" \
    "$root/raytracing-resources.mm" \
    "$root/raytracing-state-object.mm" \
    "$root/work-graph.mm" \
    "$root/submission.mm" \
    "$out/apple-runtime.o" \
    "$root/queue-bridge.mm" \
    "$root/device-service.mm" \
    "$root/gpupv-rpc.mm" \
    "$root/viewer-bridge.mm" \
    "$root/shader-compiler.mm" \
    "$root/root-signature.mm" \
    "$root/compute-pipeline.mm" \
    "$root/graphics-pipeline.mm" \
    "$root/query-heaps.mm" \
    "$root/gpu-clock.mm" \
    "$root/../transport/command-stream.cpp" "$root/../transport/worker-pipeline.cpp" \
    "$root/shader-bytecode-hash.cpp" \
    "$out/resolve-mode.o" "$out/barrier-scope.o" "$out/native-diagnostics.o" \
    -o "$out/libasb-metal-core.dylib"
for input in "$@"; do
    case "$input" in
        *.[sS]|*.[aA][sS][mM])
            printf '%s\n' 'Cannot link the Metal core: assembly inputs are not permitted.' >&2
            exit 1
            ;;
    esac
done
(
    for tool in metal metal-opt metal-as metal-link metallib; do
        if ! xcrun -sdk macosx -f "$tool" >/dev/null 2>&1; then
            printf 'Metal ray-tracing edge filter unavailable: %s not installed\n' "$tool" >&2
            printf '%s\n' 'static const std::array<unsigned char,0> inlineRayQueryFilter={{' '}};' \
                'static const std::array<RaytracingEdgeWrapper,0> edgeWrappers={{' '}};' \
                > "$out/raytracing-edge-filter.inc"
            exit 0
        fi
    done
    work="$(mktemp -d "$out/asb-metal-edge-XXXXXXXX")"
    trap 'rm -rf "$work"' EXIT
    clang++ -arch arm64 -std=c++17 -O2 -isysroot "$sdk" -Wall -Wextra -Werror \
        -isystem "$converter/include" "$root/link-raytracing-edge-filter.cpp" \
        -L"$converter/lib" -lmetalirconverter -Wl,-rpath,"$converter/lib" -o "$work/edge-filter"
    source="$root/raytracing-edge-filter.metal"
    xcrun -sdk macosx metal -std=metal3.2 -fno-fast-math -c "$source" -o "$work/edge.air"
    if xcrun -sdk macosx metal -std=metal3.2 -fno-fast-math -DASB_INLINE_RAY_QUERY_FILTER=1 -c "$source" -o "$work/inline.air" &&
        xcrun -sdk macosx metal-opt -verify "$work/inline.air" -o "$work/inline-verified.air" &&
        xcrun -sdk macosx metal-opt -S "$work/inline.air" -o "$work/inline.ll" &&
        grep -Eq '^define zeroext i1 @asb_next_intersection_query_instancing_triangle_data\(%struct\._intersection_query_t\* [^)]*\)' "$work/inline.ll" &&
        xcrun -sdk macosx metallib "$work/inline.air" -o "$work/inline.metallib"; then
        :
    else
        printf '%s\n' 'Metal inline ray-query filter unavailable' >&2
        rm -f "$work/inline.metallib"
    fi
    version="$(sw_vers -productVersion)"
    case "$version" in *.*.*) ;; *.*) version="$version.0" ;; *) version="$version.0.0" ;; esac
    "$work/edge-filter" prepare "$version" "$work"
    for ((index=0;index<=32;++index)); do
        air="$work/original$index.air"
        ir="$work/original$index.ll"
        xcrun -sdk macosx metal-opt -S "$air" -o "$ir"
        "$work/edge-filter" filter "$ir"
        xcrun -sdk macosx metal-as "$ir" -o "$air"
        xcrun -sdk macosx metal-link "$air" "$work/edge.air" -o "$work/linked.air"
        xcrun -sdk macosx metal-opt -verify "$work/linked.air" -o "$air"
        xcrun -sdk macosx metallib "$air" -o "$work/linked$index.metallib"
    done
    "$work/edge-filter" emit "$work" "$out/raytracing-edge-filter.inc"
)
shader_cache_identity="$(shasum -a 256 \
    "$root/shader-compiler.mm" "$root/shader-compiler.h" "$root/shader-bytecode-hash.cpp" \
    "$root/root-signature.h" "$root/root-signature.mm" "$root/native-format-record.h" "$root/format-table.c" \
    "$root/../transport/device-protocol.h" "$out/raytracing-edge-filter.inc" \
    "$converter/include/metal_irconverter/metal_irconverter.h" "$converter_library" |
    awk '{print $1}' | tr -d '\n' | shasum -a 256 | awk '{print $1}')"
printf '#define ASB_NATIVE_SHADER_CACHE_IDENTITY "%s"\n' "$shader_cache_identity" > "$out/native-shader-cache-identity.h"
utility_air=()
for unit in clear-kernels resolve-kernels raytracing-kernels work-graph-scheduler; do
    air="$out/$unit.air"
    xcrun -sdk macosx metal -std=metal3.2 -Werror -c "$root/$unit.metal" -o "$air"
    utility_air+=("$air")
done
xcrun -sdk macosx metallib "${utility_air[@]}" -o "$out/asb-gpu-utilities.metallib"
{
    printf '%s\n' '#include <cstddef>' 'extern "C" {' 'extern const unsigned char asbNativeUtilityBytes[]={'
    od -An -v -t u1 "$out/asb-gpu-utilities.metallib" | awk '
        {for(i=1;i<=NF;++i){printf "%s,",$i;if(++n%32==0)printf "\n"}}
        END {if(n%32)printf "\n"}'
    printf '%s\n' '};' 'extern const std::size_t asbNativeUtilitySize=sizeof(asbNativeUtilityBytes);' '}'
} > "$out/native-utility-library-data.cpp"
clang -arch arm64 -std=c11 -O2 -isysroot "$sdk" -D_DARWIN_C_SOURCE -Wall -Wextra -Werror \
    -c "$root/native-diagnostics.c" -o "$out/native-diagnostics.o"
clang -arch arm64 -std=c11 -O2 -isysroot "$sdk" -D_DARWIN_C_SOURCE -Wall -Wextra -Werror \
    -c "$root/resolve-mode.c" -o "$out/resolve-mode.o"
clang -arch arm64 -std=c11 -O2 -isysroot "$sdk" -Wall -Wextra -Werror \
    -c "$root/barrier-scope.c" -o "$out/barrier-scope.o"
clang -arch arm64 -std=c11 -O2 -isysroot "$sdk" -Wall -Wextra -Werror \
    -c "$root/format-table.c" -o "$out/format-table.o"
clang -arch arm64 -std=c11 -O2 -isysroot "$sdk" -D_DARWIN_C_SOURCE -Wall -Wextra -Werror \
    -c "$root/application-profiles.c" -o "$out/application-profiles.o"
clang++ -arch arm64 -std=c++17 -O2 -isysroot "$sdk" -fobjc-arc \
    -isystem "$converter/include" -c "$root/apple-runtime.mm" \
    -o "$out/apple-runtime.o"
clang++ "$@"
cp "$converter_library" "$out/"
clang++ -arch arm64 -std=c++17 -O2 -isysroot "$sdk" -fno-objc-arc \
    -Wall -Wextra -Werror -I"$root/../transport" \
    -isystem "$headers/microsoft-DirectX-Headers/include/wsl/stubs" \
    -isystem "$headers/microsoft-DirectX-Headers/include/directx" \
    -isystem "$converter/include" \
    -framework Foundation -framework Metal \
    -L"$out" -lasb-metal-core -Wl,-rpath,@executable_path \
    "$root/worker.mm" -lbsm -o "$out/asb-metal-gpu-worker"

clang -arch arm64 -std=c11 -O2 -isysroot "$sdk" -mmacosx-version-min=27.0 \
    -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -I"$root/../transport" \
    "$root/asb-gpu-launch.c" -lbsm -o "$out/asb-gpu-launch"

{
    printf '{'
    separator=''
    for name in asb-gpu-launch asb-metal-gpu-worker libasb-metal-core.dylib libmetalirconverter.dylib; do
        hash="$(shasum -a 256 "$out/$name" | awk '{print $1}')"
        printf '%s"%s": "%s"' "$separator" "$name" "$hash"
        separator=', '
    done
    printf '}\n'
} > "$out/sha256.json"
