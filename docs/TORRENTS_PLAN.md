# Torrents: the plan

Branch `feat/torrents`, off `main` at 2.1.0 plus the automatic connections fix. Written 21 Dec 2026.

**Status, 21 Dec:** steps 1, 3, 4 and 5 are done and pass on the PC; what they settled is in `docs/SPECS.md`, "Torrents". The ELF is about 17 MB. The probe of step 2 is ready on `spike/torrent-ps5` and was not run on the PS5 yet, so its table has no answers, and the rule for exFAT was only checked on the PC. Step 6 is the test on the PS5.

The maintainer asked for downloading torrents on the PS5 itself, with a good engine that also seeds, and a Torrents tab to follow them and stop seeding. The choices below were left to the agent. This replaces the decision of 5 Dec ("magnet links through TorBox, not torrent code"). TorBox stays as an option.

When a step is done, what it settled moves to `docs/SPECS.md`. This file is deleted before the release.

## What the user gets

1. Paste a magnet link, or a link to a `.torrent`, in the usual box. Or open a `.torrent` file from the phone, the PC or the Files tab.
2. A window shows the name, the files (all ticked), the size, the folder and the free space. Download starts it.
3. The new **Torrents** tab shows progress, speed, peers and time left.
4. When it finishes, a notification says so, and the torrent moves to **Seeding**. Install PKG, Extract and Open folder are right there.
5. The user stops seeding with one button, or it stops by itself at the ratio they chose. The files stay.
6. After a restart of the payload everything goes on from where it was, seeding included.

## The engine: libtorrent 2.1.3

libtorrent-rasterbar, by Arvid Norberg, is the engine of qBittorrent and Deluge. It is BSD licensed, which fits our GPL-3.0.

| Option | For | Against | Verdict |
|---|---|---|---|
| **libtorrent 2.1.3** (23 Nov 2026) | Magnets, DHT, PEX, uTP, encryption, UPnP and NAT-PMP, v1 and v2 torrents, resume data, disk access that can be replaced, made to be embedded | C++17, needs Boost headers, large | **Chosen** |
| libtransmission 4.x | Known to be light, takes mbedTLS | Asks for C++20 by default, plus libcurl, libevent and about ten bundled libraries. Written for Transmission's own programs | Second choice |
| aria2 | HTTP and torrents in one program | No uTP and no port mapping. It would be a second download manager inside ours | No |
| Our own engine in C | No new dependency | DHT, uTP, encryption, piece picking and seeding are years of work for others. PS5Torrent took this way and its 1.0 has no magnets, DHT, HTTPS or UDP trackers, or resume | No |

The objection of 5 Dec was that Boost and OpenSSL would have to be ported. It no longer holds:

- libtorrent needs only Boost's headers. Nothing of Boost has to be built (its CMake links `Boost::headers` alone; step 1 confirms it).
- The `ps5-payload-dev/pacbrew-repo` ports already build OpenSSL for the PS5, with `./Configure BSD-x86_64 no-tests no-apps no-shared`.

### What was checked on the PC, 21 Dec

Small programs built with our SDK (clang 18) compiled and linked:

- C++17 with exceptions, RTTI, `std::thread`, condition variables, `thread_local` and `std::filesystem`.
- `kqueue`, `getifaddrs`, `getaddrinfo`, `preadv`, `pwritev`, the route `sysctl`, `arc4random_buf`, `pthread_set_name_np`.
- Replacing `pthread_create` at link time, to give the threads of the library a bigger stack.

`getrandom` is missing, though libtorrent assumes it on BSD. With OpenSSL, libtorrent takes its random bytes from OpenSSL and never calls it. Its CMake turns that on, but we build without CMake, so our makefile has to define `TORRENT_USE_OPENSSL`, `TORRENT_USE_LIBCRYPTO` and `TORRENT_SSL_PEERS` itself.

Not checked: libtorrent itself was not downloaded or built, and linking does not prove that a call works on the console.

### Dependencies

All fetched by `tools/get-deps.sh` with fixed versions and checksums, as today, and listed in `docs/THIRD_PARTY.md`:

