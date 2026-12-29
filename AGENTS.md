# AGENTS.md

PS5 Download Manager is a payload for jailbroken PS5 consoles, written in C. The user pastes a link on a web page served by the console, and the PS5 downloads the file straight to a folder it chooses, using several connections at once to go faster. A small file manager on the same page lets the user pick folders, move, copy and delete. It also extracts archives and installs PKGs.

This project is developed by AI agents with one human, the maintainer, who tests on a real PS5. This file is the source of truth for agents. `CLAUDE.md` only points here.

It is a sibling of OmniPad CE (`../Omnipad`) and BlueBird (`../BlueBird`). The payload shell comes from there: log, notifications, the dashboard server, the Media tab tile and the build. ProsperoMgr (github.com/notmaj0r/ProsperoMgr) is a reference for how a PS5 file manager behaves. Never copy its code.

## The main path

Every change is judged against this path, as the user walks it:

1. Download `PS5-Download-Manager.elf` from the GitHub release.
2. Send it to the PS5 with a payload loader and start it. The notification "PS5 Download Manager running" appears, with the address of the page.
3. Open the page: the tile in the Media tab, or `http://<PS5_IP>:8130` on a phone or PC.
4. Paste a link, pick a folder, press Download. The download shows its speed and progress, and a notification says when it is done.
5. Open the file manager, move the file where it belongs, delete what is not needed.

## Read before working

- `docs/SPECS.md`: architecture, contracts, decisions and the build order. Read the section for the area you touch.
- `README.md`: what users are told. Keep it true when behaviour changes.

## How work is done

1. Understand the request. If it touches behaviour on the console, read the PS5 log first (see "Reading the PS5").
2. Work on a branch named `feat/...` or `fix/...` off `main`. `main` only holds what was validated on the PS5.
3. Change the code following "Code style" below.
4. Run the quality gate.
5. Build a test ELF and hand it to the maintainer. Say plainly what was checked on the PC and what still needs the PS5.
6. Commit in Conventional Commits, one logical change per commit, and push the branch after each commit. The maintainer wants every change on GitHub as it is made.
7. When the maintainer confirms it works on the PS5, merge into `main` (fast-forward), push, and delete the branch.

Code that was written is not a path that was walked. Only the maintainer's test on the PS5 counts as walked.

## Quality gate

Run it in WSL Ubuntu, with the PS5 payload SDK in `/opt/ps5-payload-sdk`. Once per checkout: `bash tools/get-deps.sh`, and `python tools/make_test_archives.py` on Windows with WinRAR and 7-Zip installed.


```bash
make test
```

```bash
export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk && make
```

Both must pass, and the payload build must have no warnings. If you changed `web/index.html`, also check that its `<script>` parses with `node --check` and look at the page in the browser pane with the mock server.

The gate never runs on a PS5. It does not prove that a download is fast on the console, that HTTPS works on every firmware, or that a file operation behaves on exFAT. A green gate is required, but it is not proof that the product works.

## Test builds and releases

- Test build: `make -f tools/mk/ps5.mk VERSION=<x.y.z-label> BUILD_NUM=<n>`. Rename the output to `dist/PS5-Download-Manager-b<n>-test-<topic>.elf` and remove copies it supersedes.
- `dist/` holds one ELF: the test build handed over last. After every gate run or build, delete every other `.elf` there without being asked: older test builds, builds left by other sessions, the gate's `PS5-Download-Manager.elf` and its versioned copy. The maintainer should never have to ask for this. Only during a release does `PS5-Download-Manager.elf` stay, until it is uploaded. Files that are not ELFs are left alone.
- Release: only when the maintainer asks for one in the chat. Bump `src/version.h`, run the full gate after `make -f tools/mk/ps5.mk clean`, tag `vX.Y.Z` on `main`, and run `gh release create` with `dist/PS5-Download-Manager.elf`. Never mark it as a pre-release. Release notes in English and positive, listing as tested only what was tested on the PS5. Anything left open goes to the maintainer in the chat.

## Reading the PS5

- The agent cannot send payloads. The maintainer sends and starts them.
- The page and API are at `http://<PS5_IP>:8130`. `GET /api/state` returns the downloads and file jobs. `GET /api/log` returns the last 32 KB of the log; page with `?since=<offset>` following the `X-Log-Offset` header.
- A PS5 that answers ping while port 8130 times out usually means the IP changed. Ask the maintainer for the current one.

## Hard rules

- **The file manager only works inside the allowed roots** listed in `docs/SPECS.md`. Every path is resolved and checked before any operation. System folders are never written to or deleted.
- **Nothing is deleted without the user confirming it on the page.** There is no recycle bin on the PS5.
- Never inject into or patch system processes, and never read one's memory outside "Link of an open page". Never stop or kill another app's process: the payload replaces only its own running copy, found by its pid file.
- Never send anything to a host the user did not paste. Five exceptions: links found on a page that a link of the user opened on the PS5, as `docs/SPECS.md` says in "Link of an open page"; `api.torbox.app` with the file links it gives, only after the user saved a TorBox key on the page, as `docs/SPECS.md` says in "TorBox"; the report the user sends from the page to the maintainer's diagnostics API, only when they confirm it, as `docs/SPECS.md` says in "Reports"; the trackers, DHT nodes and peers of a torrent the user added, only after they accepted the notice about their IP address, as `docs/SPECS.md` says in "Torrents"; and the payload's own updates from this repository's latest GitHub release, as `docs/SPECS.md` says in "Updates". No telemetry.
- No warnings in the payload build. Fix the code, don't suppress the warning.
- Never bypass the gate, and never commit with it red.
- No new dependency or vendored code without the maintainer asking for it. Vendored code keeps its licence and is listed in `docs/THIRD_PARTY.md`.
- Nothing goes in without a caller. A function or route that production code never calls is not done. A test does not count as a caller.
- Never add `Co-Authored-By` or any other AI authorship line to commits, PRs or releases.
- Do not change files you were not asked to change. If a change outside the scope looks necessary, say so first.

