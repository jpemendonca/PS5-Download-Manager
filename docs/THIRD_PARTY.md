# Third-party components

PS5 Download Manager is GPL-3.0-or-later. The parts below come from elsewhere.

## BlueBird (GPL-3.0-or-later)

From BlueBird, the maintainer's sibling project, which took them from OmniPad CE:

- `src/log.c`, `src/log.h`: unchanged but for the kernel log tag.
- `src/util.c`, `src/launcher.c`, `src/ui_text.c`, `src/web.c`, `src/main.c`: adapted (names, paths, texts, routes).
- `tools/embed_web.py`, `tools/check_i18n.py`, `tools/mk/ps5.mk`, `Makefile`: adapted.

## Mozilla root certificates (MPL-2.0)

`assets/certs/mozilla-roots.pem` holds the root certificates Mozilla trusts for websites, as shipped by Ubuntu's `ca-certificates` package (version 20260601~26.04.1, 121 roots). The payload embeds them because the PS5 gives a payload no certificate store of its own. Refresh the file with each release from a current `ca-certificates`:

```bash
cat /usr/share/ca-certificates/mozilla/*.crt > assets/certs/mozilla-roots.pem
```

The certificate data is under the [Mozilla Public License 2.0](https://www.mozilla.org/MPL/2.0/).

## Extraction libraries

Fetched by `tools/get-deps.sh` with fixed versions and checksums, and linked into the ELF:

| Library | Version | Licence |
|---|---|---|
| [libarchive](https://github.com/libarchive/libarchive) | 3.8.11, with the two changes in `tools/patch_libarchive.py` | BSD 2-clause |
| [mbedTLS](https://github.com/Mbed-TLS/mbedtls) | 3.6.8 | Apache-2.0 or GPL-2.0-or-later |
| [zlib](https://github.com/madler/zlib) | 1.3.2 | zlib |
| [liblzma (XZ Utils)](https://github.com/tukaani-project/xz) | 5.8.4 | 0BSD |
| [zstd](https://github.com/facebook/zstd) | 1.5.7 | BSD 3-clause |

## Torrent engine

Fetched by `tools/get-deps.sh` with fixed versions and checksums, and linked into the ELF:

| Library | Version | Licence |
|---|---|---|
| [libtorrent-rasterbar](https://github.com/arvidn/libtorrent) | 2.1.3, with the three changes in `tools/patch_libtorrent.py` | BSD 3-clause |
| [Boost](https://github.com/boostorg/boost), headers only | 1.93.0 | BSL-1.0 |
| [OpenSSL](https://github.com/openssl/openssl) | 3.5.10 | Apache-2.0 |