| Library | Version | Licence | Why |
|---|---|---|---|
| libtorrent-rasterbar | 2.1.3, SHA-256 `de05681acc564651211b4351af7d633a7a225587f0604611d657729dec299ae6` | BSD 3-clause | The engine |
| Boost, headers only | 1.93.0 | BSL-1.0 | Asio and what libtorrent uses |
| OpenSSL, static | 3.5.10 (the long-support line) | Apache-2.0 | HTTPS trackers, encryption, fast SHA-1 and SHA-256 |

If 2.1.3 fails on the console because of its disk code, 2.0.16 with `posix_disk_io` is the fallback. The rest of the plan does not change.

Build switches: `TORRENT_ABI_VERSION=100`, no WebTorrent, no I2P, no mutable torrents, no streaming, no logging, no mmap. WebTorrent alone would bring in libdatachannel and more attack surface.

The ELF is 3.4 MB now. It will grow by several MB; step 1 measures how much. The updater accepts up to 64 MB.

## Architecture

```
web/index.html  --HTTP-->  web.c  --C calls-->  torrent.h  -->  torrent.cpp  -->  libtorrent
                                                                     |
                                       settings.c, fs.c, log.c, json.c (C, as today)
```

- **`src/torrent.cpp` is the only C++ file of ours.** `src/torrent.h` is plain C with the prefix `tor_*`. No exception crosses it: every entry point catches and turns errors into a message.
- **`src/tor_rules.c`** holds the decisions that need no engine, so they are easy to test: when seeding stops, the write window, cleaning names, sharing the speed limit.
- `web.c` serves one request at a time, so nothing it calls may wait. The torrent thread keeps a copy of the state behind a mutex and refreshes it every second with `post_torrent_updates()`. The page reads that copy.

| Thread | Does |
|---|---|
| torrent | Ours. Commands from the page, alerts from libtorrent, seeding rules, saving |
| libtorrent network | All peers, trackers and DHT |
| libtorrent disk (4) and hashing (2) | Reads, writes and piece checks |

libtorrent makes its threads with the system's default stack, which is tiny on the PS5 (`util.h`). `pthread_create` is wrapped at link time to give 1 MB to any thread that does not ask for a size.

If libtorrent fails to start, the rest of the payload works as today and the tab says why.

### Settings the engine starts with

| Setting | Value | Why |
|---|---|---|
| Port | 28130, TCP and UDP | Away from 6881 to 6889, which some providers slow down. If taken, the next free one |
| UPnP and NAT-PMP | On, with a switch on the page | Without an open port there are fewer peers, above all to seed |
| DHT, PEX, local peers | On. Off by itself in private torrents | Magnets need DHT. libtorrent follows the private flag |
| Encryption | Accepted and offered, not required | Most peers |
| Connections | 200 in all | libtorrent's default. The limit of open files on the PS5 is not known: step 2 reads it |
| Downloading at once | 3 | The others wait in line |
| Seeding at once | 5 | The others wait their turn |
| Data waiting for the disk | 64 MB | The HTTP engine already uses up to 256 MB on USB drives |
| Stop message to trackers | 2 s | A newer copy waits 10 s for this one to leave |

## Drives: the hardest part

Torrents write in random order. exFAT has no sparse files, and that already cost us issue 7: a write far past the end of the file makes the drive fill the gap with zeros while everything waits.

**Internal drive:** pieces go where they belong, in any order, as libtorrent does by default.

**exFAT and FAT32** (`fs_writes_in_order()` already tells which):

1. Pieces are asked for in order, inside a window that starts at the first missing piece. The window is 256 MB, or 16 pieces if they are bigger.
2. The window moves on every finished piece, so it never runs out and libtorrent never takes the torrent for finished.
3. If the first missing piece has nobody to give it for 60 s, the window doubles, so that a rare piece does not stop the rest. The price is a larger gap to fill.
4. The swarm gets rarer pieces a little later from us. It is the price of not choking the drive.

Step 2 measures this on a real USB drive against one alternative: filling the file with zeros in the background, then writing in any order. The faster one stays, and the other is not written.

Other rules about files:

