#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SDK="${PS5_PAYLOAD_SDK:-/opt/ps5-payload-sdk}"
BUILD="$ROOT/build/ps5/libtorrent"
JOBS="${PS5DM_BUILD_JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}"

if [[ ! -x "$SDK/bin/prospero-cmake" || ! -f "$SDK/toolchain/prospero.cmake" ]]; then
    printf 'PS5 Payload SDK with prospero-cmake not found at %s\n' "$SDK" >&2
    exit 1
fi
bash "$ROOT/tools/get-torrent-deps.sh"
"$SDK/bin/prospero-cmake" -S "$ROOT/tools/libtorrent" -B "$BUILD" \
    -DCMAKE_TOOLCHAIN_FILE="$SDK/toolchain/prospero.cmake" \
    -DLIBTORRENT_SOURCE_DIR="$ROOT/third_party/libtorrent-2.0.12" \
    -DBOOST_ROOT="$ROOT/third_party/boost_1_84_0"
cmake --build "$BUILD" --target torrent-rasterbar -j"$JOBS"
