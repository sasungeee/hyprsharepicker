#!/usr/bin/env bash
set -euo pipefail

project_root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
binary=${1:-"$project_root/build/hyprsharepicker"}
output_dir=${2:-"$project_root/dist"}
linuxdeploy=${LINUXDEPLOY:-linuxdeploy-x86_64.AppImage}
appdir="$project_root/AppDir"

if [[ $(uname -m) != x86_64 ]]; then
    printf 'AppImage packaging currently supports x86_64 only.\n' >&2
    exit 1
fi
if [[ ! -x $binary ]]; then
    printf 'Executable not found: %s\n' "$binary" >&2
    exit 1
fi
if ! command -v "$linuxdeploy" >/dev/null 2>&1 && [[ ! -x $linuxdeploy ]]; then
    printf 'linuxdeploy not found: %s\n' "$linuxdeploy" >&2
    exit 1
fi

mkdir -p "$output_dir"
rm -rf "$appdir"

export LDAI_OUTPUT="$output_dir/hyprsharepicker-linux-x86_64.AppImage"
export OUTPUT="$LDAI_OUTPUT"
export APPIMAGE_EXTRACT_AND_RUN=1

"$linuxdeploy" \
    --appdir "$appdir" \
    --executable "$binary" \
    --desktop-file "$project_root/packaging/hyprsharepicker.desktop" \
    --icon-file "$project_root/packaging/hyprsharepicker.svg" \
    --output appimage

chmod +x "$LDAI_OUTPUT"
(
    cd -- "$output_dir"
    sha256sum "$(basename -- "$LDAI_OUTPUT")" >"$(basename -- "$LDAI_OUTPUT").sha256"
)