- **Names.** Off Windows, libtorrent leaves characters that exFAT refuses, such as `:` and `?`. Every name goes through `fs_clean_name` and is given as `renamed_files`. This is done on every drive, so a torrent can be moved later.
- **Links.** A torrent may carry symbolic links. They are never created: they could lead out of the allowed roots.
- **Folder.** `fs_resolve` checks it, as in every download.
- **Space.** The ticked files plus 256 MB must fit before it starts. When the drive fills up in the middle, the torrent pauses and says so.
- **FAT32.** A file over 4 GB is refused before starting.
- **Something with that name exists.** It is checked against the torrent. If pieces match, it goes on from there, and this is also how to seed something already on the drive. If nothing matches, the torrent goes to `<name> (1)`. A file that is not from the torrent is never written over.

## Seeding

- **On by default, with an end.** Seeding starts when the download ends and stops at ratio 1.0: what was received was given back. The choices are 0.5, 1.0, 2.0, "until I stop it" and "do not seed".
- libtorrent does not stop at a ratio, it only lowers the priority. Our thread does the stopping.
- Each torrent has **Stop seeding** and **Seed again**, and can have its own ratio.
- **Upload limit**, 2 MB/s at first, so that seeding does not ruin an online game. It can be changed, or removed.
- **It does not hold the console awake** at first. A switch turns that on. Downloading always does, as today.
- **It does not block an update.** The new copy goes on seeding.

### Files that are being seeded

Moving the finished file where it belongs is part of the main path, so seeding cannot get in the way:

- **Move or rename** in the Files tab: the torrent lets go of the files, the operation runs, and seeding goes on from the new place. If only a part of the torrent was moved, seeding stops and the tab says why.
- **Delete:** the usual confirmation also says that it is being seeded. Seeding ends.
- **Install and extract:** they only read, so seeding goes on.
- A torrent still **downloading** keeps its files locked, as a download does.

## The Torrents tab

Second in the menu, after Downloads: `Downloads · Torrents · Saved · Files · Install PKG · Help`. A small number on it says how many are active.

**At the top:** total download and upload speed, whether the port is open (`Open`, `Closed: it works, with fewer peers`), and the settings: upload limit, stop seeding at, keep awake while seeding, open the port on the router.

**Add:** a box for a magnet or a `.torrent` link, and a button to open a `.torrent` file.

**Three lists:**

| List | Each one shows | Buttons |
|---|---|---|
| Downloading | Progress, speed down and up, peers and seeds, time left | Pause, Resume, Details, Remove |
| Seeding | Upload speed, total sent, ratio and its goal, peers, for how long | Stop seeding, Install, Extract, Open folder, Details, Remove |
| Finished | Size, date, final ratio, why seeding stopped | Seed again, Install, Extract, Open folder, Remove |

**States:** getting the details, waiting for your choice, checking, downloading, no peers, in line, paused, seeding, waiting to seed, finished, failed, files missing.

**Details:** files with their progress and a tick on each, trackers with the last answer of each, peers (count, and how many are seeds), hash, and "Check the files again".

**Remove** asks: keep the files (the default), or delete them too. Deleting always needs its own confirmation, as the hard rule says.

A magnet pasted in the Downloads tab opens the same window and then the Torrents tab. On the TV everything works with the controller.

**The first torrent ever** asks once: "Other people sharing this torrent can see your IP address. Only download what you have the right to." Nothing connects before the answer.

### TorBox

With a key saved, "Use TorBox" comes ticked for magnets, so nothing changes for who uses it, but it can now be unticked. The page remembers the choice. Without a key, a magnet uses the new engine instead of being refused.

## API

