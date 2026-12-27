#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEPS="$ROOT/third_party"
LIBTORRENT_VERSION="v2.0.12"
LIBTORRENT_DIR="$DEPS/libtorrent-2.0.12"
BOOST_VERSION="1.84.0"
BOOST_DIR="$DEPS/boost_1_84_0"
BOOST_ARCHIVE="$DEPS/boost_1_84_0.tar.gz"
BOOST_SHA256="a5800f405508f5df8114558ca9855d2640a2de8f0445f051fa1c7c3383045724"

mkdir -p "$DEPS"
if [[ ! -f "$LIBTORRENT_DIR/CMakeLists.txt" ]]; then
    git clone --depth 1 --branch "$LIBTORRENT_VERSION" --recurse-submodules --shallow-submodules \
        https://github.com/arvidn/libtorrent.git "$LIBTORRENT_DIR"
fi

PATCH="$ROOT/tools/libtorrent/ps5-arc4random.patch"
if git -C "$LIBTORRENT_DIR" apply --check "$PATCH" >/dev/null 2>&1; then
    git -C "$LIBTORRENT_DIR" apply "$PATCH"
fi

if [[ ! -f "$BOOST_DIR/boost/version.hpp" ]]; then
    [[ -f "$BOOST_ARCHIVE" ]] || curl --fail --location --retry 3 \
        "https://archives.boost.io/release/$BOOST_VERSION/source/boost_1_84_0.tar.gz" --output "$BOOST_ARCHIVE"
    echo "$BOOST_SHA256  $BOOST_ARCHIVE" | sha256sum -c - >/dev/null
    tar -xzf "$BOOST_ARCHIVE" -C "$DEPS"
fi

if [[ ! -f "$LIBTORRENT_DIR/CMakeLists.txt" || ! -f "$BOOST_DIR/boost/version.hpp" ]]; then
    printf '%s\n' 'Could not prepare libtorrent and Boost.' >&2
    exit 1
fi
printf 'libtorrent %s and Boost %s are ready.\n' "$LIBTORRENT_VERSION" "$BOOST_VERSION"
