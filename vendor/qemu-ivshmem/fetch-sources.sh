#!/usr/bin/env bash
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
PIN="$HERE/source-version.json"
FORK="$(plutil -extract repository raw -o - "$PIN")"
REVISION="$(plutil -extract revision raw -o - "$PIN")"
SRC="$HERE/qemu-build/qemu-src/asb-qemu"
OUT="$HERE/qemu-build/source-mirror"
mkdir -p "$SRC" "$OUT"
if [ ! -e "$SRC/.git" ]; then
    git -C "$SRC" init
    git -C "$SRC" remote add origin "$FORK"
fi
git -C "$SRC" cat-file -e "$REVISION^{commit}" 2>/dev/null || git -C "$SRC" fetch --depth 1 "$FORK" "$REVISION"
git -C "$SRC" archive "$REVISION" contrib/appsandbox/source-mirror | tar -xf - -C "$OUT" --strip-components=3
printf 'Corresponding source mirrored from QEMU revision %s into %s\n' "$REVISION" "$OUT"