| Route | Does |
|---|---|
| `POST /api/torrents` | `{link, dir}`: a magnet, or an http(s) link to a `.torrent`. Returns the id |
| `POST /api/torrents/file?dir=` | The bytes of a `.torrent`, up to 10 MB |
| `POST /api/torrents/open` | `{path, dir}`: a `.torrent` on a drive |
| `GET /api/torrents/<id>` | Files, trackers, peers and hash |
| `POST /api/torrents/<id>/start` | `{files, dir}`: the answer to the window |
| `POST /api/torrents/<id>/files` | `{files}`: change which files are wanted |
| `POST /api/torrents/<id>/pause`, `/resume`, `/check` | As they say |
| `POST /api/torrents/<id>/seed` | `{on, ratio?}`: seed again, or stop |
| `DELETE /api/torrents/<id>?files=0\|1` | Remove, and delete the files too with `1` |
| `POST /api/torrents/settings` | `{up_limit, ratio, keep_awake, map_port, accepted}` |

`/api/state` gets `torrents`, a short list, and `torrent`, with the speeds, port and settings. Files and peers are only in the route of one torrent, because every open page asks for the state each second.

`web.c` cuts request bodies at 1 MB without saying so, and gives no length. The `.torrent` route needs its own limit, the real length, and an error when it is too big.

## Data on the console

| Path | What |
|---|---|
| `/data/ps5dm/torrents.json` | Our list: folder, dates, ratio goal, why it stopped |
| `/data/ps5dm/torrents/<hash>.resume` | What libtorrent needs to go on, with the torrent itself inside |
| `/data/ps5dm/torrents/session` | DHT nodes, so the next start finds peers sooner |
| `/data/ps5dm/roots.pem` | Our Mozilla roots, for OpenSSL to check HTTPS trackers |

Saved on every change of state, every minute while something downloads, and on the way out. Written to a temporary file and renamed. After a crash, at most a minute of pieces is checked again.

## What changes in the rest of the project

| Where | Change |
|---|---|
| `main.c` | Starts and stops the engine. Downloading counts as busy, seeding does not. After rest mode, `reopen_network_sockets()` |
| `fs.c` | "Let go" and "go on" around a move, rename or delete |
| `dl.c`, `settings.c` | The speed limit holds for HTTP and torrents together: torrents get what HTTP leaves, never less than a tenth |
| `web.c`, `web/index.html` | Routes, tab, window, texts in the seven languages |
| `ui_text.c` | "Torrent finished", "Torrent failed" |
| `pkg.c` | The search skips packages of a torrent that has not finished |
| `saved.c` | A saved magnet follows the same choice between TorBox and here |
| Report | Counts, states and settings. Never names, hashes, magnets, trackers or peers |
| `tools/mock_server.py` | Fake torrents in every state |
| `Makefile`, `tools/mk/*.mk`, `tools/get-deps.sh` | C++, the three libraries, and C++ warnings as errors in our file only |

