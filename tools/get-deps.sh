#!/usr/bin/env bash
# Downloads the libraries the extractor uses into third_party/ (not in this repository), checks them
# against the checksums below and applies our one change. Run once, in Git Bash, Linux or WSL.
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p third_party && cd third_party

get() { # <url> <sha256>
    local f="${1##*/}"
    [ -f "$f" ] || curl -sSL -f -o "$f" "$1"
    echo "$2  $f" | sha256sum -c - > /dev/null || { echo "bad checksum: $f"; exit 1; }
    # Some archives hold links only their own tests use; Windows cannot create them
    case "$f" in *.bz2) python3 -c "import tarfile,sys; tarfile.open(sys.argv[1]).extractall('.', filter='data')" "$f" ;;
                 *) tar -xzf "$f" 2> /dev/null || true ;; esac
    echo "ok: $f"
}

get https://github.com/libarchive/libarchive/releases/download/v3.8.11/libarchive-3.8.11.tar.gz 900fe9fc7237c2b04f090f3c3648de8fe597525771f5035016537ce2d667d12b
get https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.8/mbedtls-3.6.8.tar.bz2 bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b
get https://github.com/madler/zlib/releases/download/v1.3.2/zlib-1.3.2.tar.gz bb329a0a2cd0274d05519d61c667c062e06990d72e125ee2dfa8de64f0119d16
get https://github.com/tukaani-project/xz/releases/download/v5.8.4/xz-5.8.4.tar.gz 0014c7886930454fe8bd4228665b51af55eeae560ea135c9c4cd33f55b2591d9
get https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3

python3 ../tools/patch_libarchive.py
cd ..
bash tools/get-torrent-deps.sh
echo "third_party is ready"
