#!/usr/bin/env bash
# Downloads the libraries of the extractor and of the torrent engine into third_party/ (not in this repository),
# checks them against the checksums below and applies our changes. Run once, in Git Bash, Linux or WSL.
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p third_party && cd third_party

fetch() { # <url> <sha256>
    local f="${1##*/}"
    [ -f "$f" ] || curl -sSL -f -o "$f" "$1"
    echo "$2  $f" | sha256sum -c - > /dev/null || { echo "bad checksum: $f"; exit 1; }
}

get() { # <url> <sha256>
    local f="${1##*/}"
    fetch "$1" "$2"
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

# The torrent engine: only what is compiled. All of Boost is 50 000 files, and only its headers are used.
fetch https://github.com/arvidn/libtorrent/releases/download/v2.1.3/libtorrent-rasterbar-2.1.3.tar.gz de05681acc564651211b4351af7d633a7a225587f0604611d657729dec299ae6
fetch https://github.com/boostorg/boost/releases/download/boost-1.93.0/boost-1.93.0-b2-nodocs.tar.xz 1baff5ff15cf3a36b09711761b2487bab4ad8a32b752419e60ea0c99ee04320f
fetch https://github.com/openssl/openssl/releases/download/openssl-3.5.10/openssl-3.5.10.tar.gz 809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
LT=libtorrent-rasterbar-2.1.3
tar -xzf $LT.tar.gz $LT/src $LT/include $LT/deps/try_signal $LT/LICENSE
echo "ok: $LT.tar.gz"
tar -xJf boost-1.93.0-b2-nodocs.tar.xz boost-1.93.0/boost boost-1.93.0/LICENSE_1_0.txt
echo "ok: boost-1.93.0-b2-nodocs.tar.xz"
SSL=openssl-3.5.10
tar -xzf $SSL.tar.gz --exclude="$SSL/test/*" --exclude="$SSL/doc/*" --exclude="$SSL/demos/*" --exclude="$SSL/fuzz/*" $SSL
# Its Configure reads the build.info of the folders left out too
tar -xzf $SSL.tar.gz --wildcards "$SSL/test/*build.info" "$SSL/doc/*build.info*" "$SSL/demos/*build.info" "$SSL/fuzz/*build.info"
echo "ok: $SSL.tar.gz"

python3 ../tools/patch_libarchive.py
python3 ../tools/patch_libtorrent.py
echo "third_party is ready"