**Log:** the first 8 characters of the hash and our id. Never a magnet, a tracker address with its path (it often carries the user's key), or a peer's IP.

### Rules that have to change

These go in with the code, in the same branch:

- `AGENTS.md`, hard rule on hosts, a fifth exception: *"the trackers, DHT nodes and peers of a torrent the user added, only after they accepted the notice about their IP address, as `docs/SPECS.md` says in 'Torrents'"*. DHT starts with `dht.libtorrent.org`.
- `AGENTS.md`, code style: C++17 only in `src/torrent.cpp`.
- `docs/SPECS.md`: torrents leave "Out of scope", and the decision of 5 Dec is marked as replaced.
- `README.md`: "torrents without TorBox do not work" goes away, and what peers can see comes in.

## Steps

Each step ends with the gate green and a push. Two test builds for the PS5 are planned, so that the maintainer is not asked to test small pieces.

### 1. The engine builds

- `get-deps.sh` fetches the three libraries. They build for the PC and for the PS5.
- A test with two sessions on the PC, one giving and one taking, checks a file byte for byte.
- **Done when** the PS5 ELF links with libtorrent in it, without warnings in our code, and the size is written here.
- **Stop if** libtorrent needs deep changes to build. Then the same is tried with 2.0.16, and after it libtransmission.

### 2. First PS5 build: does the console let it work?

A separate program, not the payload, on its own branch that is never merged, as the HTTPS spike was. It runs alone, writes everything to the log, and answers all of this in one go:

| Question | Why it matters |
|---|---|
| Do C++ exceptions and threads work? | Everything. PS5Torrent, another project, has a report of a crash (SIGILL) on 13.60 |
| Does `kqueue` work with sockets? | Asio is built on it. If not, it can use `select`, up to 1024 sockets |
| UDP, DNS, DHT? | Magnets, and most public trackers |
| Do connections come in? Does UPnP open the port? | Seeding |
| Do our roots work in OpenSSL? | HTTPS trackers |
| Limits of open files and memory? | How many peers |
| Speed and processor use, internal and USB? | Choices of the disk threads |
| USB: window or filling with zeros? | The rule for exFAT |

The maintainer pastes the magnet of a Linux image, once for the internal drive and once for the USB drive.

**Done when** every row has an answer written here. If something fails, the plan is corrected before more code is written.

### 3. The engine in the payload

`torrent.h`, `torrent.cpp`, `tor_rules.c`: add, choose files, pause, resume, seed, stop, remove, save, go on after a restart. The exFAT rule chosen in step 2.

**Done when** the host tests below pass.

### 4. Routes and the tab

Routes, mock server, tab, window, the notice, seven languages, light and dark, phone and TV.

**Done when** every state was seen in the browser with the mock, and a real torrent was downloaded and seeded by the PC build.

### 5. The rest of the payload

Moves and deletes, PKG, extraction, speed limit, TorBox, saved links, update, awake, report. Then `SPECS.md`, `AGENTS.md`, `README.md` and `THIRD_PARTY.md`.

### 6. Second PS5 build: the whole path

One build, one list:

1. A magnet with several files to the internal drive, leaving one file out.
2. A `.torrent` opened from the phone, to the USB drive.
3. An HTTP download at the same time, with a speed limit.
4. Pause, resume, and restart the payload in the middle.
5. It finishes, seeds, and somebody takes data from it. Stop it by hand, seed again.
6. Move the finished file while it seeds. Install a PKG and extract an archive from it.
7. Remove one keeping the files, and one deleting them.
8. A few hours seeding with a game open: memory, crashes, and whether the game suffers.

The measured speeds go to the table in `SPECS.md`. After the maintainer confirms, it is merged. The release is made only when they ask.

## Tests on the PC

`tests/test_torrent.c`, with two real sessions over `127.0.0.1`. DHT, local peers and port mapping are off, so nothing leaves the PC:

- A torrent of several files arrives byte for byte, and one left out is not written.
- Paused, closed and opened again, it goes on without fetching what it had.
- Finished, it seeds: a third session takes everything from it. It stops at the ratio.
- Moved while it seeds, it goes on seeding from the new place.
- A wrong piece is refused and fetched again.
- An existing file that is not from the torrent is left alone.
- Removing keeps the files, and deletes them only when told to.

`tests/test_tor_rules.c`: the window never passes its limit and always moves, names for exFAT, names that try to leave the folder, when seeding stops, how the speed limit is shared.

A `.torrent` comes from strangers, so broken ones are tested too: cut short, huge, with paths such as `../../`, and with links.

## Risks

| Risk | Chance | What is done |
|---|---|---|
| Something in the PS5's network or threads does not work as on FreeBSD | Medium | Step 2 finds out before the real work |
| USB drives slow or choking | Medium to high | The window, measured against filling with zeros |
| Many connections disturb the game or the network | Medium | 200 at most, limits on the page, uTP gives way to other traffic |
| The new disk code of libtorrent 2.1 (its source still calls it experimental) | Low to medium | Tests byte for byte, every piece is hashed, 2.0.16 as the fallback |
| Provider blocks the port or there is no public IP | High for some people | It still downloads and seeds through connections going out. The tab says the port is closed |
| Slower builds and a larger ELF | Certain | The libraries are built once and kept |
| Security holes in libtorrent or OpenSSL | Certain over time | Versions in one place, checked at every release |

## Left out for now

- Searching for torrents, RSS, and creating torrents.
- A proxy or a VPN. libtorrent has SOCKS5, and it can come later if people ask.
- Hours of the day for seeding.
- Downloading in rest mode. The console cuts the network.
- Extracting or installing by itself when a torrent ends. The project always leaves that to the user.