## Code style

Only rules you can check by reading a diff.

- Everything in the project is in English: code, comments, logs, docs, commits and releases. Text the user reads (page and notifications) is in English, Portuguese, Spanish, French, German, Russian and Japanese, the languages of OmniPad, following the console's language, with English for any other.
- C11, `-Wall -Wextra`, no warnings. `src/torrent.cpp` alone is C++17, because libtorrent is; no exception leaves it. `snake_case` for functions and variables, `UPPER_CASE` for macros. Public functions carry their module prefix (`dl_*`, `fs_*`, `web_*`). Everything used by one file only is `static`.
- One `.h` per module, holding only what other modules call, with a one-line comment per declaration.
- Code that needs the PS5 goes inside `#ifdef __PROSPERO__`, with a host stub in `#else`, so the file still builds for host tests.
- Comments only when the why is not obvious. When the console forced a decision, say what was seen and when: `/* ... (PS5, 3 Dec) */`.
- Logging: `log_line("<module>: ...")`. Log what happened and the values that explain it. Never log full URLs with query strings: they often carry tokens. Log the host and path only.
- Errors: functions return `0`/`1` (or `-1`/`0`) and log the cause where it happened. A failed download or file job ends in an error state the page shows, never silently.
- Dashboard (`web/index.html`): one self-contained file, no external requests, no build step. Every visible string in each language of `I18N` (`tools/check_i18n.py` checks them against `I18N.en`). Works in light and dark theme, at phone width, and on the PS5 browser.
- Tests: plain C, a `main` that prints `<name>: N checks, M failures` and returns non-zero on failure, added to the `host-test` target. Name `test_<function>_<scenario>_<behaviour>`, with `/* arrange */`, `/* act */`, `/* assert */` comments.
- Git: Conventional Commits in English (`feat:`, `fix:`, `docs:`, `refactor:`, `test:`, `chore:`), one logical change per commit.

## Repository map

| Path | What it is |
|---|---|
| `src/main.c` | Start-up, single instance, shutdown, start notification. On the PC it runs from `$PS5DM_HOME` for browser checks |
| `src/dl.c` | Download queue and engine: probe, segments, workers, split rule, refused connections, resume state |
| `src/resolve.c` | Page links of known sites: where the file itself is |
| `src/http.c` | HTTP/HTTPS client over `libSceHttp` with the embedded roots; host build uses plain sockets and HTTP only |
| `src/fs.c` | File manager: roots, path checks, list, mkdir, rename, copy, move, delete, job worker |
| `src/web.c`, `web/index.html` | Page server, HTTP API, and the single-file page (embedded at build time) |
| `src/history.c` | Finished and cancelled downloads, and where each file is now |
| `src/saved.c` | Links saved to download later, with their descriptions |
| `src/update.c` | Self-update: the latest GitHub release, its check, and the hand-over to the new copy |
| `src/arc*.c`, `src/extract.c` | Archives: parts and decryption as one plain file, and the extraction job over libarchive |
| `src/exhistory.c` | Past extractions and the packages that came out of them |
| `src/pkg.c` | Packages: what they are, the search for them, and the installation queue |
| `src/catch.c` | Opens a site's page on the PS5 and finds the file's link |
| `src/torrent.cpp`, `src/torrent.h` | Torrents: the list, libtorrent's session, seeding, and the files it holds. C++ behind a C header |
| `src/stream.c` | A package installed while its torrent downloads: the local server the PS5's installer reads, and the hand-over |
| `src/tor_rules.c` | Torrent decisions that need no engine: when seeding ends, the write window, names, the share of the speed limit, what stays of a package that is not kept |
| `src/torbox.c` | Magnet links through the user's TorBox account: what it downloads, and the file links it gives |
| `tools/mk/deps.mk`, `src/deps/`, `tools/get-deps.sh` | The extraction libraries: how they are fetched and built |
| `tools/mk/torrent.mk`, `tools/patch_libtorrent.py` | libtorrent, Boost's headers and OpenSSL: how they are built, and our four changes to libtorrent |
| `src/settings.c` | Speed limit and favourite folders |
| `src/json.c` | Small JSON reader and writer for the API and the saved state |
| `src/launcher.c` | Media tab tile (`PSDM00001`) |
| `src/log.c`, `src/ui_text.c`, `src/util.c` | Log file, notifications and their texts, clock and threads |
| `assets/certs/mozilla-roots.pem` | Mozilla root certificates, embedded in the ELF |
| `assets/launcher/icon0.png` | Tile icon, a finished 512x512 picture from the maintainer: replace it, never redraw it |
| `tests/` | Host tests (`make test`) |
| `tools/` | Embedder, i18n check, mock page server (`python tools/mock_server.py`) |
