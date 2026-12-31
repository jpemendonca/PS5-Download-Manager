# SPECS.md

## Product

PS5 Download Manager runs as a payload on a jailbroken PS5. It downloads files from a pasted link straight to the console's storage, faster than a plain download by using several connections at once, and has a small file manager to put the files where they belong.

In scope:
- Direct HTTP and HTTPS links, with several connections per file when the server allows it. This includes file hosts whose direct link is made in the browser and carries a token: the user solves the captcha on a PC or phone and pastes the direct link.
- Page links of Pixeldrain, MediaFire, Google Drive, Dropbox and GitHub (blob pages). See "Page links".
- A queue: pause, resume, cancel, retry, and replace the link of a paused or failed download (host tokens expire). Downloads survive a payload restart. Rest mode does not keep them going: the console cuts the network, freezes the payload within seconds, and can crash when it wakes (report 6MFA, 18 Dec). The Help tab says so.
- A file manager inside the allowed roots: browse, new folder, rename, copy, move, paste, delete.
- A page of a site that needs a click or a captcha, opened in the PS5's browser, whose file link is then found for the user. See "Link of an open page".
- Installing PKGs from the allowed roots, always started by the user. See "PKGs".
- A cookie, Authorization, Referer and User-Agent for a link, taken from a "Copy as cURL" command pasted in the link box. It is not advertised.
- A speed limit for all downloads together, and favourite folders.
- Keeping the console awake while a download or a file job runs.
- Extraction of zip, rar (4 and 5), 7z, tar, tar.gz and tar.xz archives, with a password and in parts. It is always started by the user, never on its own.
- A page on port 8130, also reachable from a Media tab tile, usable from a phone, a PC or the PS5 browser.
- Page and notifications in English, Portuguese, Spanish, French, German, Russian and Japanese, following the console's language (English for any other). The page can also be switched by hand.

Out of scope:
- Mega, and signing in to sites. A link that needs the browser's cookies is taken with them, pasted by the user.
- Saves, payload loading, or anything else ProsperoMgr does beyond files and PKGs.
- Uploading files from the PC to the console.

## Why it is faster

Many servers limit the speed of each connection. A download manager opens several connections to the same file, and each asks for its own part with `Range: bytes=start-end`. The engine works like this:

1. Probe: a `GET` with `Range: bytes=0-0`. A `206` with `Content-Range` gives the size and says ranges work. A `200` means no ranges, and the file comes over one connection.
   A web page (HTML, or a body that starts like one) is refused here, before anything on disk is touched: people paste the page's link instead of the file's. HTML sent as a file with another kind of name is taken.
2. Split the file into N segments, one per connection (default 32, set per download, max 64).
3. Each worker downloads its segment and writes it at its offset with `pwrite`.
4. When a worker finishes, it takes the second half of the largest segment still running, if that half is above a minimum size (1 MiB). Fast connections end up doing more of the file, and the end of the download is not stuck on one slow connection.
5. A failed connection retries its segment from where it stopped, with backoff. Too many failures in a row mark the download as failed.
6. Servers that limit connections per client (file hosts do) answer the extra ones with `403`, `429` or `503`, or cut them. Then the download goes on with the connections that work, their segments taken over by the split rule, and the page and log show how many the server accepted. The download only fails when no connection works.
7. On a drive without sparse files (exFAT and FAT32: every USB drive, and any folder whose filesystem says so), the file is written from start to end. A write past the end of such a file first fills the gap with zeros, so the last segment of a fresh file made the drive zero most of it while every connection waited: KB/s, and no pause or cancel for minutes (issue 7). For parallel ranges, workers reserve a buffer with the lowest unclaimed offset and fetch up to 4 MiB. A single writer consumes the contiguous prefix, advancing saved progress only after each successful write. The window holds up to eight extra chunks, at most twice the requested connections and never more than 64 chunks (256 MiB). Completed segment slots are reused. A pause discards uncommitted buffers. When the writer cannot start, workers fall back to synchronous ordered writes with the five-second gap recovery. Minute logs include the time the writer spent waiting for the next block.
8. Before starting, the free space of the target drive must hold the whole file. Files above 4 GB are normal (the test file is 25.69 GB).
9. With automatic connections, the engine starts at 8 and measures what reached the drive every 20 s. It doubles them, up to 64, while that brings at least 12% more, and goes back when it does not. A later try is compared with the speed just before it. Two windows below 80% of the best, or errors and refusals from the server, lower them. A drive near its write limit stops the growth and never lowers them: lowering took a USB drive from 60 to 40 MiB/s (PS5, 21 Dec).

HTTP/2 multiplexes requests over one TCP connection, which brings back the per-connection limit. Every worker uses its own HTTP/1.1 connection.

## Architecture

One process, with these threads:

| Thread | Code | Does |
|---|---|---|
| main | `main.c` | Start-up, stop flag, rest-mode detection |
| web | `web.c` | Page and API |
| download scheduler | `dl.c` | Runs the queue, starts and stops workers, saves state every second |
| download workers | `dl.c`, `http.c` | One per connection of a running download |
| file jobs | `fs.c`, `extract.c` | One job at a time: copy, move across filesystems, recursive delete, extraction |
| link check | `dl.c` | Looks at a link given while another download runs, so that a page opens without waiting |
| pkg, pkg scan | `pkg.c` | Hands packages to the PS5's installer one at a time; looks for packages when asked |
| catch | `catch.c` | Only while a site's page is open for a download: looks for its link |
| torrent | `torrent.cpp` | The torrent list: starts, stops, saves and follows them. libtorrent has its own threads for the network (1), the disk (4) and hashing (2), while its session is open |
| stream server, stream starter | `stream.c` | Gives the PS5's installer a package that is still arriving, one more thread per connection; hands such packages over once their start is here |
| torbox | `torbox.c` | Only while a link is in the TorBox list: sends it to TorBox and follows it until its files can be downloaded |

Shared state goes through small mutex-guarded structs. No thread holds a lock while doing network or disk I/O.

### HTTP client

`http.c` hides which library does the work behind a small interface: open a request with a URL and headers, read the status and headers, read the body, close. The PS5 build uses the system's `libSceHttp` with `libSceSsl` for HTTPS, so no TLS library is vendored. The host build uses plain sockets and only speaks HTTP, which is enough for tests against a local server.

What the step 0 spike found on the console (13.60, 1 Dec):

- The payload sees no CA store. `sceHttpsGetCaList` answers "not found", also after raising the process's rights and leaving its jail, and every HTTPS host fails as "unknown CA" (ssl error `0x8095f00a`, detail `0x20`).
- So the payload carries its own roots: the Mozilla root CA bundle, embedded at build time and loaded with `sceHttpsLoadCert` at start, as PEM, then as DER if PEM is refused or a certificate fails with PEM loaded. The log says how many roots were loaded and in which form. The page warns when none loaded.
- If loading the roots fails, or a host still fails verification, downloads skip verification. The page has no option for it (maintainer's choice, 1 Dec); the API keeps `insecure`, which defaults to true. Skipping is an SSL callback (`sceHttpsSetSslCallback`) that returns 0: the spike saw it get past verification with github.com.
- Never call `sceHttpsDisableOption`: on the console it never returns, with any flags, and takes the process with it.
- GitHub's responses failed with `0x80431073`, most likely "response header too large". Raise the limit with `sceHttpSetResponseHeaderMaxSize` (64 KB) on every template.
- First test build (13.60, 1 Dec): `sceHttpsLoadCert` takes the 121 PEM roots (returns 0) and refuses DER (`0x8095f005`), yet an OVH host whose chain ends at ISRG Root X1 still failed as "unknown CA". The loaded roots are not used for verification. The shadPS4 emulator's `sceHttpsLoadCert` does not use them either. Open: `sceSslLoadRootCACert` exists in libSceSsl, signature unknown. Until then HTTPS works with "skip verification", which the page remembers.
- Same test, a file host (OVH, 25.7 GB): 8 connections 6.1 MB/s, 16 connections 13.3 MB/s, the PC's browser about 33 MB/s. Speed grew with the number of connections, so each one was held near 0.9 MB/s: the PS5's 64 KB receive buffer. The payload now raises the receive buffer of its connected sockets to 512 KB (the most the PS5 grants, per ps5-patchdl on 13.60) and writes to disk in 1 MiB blocks; up to 32 connections. HTTP pool used 150 KB and SSL pool 1.2 MB at 16 connections.
- Not measured, because the spike never got past the first URL: whether `Range` survives redirects, how many connections the library holds, the pool sizes, and the speed. Step 3 measures them with the real engine and logs pool usage; there is no second spike.

### Page links

`resolve.c` turns a site's page link into its file's link, at every start of the download, as some expire:

| Link | File |
|---|---|
| `pixeldrain.com/u/<id>` | `pixeldrain.com/api/file/<id>?download` |
| `drive.google.com/file/d/<id>`, `open?id=`, `uc?id=` | `drive.usercontent.google.com/download?id=<id>&export=download&confirm=t` |
| `dropbox.com/s/`, `/scl/`, `/sh/` | the same link with `dl=1` |
| `github.com/<o>/<r>/blob/...` | the same link with `/raw/` |
| `mediafire.com/file/...` | the link of the download button, read from the page; only a `*.mediafire.com` link is taken |

Only the site the user pasted is asked. Google sends its files from another of its own hosts. When nothing is found, the download goes on with the pasted link, and the page check explains what is wrong. Buzzheavier is left out: it refuses the payload (2 Dec).

### Link of an open page

A link the user just gave (new download, new link, try again) that turns out to be a page is opened at once, with no question and no error (`catch.c`, maintainer, 3 Dec). While another download runs, `dl.c` looks at the new link right away instead of when its turn comes. If nothing was found, the download is left failed, with "Open the page on the PS5" to go again. A link that stops working in the middle of a download, or after a restart, opens nothing by itself.

1. The page opens with `sceSystemServiceLaunchWebBrowser`. The user passes the site's check and presses its download button.
2. Before the page opens, the links already in that memory are noted and never tried, except a file found this way before on this same page, while the payload runs: the browser keeps the links of pages it opened before, and it is not closed when the file is found (payloads from GitHub were offered instead of the page's file, PS5, 4 Dec; the file of the page before was taken for the next page's, 5 Dec). What is left of such a link, or of a saved one, after the browser wrote over its end is not tried either (`.../Rayman.Legend-----BEGIN` was taken for a new link, PS5, 21 Dec). Then, for 2 minutes, the payload reads, never writes, the memory of the browser's network process (`SceNKNetworkProc*`): the writable private areas, 64 KB at a time. It takes the http(s) links that are whole there: plain, UTF-16, or with JSON slashes.
3. A link is tried only when it looks like the file: a file's name in the path or the query, or a download path on the page's own site. Home network addresses, links with a password in them, scripts, images and the page itself never are. There is a limit to how many are tried.
4. Trying is the same probe a download makes. A page or an error is not a file.
5. A file with the name and size of a download from before, or whose link is in the Saved tab, does not close the page: the watch goes on for a new one until the 2 minutes end or the browser is closed.
6. One file: it becomes the download's link, the download starts, and the browser goes back to our page. Several, or only one like those of step 5: the page asks which one, and says which look like a download from before. None: the page says why.

Only links are kept, in memory, and they are gone when it ends. The log has hosts and paths, without query strings. Hosts asked this way are the ones the opened site itself produced (maintainer's decision, 3 Dec).

The site cannot be shown inside our own page: the sites refuse frames, and a page cannot read the clicks of another site. Sites that need their own cookie for the file may still refuse the payload.

### Torrents

`torrent.cpp` downloads and seeds torrents on the console with libtorrent-rasterbar 2.1.3 (maintainer, 21 Dec). libtorrent needs only Boost's headers, and OpenSSL is a static library, so nothing is needed on the console. The ELF went from 3.4 MB to about 17 MB.

- `torrent.h` is plain C (`tor_*`). No exception crosses it. `tor_rules.c` holds the decisions that need no engine. If libtorrent does not start, the rest of the payload works and the tab says so.
- **Who it talks to.** Trackers, DHT nodes (first `dht.libtorrent.org`) and the other people in a torrent, who all see the console's IP address. The page says so once, and `accepted` is kept: before it nothing can be added. The session opens when a torrent first needs it and closes 30 s after the last one leaves, so who uses no torrents never contacts anyone.
- **Receive buffer.** Each connection asks for 512 KB, as downloads do. With the PS5's own 64 KB, a torrent with 5 seeds stood at 1.7 MB/s for 9 minutes while the same console took 45 MB/s over HTTP (b71, 13.60, 22 Dec). That the buffer was the cause is not confirmed yet. TCP is not held back in favour of uTP. The log has, once a minute, the speed of each connection without its address.
- **Closing.** uTP connections give up after one unanswered goodbye. libtorrent waits for all of them, which took 23 s after a fast download and now takes up to 3 s (PC, 22 Dec); a new copy of the payload waits 10 s for the old one.
- **Looking for people.** The DHT is asked again 4 s after a torrent starts, then at growing intervals up to 5 minutes, while nobody is found. libtorrent asks once, before its DHT knows anybody, and again only 15 minutes later.
- **The list is ours.** A torrent is in libtorrent's session only while it gets its details, downloads or seeds. Paused, waiting for the choice of files, finished and failed ones exist only in the list and in their `.resume` file.
- **States:** `getting` (details of a magnet, or the `.torrent` of a link), `choosing`, `downloading`, `seeding`, `finished`, `failed`. `sub` says more: `checking`, `paused`, `queued`, `no_peers`, `no_drive`. `why` says how a finished one ended: `ratio`, `user`, `noseed`, `moved`, `deleted`, `missing`, `installed` (its package was installed and not kept).
- **Nothing is downloaded before the user chooses** the files and the folder.
- **Limits:** 3 downloading and 5 seeding at once, the others wait in line; 200 connections; 64 MB waiting for the disk; at most 200 torrents in the list and 20,000 files in one. Port 28130, or one of the next 20 when it is taken, opened on the router with UPnP and NAT-PMP unless the user turns that off.

Drives:

- On the internal drive pieces go where they belong, in any order.
- On exFAT and FAT32 (`fs_writes_in_order()`) a write far past the end makes the drive fill the gap with zeros (issue 7). There, pieces are asked for in order inside a window of 256 MB, or 16 pieces if that is more, that starts at the first missing one. When that piece has nobody to give it for 60 s, the window doubles. The file grows as it is written: libtorrent's `ftruncate` to the full size is replaced by `tor_set_file_size`. Not measured on the PS5 yet.
- Names go through the same cleaning as downloads. Symbolic links in a torrent are never created. A torrent with a file over 4 GB is refused on FAT32. The files chosen and 256 MB must fit before it starts.
- When files with the torrent's names exist, they are checked first, without writing. If every wanted one that exists has something of the torrent, it goes on from there, which is also how to seed what is already on the drive. If not, the torrent goes to `<name> (1)`. A file that is not from the torrent is never written over.
- A drive taken out holds its torrents until it is back.

Seeding:

- It starts when the download ends and stops at a ratio of 1.0. The settings and each torrent can say another ratio, never to stop, or not to seed. Our thread does the stopping: libtorrent only lowers the priority.
- The upload limit is 2 MB/s at first. The speed limit of the Downloads tab holds for HTTP and torrents together: torrents get what HTTP leaves, never less than a tenth, which HTTP leaves free while one downloads.
- Downloading keeps the console awake and refuses an update, until it goes 10 minutes without data. Seeding does neither, unless the user asks to stay awake.
- The file manager asks for the files before it moves, renames or deletes them (`fs_set_let_go`). The torrent closes them, the work is done, and seeding goes on from the new place. When only a part was moved, or something was deleted, seeding ends and the page says why. A torrent that has not finished keeps its files locked, as a download does, and the search for packages leaves its files out.

After rest mode the session's sockets are opened again. The log has the first 8 characters of a torrent's hash and our id, never a magnet, a tracker's path (it often carries the user's key) or somebody's address.

### Installing while a torrent downloads

When the files of a torrent are chosen, the largest `.pkg` among them can be marked to be installed while it arrives (`stream` in `/start`, unticked at first). The PS5's installer takes an `http://` address as well as a path and reads the package with ranges, so `stream.c` serves the file from the bytes the torrent already has. A package of 222 GB was installed this way on a PS5 14.23 on 28 Dec. How long the PS5 waits when the torrent stops altogether is not known yet.

- **What the installer asks** (PS5 14.23, 28 Dec, from the log of another program that serves it a package): the first 64 KB three times, 64 KB at 512 KB, the last 64 KB, then up to 10 MB, then parts of 16 MB almost in order over two connections. It adds `?product=...` to the address, hangs up on some parts early and asks for them again, and the call that starts the installation comes back only after it has read the beginning.
- **Order.** The package's pieces come before the other files, in order (libtorrent's sequential range, said again every second because it is ignored before a torrent runs). A missing piece waited on for longer than 5 s — both at the front before hand-over and while a reader waits — has its missing blocks requested directly from the fastest other peer (`ask_others()`), because libtorrent's `set_piece_deadline()` skips already-requested pieces until an average piece time is known and skips busy fast peers. The pieces a reader waits for, and up to 32 MB after them, get the top priority. libtorrent 2.1.3 asked nobody for such a piece when many people have it and others have only parts (5. in `tools/patch_libtorrent.py`): now it is asked for. That would explain why a package of 222 GB came at 25 MB/s on the PS5 with only 7 to 16 of them in a row (28 Dec, before this change; not measured there since). This is why `TORRENT_DISABLE_STREAMING` is not set.
- **Bytes** come from `tor_read()`: while the torrent downloads, from libtorrent (`read_piece`), because a piece that passed its check may not be on the drive yet, with up to 64 MB of pieces kept; from the file when it is finished. Only bytes that passed the torrent's hash are given.
- **Nothing runs until it is needed:** the server and its threads start when the first torrent with such a package is in the list (`stream_tick()`), so who does not use this has the same start-up as before.
- **The server** listens on `127.0.0.1:8131` only: `/<torrent hash>/<file index>/package.pkg`, `GET` and `HEAD`, ranges, up to 16 connections. A request ahead of the torrent is held, never answered with an error, because an error makes the PS5 throw away what it has. `404` is only for a torrent that is not in the list, or another of its files. The address has the hash, so an installation the PS5 kept from before never gets another torrent's bytes, and goes on after the payload is started again.
- **The hand-over** waits for the first 64 MB in a row and the last 64 KB, reads the header as for any other package, and puts it in the queue of `pkg.c`. A refusal is kept in `stream_error` and shown; the download goes on.
- **Extra packages.** Once the streamed package is installed and the torrent finishes downloading its other files, any other wanted `.pkg` files (updates, DLC) are queued in `pkg.c` automatically (`pkg.c` orders game, update, DLC). In `/api/state`, `pkgs` lists every wanted `.pkg` still on the drive (while `pkg` keeps the first one), and each entry of `streams` carries `name`, `kind`, `version` and `extras` (each extra package's name, kind, version and install state) so the torrent card shows the real install status and a collapsible package list. The torrent card's Install button queues all of them.
- **Room.** On the console's own storage the torrent needs its size and the chosen packages' size again. Packages that are kept are not deleted after it.
- **Not on exFAT and FAT32:** the end is read before the middle, and there the drive would fill all that is between with zeros.
- The log has the first 60 requests, then those that waited more than 5 s or were cut, one line for each GB, and one when the PS5 has waited 30 s.

A package of a torrent that has not finished has its full size and holes in it, so `pkg_install()` refuses it.

#### Not keeping the package

A second tick under the first, off at first (`keep: false` in `/start`), gives the PS5 the package in the same way and throws its data away once it was read. A game of 222 GB then needs its installed size and up to 5 GB, not twice its size. Tested on a PS5 14.23 on 28 Dec with a package of 33.6 GB, installed in 35 minutes: at most 2.7 GB of it were on the drive, no part was downloaded twice, and the PS5 waited for up to 56 s for a request. Not tested there: a package of 200 GB, a torrent that stops for long, and a pause or a power cut in the middle.

- **What is on the drive.** The package is a file libtorrent does not want, whose pieces are wanted all the same, so they go to libtorrent's part file (`.<hash>.parts`), in places that are used again (`tools/patch_libtorrent.py`). Nothing depends on the drive making holes in a file. The package never exists under its own name. The torrent's other files are stored as usual.
- **What is asked for** (`tor_hold_span`): from 1 GB behind the installer's position to 2 GB ahead of it (`TOR_HOLD_AHEAD`), moved half a GB at a time, so a slow installation holds the torrent back. Measured on a PC on 28 Dec with sizes and speeds at an eighth, 260 s each, and two crowds of 47 and 44 people (fast, slow, stalling, and 16 or 24 with only parts): limits of 1, 2 and 4 GB all downloaded as fast as no limit (2.79 and 2.31 MB/s), 89 to 102% of it in a row, with 21 to 36 s as the longest wait for a piece. 2 GB are 80 s at 25 MB/s, so such a wait leaves nobody idle.
- **What comes first** (`order_from`): the first piece missing where the installer is, and by turns with it what it reads far from there. Pieces a reader waits for do not get the top priority here, as they do for a package that is kept: when libtorrent 2.1.3 downloads in order, it looks for top priority only until the first piece without it, in a list that also goes by how many people have a piece, and then leaves out every piece that has it. With people who hold only parts of the torrent, nobody is asked for the very piece that is waited for (PC, 28 Dec: 47 people, 16 of them with parts, the front stood still for 4 minutes while the rest arrived). libtorrent is mended since (5. in `tools/patch_libtorrent.py`), and this order stays, because it is the one tested on a PS5.
- **What may leave** (`tor_may_drop`): what is more than 1 GB behind the position. The first and last 64 MB never do, nor what was read out of turn, up to 1 GB of it. What is far ahead of the position leaves after 10 s without a reader. A package of up to 5 GB is whole on the drive until the end.
- **The position** (`tor_given`) follows what was given, not what was asked. A part read far from it is out of turn, until more than 1 GB in a row was read there: then the installer is there.
- **Asked for again.** A piece that left is missing again and is downloaded again, with the request held. libtorrent has no call for that, so `forget()` does it on libtorrent's own thread: the piece is unwanted, then missing, the people connected are told (`lt_donthave`) and what they had asked of it is refused, and its place is free once every operation on it is over. A failed read for somebody else does not stop the torrent.
- **Staying connected.** When all that was asked for is here, libtorrent calls the torrent finished and closes the connections to who has everything. One piece nobody waits for is asked for and locked, so that never happens (`hold_open()`).
- **Every piece read back is checked again** against the torrent's SHA-1. A wrong one is downloaded again and never given. Torrents with v2 hashes only are not checked twice.
- **The end.** Once a second the starter thread asks `pkg.c` how the installation stands. Installed, and 10 s without a request: the data goes and the torrent is `finished` with `why` `installed`, or goes on for its other files first. Each extra `.pkg` file (update, DLC) is queued after the main package is installed and removed (with any empty parent folders) once the PS5 confirms it is installed; if it fails or is not confirmed, it stays on the drive. Failed, or 5 minutes without a request while the PS5 does not say how it stands: `failed`, and resuming starts from the beginning. It is never seeded, checked or given other files.
- **Nothing stays behind.** The part file is deleted at every pause, end, failure and removal, when the payload closes, and when the list is loaded after the console was turned off. Only the position is kept: going on downloads again what was read ahead and not given. When something with the torrent's name is in the folder, the torrent goes beside it and never touches it.
- **Room:** the other files, 5 GB or the package's size if it is less, and the installed game when the folder is on the console's own storage.

### Threads of libtorrent

libtorrent makes its threads with the system's stack, which is small on the PS5, so `pthread_create` is wrapped at link time to give 1 MB to any thread that asks for no size.

### TorBox

A link goes through the user's TorBox account (`torbox.c`, maintainer, 5 Dec) when "Use TorBox" is ticked under the link box. The box shows only with a key saved. It comes ticked for a magnet link, unless the user unticked it for the last one; unticked, or without a key, a magnet goes to "Torrents" above. TorBox downloads the torrent, or the file of the site, on its servers, and the PS5 downloads the files from TorBox over HTTPS with the usual engine.

1. The user saves a TorBox API key on the page. It is checked with `GET /user/me` and kept in `settings.json`. It is never shown again, never sent to the page, and never logged.
2. A pasted `magnet:` link is sent to `POST /torrents/createtorrent` (multipart, field `magnet`); another link to `POST /webdl/createwebdownload` (field `link`). One already in TorBox's cache is ready at once.
3. Every 5 seconds `GET /torrents/mylist?id=` or `/webdl/mylist?id=` (with `bypass_cache`) gives its progress, which the page shows. It is ready when `download_finished` and `download_present` are true. A torrent TorBox queued comes back without an id: it is looked for by its hash in the list.
4. One file: it becomes a download. Several: the page asks which, all ticked at first.
5. Each file is a download whose link is `https://api.torbox.app/v1/api/torrents/requestdl?torrent_id=&file_id=` (or `/webdl/requestdl?web_id=&file_id=`), without the key. At every start, `probe` asks TorBox for the file's link with the key added, as a page link is resolved. The link TorBox gives lasts 3 hours: when a download stops getting bytes, the engine asks for a new one and goes on.
6. These downloads use the connections picked on the page. TorBox asks download managers for "4 or less" (support article, 5 Dec), but more worked on the PS5, and the engine goes on with the ones it accepts (maintainer, 5 Dec).

Only `api.torbox.app` and the hosts of the file links it gives are asked, and only once a key is saved (maintainer's decision, 5 Dec). Removing a torrent from the page leaves it in the TorBox account. On the PC the API's address can be changed with `PS5DM_TORBOX`, for the mock server.

### Saved links

The "Saved" tab keeps links to download later, each with a description (maintainer, 10 Dec). They are kept on the PS5 (`saved.c`, `saved.json`), so the TV and the phone see the same list.

- A link is saved on the tab itself, or with "Save for later" beside Download, which asks for the description. Only one http, https or magnet link: a curl command is not saved.
- Up to 500 links, and 500 characters of description.
- Download first asks for the folder, starting at the one on the Downloads tab, which stays as it is (maintainer, 20 Dec: a saved link keeps only the link and its description, and the folder is confirmed when it is downloaded). Then it sends the link to the queue, or to TorBox for a magnet link, with the connections picked on the Downloads tab. Closing the window downloads nothing. The link stays in the list, marked downloaded with its date, so it can be downloaded again.
- Delete asks first. Edit changes the link and the description.
- The log has the host and path only. A report counts the saved links and sends none of them.

### Updates

The payload updates itself from this repository's latest GitHub release (`update.c`, maintainer, 10 Dec). People kept reporting bugs fixed weeks before, because nobody sends a payload again to update it. ProsperoMgr does the same, and was the reference for how; none of its code is used.

1. 10 seconds after start (maintainer, 10 Dec: a minute was too long), and every 6 hours, `GET https://api.github.com/repos/jpemendonca/PS5-Download-Manager/releases/latest`. Releases are never pre-releases, so this is the newest.
2. A tag newer than `PSDM_VERSION` (numbers only) is an update, and a balloon at the top of the page says so. Nothing happens until the user presses Update in it and confirms. The release must have `PS5-Download-Manager.elf` with a `sha256:` digest, which GitHub gives for every asset.
3. It is downloaded over HTTPS into `/data/ps5dm/update/` without checking the certificate: the PS5 does not verify with the embedded roots, and its own list failed `release-assets.githubusercontent.com`, where GitHub sends the file (PS5, 10 Dec). The SHA-256 comes from `api.github.com`, whose certificate is checked, so a changed file is still refused (maintainer's choice, 10 Dec). The file is kept only if it starts with the ELF magic, has a plausible size, and its SHA-256 matches. Otherwise it is deleted and the page shows why.
4. It is sent to the loader's elfldr on `127.0.0.1:9021`, the port payloads are sent to. The new copy starts and stops this one with the stop flag, as when the user sends it by hand. The page reloads when `/api/state` answers with another version or build, so it shows the new copy's page.
5. The downloaded file stays in `/data/ps5dm/update/` alongside `version.txt`. When an older copy is started later (after a reboot, from a USB drive, Payload Manager, ProsperoMgr or any loader, even offline), before showing its notification or starting its server, it checks `/data/ps5dm/update/`: if a valid newer copy of PS5 Download Manager is waiting there (checked by `ps5dm-version:<version>` in the binary, falling back to `version.txt` for 1.3.0), it sends it to `127.0.0.1:9021` and exits, just as ProsperoMgr does (maintainer, 12 Dec). If a newer copy is started by hand, any older staged file in `update/` is removed.
6. Without elfldr on 9021, the file waits in `/data/ps5dm/update/` and a notification and the page say to send it with the loader.

An update is refused while `console_busy()` is true (a download running or queued, a file job, an install, a page being read, a TorBox link, a torrent downloading): the page says to wait for them to finish. There are no automatic updates and no setting for them: the first version had both, behind a click on the version in the header, and the maintainer found it too hidden (PS5, 10 Dec). The balloon can be closed; it comes back on the next visit or the next version.

What the PC cannot check: that the loader has elfldr on 9021, and that the hand-over works on the PS5.

### The tile

The tile opens `/start` (`web/start.html`), not the page. Its AppCache manifest (`/ps5dm.appcache`, changed with the page) lets the console's browser keep it, so the tile shows something when the payload is not running: the start page asks `/ping` (XHR) and `/ping.gif` (an image), opens the page on the first answer, or says how to start PS5 Download Manager and asks again every 4 s. The browser only has the copy after the tile was opened once with the payload running. Taken from BlueBird, which got it from HearBridge. A tile installed with the old link `/` is removed and installed again to take the new one, as `launcher.c` does whenever `param.json` changes. The removal deletes the tile's folder, so it comes before the files are written: in b33 it came after, and the tile showed only on the next start.

### Reports

"Send report" (in the page's footer) sends what the maintainer needs to look into a problem to OmniPad's diagnostics API (`omnipad-diagnostics` on Cloudflare Workers, its `CONTRACT.md`), with `"app": "ps5dm"` (maintainer, 10 Dec). People still wrote about a bug fixed in 1.1.0, and nothing said which version they ran.

- The page sends it directly from the browser with `fetch`, to `https://omnipad-diagnostics.omnipad-diagnostics.workers.dev/v1/reports`. The payload sends nothing.
- The button opens a dialog that says what goes, with an optional message. Nothing leaves until the user presses Send in it.
- A report holds the end of the log (up to 200 KB, read in `/api/log` pages), a diagnostics text the page builds, the version, build, firmware and the message. The text has the downloads (host and path, never the query), the file job, the TorBox list, the torrents (state, sizes, speeds, ratio and counts, never a name, a folder or a message), the settings (whether a TorBox key is saved, never the key), the last finished downloads and the browser's user agent.
- A body too big is sent again with half the log. The answer's 4-character code is shown to copy. 429 and 503 say to try later; when the request fails, the page says to send it from a phone on the same network, or to copy the diagnostics into an issue.

### PKGs

- `pkg.c` reads the header of a package (PS4 `CNT`, PS5 `FIH`) and its `param.sfo` or `param.json`: name, title id, version, and whether it is a game, an update or a DLC. Anything else is refused before the PS5 sees it.
- Installing is `sceAppInstUtilInstallByPackage` in our own process, with the rights it needs held only during the call: the system's from firmware 11 on and for a package given by address, ShellCore's before. After a refusal the library is started again and tried once more. `/data` is given as `/user/data`, where the installer sees it.
- One package at a time. A game goes before its own update, and the update before the DLC.
- "Installed" needs the PS5's word: `sceAppInstUtilGetInstallStatus` says completed, or stays playable with everything copied. When it stops answering, the state is `unknown` and the page says to look at the PS5's notifications.
- A package being installed, or the folder it is in, cannot be moved, renamed or deleted. The payload never deletes a package on its own.
- The list survives a restart. A package that was being installed is followed again.

### Headers of a link

- The cookie and Authorization go only to the pasted link's own host and port, never from HTTPS to plain HTTP. A redirect to another host gets the User-Agent and, as in a browser, only the site of the Referer.
- They are in `queue.json`, as resuming needs them. They are never in the log or in `/api/state`, and are erased when the file is complete. A new link on another host drops them.
- The page reads cURL commands itself (cmd and bash forms). A form (POST) is refused.
- Redirects are followed up to 10 times. A chain that comes back to an address it already went through stops there with its own error: with no cookies kept between hops, the same address answers the same again.

### Speed limit and staying awake

- All connections take turns on one clock, so the limit holds for their sum. It can change while a download runs.
- While there is work, every 25 s the payload calls `sceSystemServicePowerTick` and `sceShellCoreUtilResetAutoPowerDownTimer`. What they return is in the log once. Both exist and returned 0 on the console (13.60, 2 Dec); whether they hold rest mode off was not seen yet.

### Files on disk

- A download writes to `<name>.part` in the chosen folder, next to `<name>.part.json`, its state: URL, size, ETag or Last-Modified, and the done ranges. On success the part file is renamed to `<name>` and the state is removed.
- Cancelling a download undoes it: the workers stop, `<name>.part` and `<name>.part.json` are deleted, and the download leaves the queue. Nothing of it is left on disk. Pause is the way to stop and keep what was downloaded.
- On resume, the server must support ranges and return the original size and stored validator. Incompatible responses, missing progress or a short partial file stop the attempt without truncating the file. The log records the reason. Concurrent HTTP requests may share a receive buffer scan started after they were sent. Minute logs include useful throughput and mean time waiting for write order and writing.
- A name that exists gets ` (1)`, ` (2)` before the extension.
- The file name comes from `Content-Disposition`, then the last path segment of the final URL, then `download`. Characters exFAT refuses are replaced.

### File manager

- Allowed roots: `/data`, `/mnt/usb0` to `/mnt/usb7`, `/mnt/ext0`, `/mnt/ext1`. Only roots that are mounted show up, with free space.
- Every path from the page goes through `realpath` and must stay inside a root. `..`, symlinks out of a root and the roots themselves as a target of delete or move are refused.
- Rename and move on the same filesystem use `rename`. Move across filesystems is copy then delete, as a job with progress and cancel. A cancelled copy removes what it wrote.
- Move and copy: the page asks for the target folder and sends one job to the payload.
- Delete is recursive and runs as a job. The page asks for confirmation every time, naming what will be deleted.
- A folder with a download or an installation in progress cannot be moved or deleted.

### Extraction

- `arc_*.c` reads an archive's headers over all its parts and presents one plain file: parts joined, headers and data decrypted, 7z steps and zip split places rewritten. libarchive then reads it like any whole archive without a password. Nothing is joined or decrypted on disk.
- Before it starts: every part present and not being downloaded, the unpacked size plus 256 MB free, no file over 4 GB on FAT32. The free space is checked again every 256 MB.
- It writes into `<name>.extracting` and renames it to `<name>` at the end. Without the subfolder, what is in it is moved into the target instead, all or nothing: if one of its names is taken there, nothing is extracted. A failure or a cancel deletes only `<name>.extracting`. The archive is deleted only when asked, after everything was extracted and its checksums matched.
- A packed tar tells its size only while it is read: progress follows the packed file, and the space is checked as it goes. gzip and xz are unpacked by us and not by libarchive, whose readers do not check the checksum at the end.
- Names that leave the folder are refused, and links inside archives are left out. Passwords are never logged or saved.
- Not supported: solid RAR4, RAR before 2.9 encryption, RAR5 dictionaries above 1 GB, file references (`-oi`), bzip2 and Deflate64 entries.

## Data on the console

| Path on the PS5 | What |
|---|---|
| `/data/ps5dm/ps5dm.txt` | Log, appended across runs. A `.txt` so it opens anywhere (asked by the maintainer). |
| `/data/ps5dm/ps5dm.pid`, `/data/ps5dm/stop` | Single-instance control |
| `/data/ps5dm/queue.json` | The queue: every download and where its state file is |
| `/data/ps5dm/history.json` | Finished and cancelled downloads |
| `/data/ps5dm/saved.json` | Links saved to download later, with their descriptions |
| `/data/ps5dm/update/` | The release being installed |
| `/data/ps5dm/extractions.json` | Past extractions |
| `/data/ps5dm/pkg.json` | Packages waiting, being installed, and done |
| `/data/ps5dm/settings.json` | Speed limit, favourite folders and the TorBox key |
| `/data/ps5dm/torbox.json` | Magnet links waiting for TorBox |
| `/data/ps5dm/torrents.json` | The torrents and their settings |
| `/data/ps5dm/torrents/<hash>.resume`, `/data/ps5dm/torrents/session` | What libtorrent needs to go on with each torrent, the torrent inside; its DHT nodes. Saved on every change, every minute while something downloads, and on the way out |
| `/data/ps5dm/roots.pem` | The Mozilla roots, for OpenSSL to check HTTPS trackers |
| `.<hash>.parts`, in the torrent's folder | Pieces shared with files that were left out. Goes with the torrent |
| `/user/app/PSDM00001/sce_sys/` | Media tab tile: `param.json` (`deeplinkUri` `http://127.0.0.1:8130/start`) and `icon0.png` |

## Contracts

HTTP on port 8130 (`web.c`). Bodies are JSON. `/api/` answers only the page itself: a request with another site's `Origin`, or with a `Host` that is not an IP address or `localhost`, gets `403`.

| Route | Does |
|---|---|
| `GET /` | The page |
| `GET /ping` | `ps5dm-ok`, with `Access-Control-Allow-Origin: *` |
| `GET /ping.gif` | A 1×1 GIF, for the start page's image check |
| `GET /art/<theme>.jpg?b=<build>`, `GET /art/cartucho.png?b=<build>` | One theme's art, from `web/art/`, sent with `max-age` of a year: the build in the address makes a new build fetch it again. Each ask is logged. As data URIs in the page's CSS they never showed on the PS5 (18 Dec) |
| `GET /start`, `GET /ps5dm.appcache` | The tile's start page and its AppCache manifest, sent without `no-store` |
| `GET /api/state` | Version, build, firmware, console language, uptime, downloads (id, name, folder, size, done, speed, connections, state, error), settings (with `torbox`: whether a key is saved), running file job, `catch`: null or `{state, download, left, error, host, files}`, `streams`: the packages installed while their torrent downloads (`torrent`, `state` `waiting`, `installing`, `done`, `failed` or `unknown`, `ready` and `start`: bytes here in a row and how many it starts with, `got` and `total` as the PS5 says, `code`, `error`), and `torbox`: the magnet links waiting (`id`, `name`, `state` `adding`, `waiting`, `choose` or `failed`, `progress`, `size`, `error`, and `files` while it asks) |
| `POST /api/downloads` | `{url, dir, name?, connections?, insecure?, cookie?, auth?, referer?, agent?}` (`insecure` defaults to true). Returns the new id. `400` when the URL is not http/https or the folder is outside the roots. |
| `POST /api/downloads/<id>/pause`, `/resume`, `/retry` | Change a download's state |
| `POST /api/downloads/<id>/url` | `{url, cookie?, auth?, referer?, agent?}`: a new link for a paused or failed download. It resumes only if the size (and ETag or Last-Modified, when sent) match the part file. |
| `DELETE /api/downloads/<id>` | Cancel: stops it if running, deletes its part file and state, and removes it from the list. A finished download only leaves the list; its file stays. |
| `GET /api/saved` | The saved links, newest first: `id`, `url`, `note`, `added`, `downloaded` (0 until it was) |
| `POST /api/saved` | `{url, note}`. Returns the new id. `400` for a link that is not http, https or magnet, or a full list. |
| `POST /api/saved/<id>` | `{url, note}`: edit |
| `POST /api/saved/<id>/done` | Mark as downloaded now |
| `DELETE /api/saved/<id>` | Remove it from the list |
| `GET /api/history` | The last 100 finished and cancelled downloads: name, path, size, time, state (`done`, `missing`, `deleted`, `cancelled`). Moves, renames and deletes made in the file manager are followed. |
| `DELETE /api/history/<id>` | Drop a record; the file stays |
| `GET /api/extractions` | The last extractions: archive, folder, time, state (`done`, `failed`, `cancelled`, `missing`, `deleted`), code, error and the packages that came out and are still there. Moves and deletions are followed. |
| `DELETE /api/extractions/<id>` | Drop a record; the files stay |
| `GET /api/pkg` | `installs` (state `waiting`, `installing`, `done`, `failed`, `unknown`; `error` `space`, `refused`, `installer`, `gone`, `unknown`, with the installer's `code`) and the packages `found` by the last scan |
| `POST /api/pkg/scan` | Look for packages in the roots |
| `POST /api/pkg/check` | `{path}`. What the package is (`name`, `title_id`, `kind`, `version`, `size`, `icon`), whether its game is on the PS5 already (`installed`, `installed_version`, from `/user/app/<title ID>` and the extended drives), and the console's `free` and `margin`, for the page to confirm |
| `GET /api/pkg/icon?path=` | The picture of a package (its `icon0.png` entry), or of a game folder (`sce_sys/icon0.png`), or else of the installed game (`/user/appmeta/<title ID>/icon0.png`). Only in the allowed roots; `404` when there is none. The page adds the size to the address and the browser keeps it a day |
| `GET /api/pkg/games?dir=` | The folders in `dir` that hold a game or an app: `sce_sys/param.json` or `param.sfo` with a title ID, such as `/data/homebrew/<app>` or a game dump. `games`: `path`, `name`, `title_id`, `version`, `icon` |
| `POST /api/pkg/install` | `{path}`. Puts a package in line. |
| `DELETE /api/pkg/<id>` | Takes one off the list, unless the PS5 is installing it |
| `POST /api/catch` | `{download}`: open the page of a failed download on the PS5 again and look for the link |
| `POST /api/catch/pick`, `/cancel` | `{file}`: take one of the files found; stop looking |
| `POST /api/torbox` | `{link, dir, connections?}`: send a magnet link, or any other link, to TorBox. `400` without a key. |
| `POST /api/torbox/key` | `{key}`: check the key with TorBox and save it; `""` removes it |
| `POST /api/torbox/pick` | `{id, files: [file ids]}`: download these files of a torrent that asks |
| `DELETE /api/torbox/<id>` | Take a magnet link off the list. It stays in the TorBox account. |
| `POST /api/torrents` | `{link, dir}`: a magnet, or a link to a `.torrent`. Returns the id. Nothing downloads until `/start` |
| `POST /api/torrents/file?dir=` | The same with the bytes of a `.torrent` as the body, up to 10 MB |
| `POST /api/torrents/open` | `{path, dir}`: the same with a `.torrent` on a drive |
| `GET /api/torrents/<id>` | `{id, state, hash, piece, hold, name, dir, error, files: [{i, size, done, want, path}], trackers: [{ok, host, answer}]}`. `hold` is the most room a package that is not kept takes on its way |
| `POST /api/torrents/<id>/start`, `/files` | `{files: [i], dir?, stream?, keep?}`: start with these files, in this folder; change which ones are wanted. `stream` is the index of a package to install while it arrives, `keep: false` throws its data away once it was read |
| `POST /api/torrents/<id>/pause`, `/resume`, `/check` | Pause, go on (also after a failure), check the files again |
| `POST /api/torrents/<id>/seed` | `{on, goal?}`: seed, or stop. `goal` is the ratio times 100, 0 for none, -1 without end, -2 as the settings say |
| `DELETE /api/torrents/<id>?files=0\|1` | Take it off the list; with `1`, delete its files too |
| `POST /api/torrents/settings` | Any of `{up_limit, ratio, awake, map_port, accepted}`. `/api/state` has them in `torrent`, with the speeds, the port and whether it is `open`, `mapped` or `closed`; `torrents` is the list |
| `GET /api/fs/roots` | Mounted roots with free and total space |
| `GET /api/fs/list?path=` | Entries: name, type, size, modified time |
| `POST /api/fs/mkdir` | `{path}` |
| `POST /api/fs/rename` | `{path, name}` |
| `POST /api/fs/paste` | `{op: "copy"|"move", from: [paths], to}`. Starts a job. |
| `POST /api/fs/delete` | `{paths}`. Starts a job. |
| `POST /api/fs/extract` | `{path, to, password?, subfolder?, delete?}` (`subfolder` defaults to true). Starts a job; `path` may be any part. The job's `code` says why it failed: `need_password`, `wrong_password`, `missing` (a part), `space`, `damaged`, `unsupported`, `unsafe`, `busy`, `write`, `exists` (without `subfolder`: a name is taken, and `error` is that name). |
| `POST /api/fs/job/cancel` | Cancel the running job |
| `POST /api/settings` | `{limit}` in bytes a second, 0 for none. `/api/state` has it in `settings`. |
| `POST /api/support` | `{action}`: `closed` (the user closed the support balloon) or `opened` (the user opened the ways to support from it). `/api/state` has `support`: true while the balloon is due. |
| `POST /api/update` | Download the newer release now and start it. `400` with `error` `busy` while the console works, or when there is none. `/api/state` has `update`: `current`, `latest`, `available`, `state` (`idle`, `checking`, `downloading`, `launching`, `manual`, `error`), `error`, `loaded`, `total` |
| `POST /api/favorites` | `{path, on}`. `/api/state` lists them in `settings`. |
| `GET /api/log[?since=N]` | Up to 32 KB of the log: the end, or from `since` on. `X-Log-Offset` says where the next read starts. |
| `POST /api/exit` | Stop the payload. Running downloads are saved and resume on the next start. |

Notifications: started (with the address), stopped (not when a newer copy replaces it: that "stopped" came after the new copy's "started", PS5 10 Dec), updating, update downloaded but not started, download started (also on resume), download finished, download failed, torrent finished, torrent failed, extraction finished, extraction failed (not when it only needs the password), package installed, package not installed, link found on an open page.

The console draws its notifications and closes them by itself. On the page, the card of a file job and the card of a link search get a close button once they end; a closed card comes back only with the next job or search. A file job that worked goes by itself after 8 s; one that failed stays until it is closed, so its reason is not missed. The update and support balloons have their own close button.

The page shows a QR code of `http://<PS5_IP>:8130` (`address` in `/api/state`) on screens wider than a phone, so the user can open it on the phone and paste links there. On the TV (the page at `127.0.0.1`, or a PlayStation browser) the code and the address are the main thing, and the link box is behind "Type with the controller": people typed links by hand (maintainer, 3 Dec). `phone` in `/api/state` is true while a phone has the page open, and the TV says so. Every open page asks `/api/state` each second, visible or not, so the PS5 and the phone show the same progress.

## Tests

The policy is to test the main path only.

- Host tests (`make test`) cover what runs without a PS5: the segment planner and the split rule, `Content-Range` and `Content-Disposition` parsing, file name cleaning, the state file round trip, and the path checks of the file manager.
- `tests/test_dl_local.c` runs the real engine over the host HTTP client against a local server written in the test. The server can refuse ranges, cut connections, answer slowly per connection, and change the file between runs. It checks that the file comes out byte for byte, that resume keeps what was done, and that a changed file restarts.
- `tests/test_torrent.cpp` runs the real torrent engine against other libtorrent sessions on `127.0.0.1`, with DHT, local peers and port mapping off, so nothing leaves the PC: files byte for byte, one left out, a magnet, a restart in the middle on both kinds of drive, the end of seeding, a move while seeding, a file of somebody else in the way, a damaged piece, and hostile `.torrent` files. `tests/test_tor_rules.c` covers the rules.
- File manager operations are tested on a temporary folder on the host.
- `tests/test_pkg.c` covers what packages say about themselves, the order of installation and the extraction history, over a stand-in installer. `tests/test_catch.c` covers finding links in bytes and telling files from the rest. Reading the browser and the real installer exist only on the PS5.
- `tests/test_stream.c` asks the server for a package as the PS5's installer does, over real connections, with a stand-in for the torrent; `test_torrent.cpp` reads a package while a slow giver sends it, and while the only giver leaves.
- `tests/test_resolve.c` covers the page links, `tests/test_settings.c` the settings, and `tests/test_curl.js` the cURL reader (run where node is installed).
- Seen on the maintainer's PS5 (13.60): a MediaFire page link, extracting a zip, downloading to an external drive (up to b13, 2 Dec); an open page of VikingFile, whose link was found 31 s after it opened, and the installation of a 3.4 GB game (b16, 3 Dec).
- Speed, HTTPS, and behaviour on exFAT and in rest mode are validated by the maintainer on a PS5. Commit messages and release notes say which parts were validated where.

Reference for speed on the PS5, measured from `/api/state` on the same file and network:

| File and host | Link | Connections | MB/s | Measured |
|---|---|---|---|---|
| 25.7 GB file, a file host (OVH S3) | maintainer's, PS5 13.60 | 8 / 16 | 6.1 / 13.3 | b3, 64 KB receive buffer, 1 Dec |
| same | same | 8 / 32 | 27.9 / 61.7 | b4, 512 KB receive buffer, 1 MiB writes, 1 Dec |
| same, the PC's browser (Brave) | same | browser | about 33 | 1 Dec |

Add a row for each measurement. Compare 1 connection against the default.

## Releases

GitHub releases on `jpemendonca/PS5-Download-Manager`. Asset: `PS5-Download-Manager.elf`. A release is published only on the maintainer's explicit request. The steps are in `AGENTS.md`.

## Decisions

- **2026-12-28: the package can be installed without being kept.** A second tick, off at first, because a game of 222 GB needed twice its size. It gives up seeding and starting again from the drive: a failed installation is downloaded again from the beginning, and the page says so before it starts.
- **2026-12-28: a PKG can be installed while its torrent downloads** (asked for in issue 25). Off unless the user ticks it, and said to be in testing: it saves the time of the installation, not space, and depends on the PS5 waiting when the torrent is slow. The torrent keeps the whole file, so a failed installation is done again when the download ends. Validated on a PS5 14.23 with a package of 222 GB.
- **2026-12-21: torrents on the console itself** (maintainer), with a tab to follow them and stop seeding. This replaces the decision of 5 Dec; TorBox stays as an option. libtorrent was chosen over libtransmission (it wants C++20 and about ten more libraries), aria2 (no uTP and no port mapping) and an engine of our own (years of work). Seeding is on with an end, ratio 1.0, so that the PS5 gives back what it took and then stops.
- **2026-12-20: files on exFAT and FAT32 are written in order** (maintainer, after issue 7). Downloads to a USB drive crawled and could not be paused or cancelled, and the space was taken by the `.part` file. Writing the parts where they go made the drive fill the file with zeros first. Connections now fetch 4 MiB chunks in order and wait to write them; the internal drive keeps the segments. This costs up to 4 MiB of memory per connection on those drives, against 1 MiB elsewhere.

- **2026-12-18: a Help tab, an extraction section, and rest mode left to the warnings** (maintainer, after b58 on the PS5 and report 6MFA). A friend of the maintainer put the PS5 in rest mode during a download and it crashed on waking: the log shows the page's socket closing, every connection losing the network, then nothing. The maintainer judged rest mode a known weakness of jailbroken consoles, not ours, so the payload does nothing about it; a Help tab answers the common questions with it first, and a line under Downloads asks not to use rest mode while something downloads or extracts. The extraction running now is shown like a download, with its history, in one Extractions card on the Downloads tab; the file job notice at the top stays, one line on a solid background (theme art showed through it). The extract window says in full where the files will go, the archive password is typed in plain view, and the QR screen on the PS5 has an arrow saying the page goes on below.
- **2026-12-18: pictures of games, and a review by game before installing** (maintainer, after ProsperoMgr 1.2.1; no code taken from it). Packages show the `icon0.png` they carry, game and app folders show `sce_sys/icon0.png` and their name, and anything else falls back to the installed game's picture in `/user/appmeta`. The PS5's own app database would find more pictures, but reading it needs SQLite, a new dependency. The window before installing groups packages by game, numbers them in install order, colours their type and warns about a missing base game or a game already installed. Picking several packages at once in the Install PKG tab and skipping the updates of a base game that failed were left out (maintainer: they could complicate things).
- **2026-12-18: a support balloon now and then** (maintainer). At the top of the page, where the update balloon goes, and never with it: "Enjoying PS5 Download Manager? If it helped you, consider supporting the project.", with Support (the same window) and a close button. It comes from the second finished download in the history. Closed, it comes back 7 days later; after Support, 30 days later. The PS5 keeps the date in `settings.json` (`support_after`), so an answer on the phone also holds on the TV. The maintainer first heard "after the 5th download" and found it too rare.
- **2026-12-05: magnet links through TorBox, not torrent code** (maintainer; replaced on 21 Dec). A torrent library needs Boost and OpenSSL ported to the PS5; TorBox needs only the HTTP client. `api.torbox.app` is the one host the payload asks on its own, and only with the user's key. A file found on a page is no longer taken for another page's file, and one like a download from before is asked about.

- **2026-12-04: a Support button on the page** (maintainer). It opens a window with LivePix (Pix, from Brazil) and Ko-fi (card or PayPal), each with a QR code drawn by the page itself and, off the TV, a link. Nothing is fetched: the user's phone opens the site. Ko-fi replaces Buy Me a Coffee, which keeps 5% of each gift.
- **2026-12-04: free space is checked before an installation** (maintainer). Games go to the console's own storage (`/user`), so a package is refused when it does not fit there with 512 MB to spare, both when it is queued and when its turn comes. The page shows the space left after it, as ProsperoMgr does. Every Install button first asks, in a window with what the packages need, what is free now and what will be free after; when they do not fit, the window only goes back. Downloads and extractions already checked their space; their message is now shown in the user's language.

- **2026-12-03: a page opens without asking, one link at a time in the box, and the log out of the tabs** (maintainer, after testing b16: the question and the error got in the way). The log is a small button at the bottom of the page. PKGs can be deleted from the Install PKG tab, after the usual confirmation.
- **2026-12-03: PKGs are installed here** (maintainer), from inside our own process. ProsperoMgr starts a helper through the ELF loader on port 9021 instead, which would not work without that loader.
- **2026-12-03: the link of an open page is found by reading the browser's memory** (maintainer, told what it reads and that hosts the site produced are asked). Read only, for 2 minutes, for a link the user gave.
- **2026-12-03: no fields for a cookie and other headers on the page** (maintainer): nobody would use them. Pasting a cURL command still works.

- **2026-12-02: no checksums on the page** (maintainer). The button only got in the way.
- **2026-12-02: the file manager shows actions only for what is selected** (maintainer found the row of buttons confusing). Move and copy ask for the folder at once, instead of cut, copy and paste.

- **2026-12-02: libarchive, mbedTLS, zlib, liblzma and zstd for extraction** (maintainer). libarchive does not open rar and 7z with a password, so that part is ours, with no UnRAR code: its licence does not combine with the GPL.

- **2026-12-01: reuse the OmniPad and BlueBird shell, licence GPL-3.0.** Log, notifications, page server, tile and build come from those projects, which are GPL-3.0, so this project is too.
- **2026-12-01: ProsperoMgr is a reference only.** Its behaviour guides the file manager; none of its code is copied.
- **2026-12-01: HTTPS through the system libraries.** The PS5 already ships `libSceHttp` and `libSceSsl`, and the payload SDK has a sample that uses them, so no TLS library is vendored. Confirmed for TLS itself by the step 0 spike; the certificates are not (next decision).
- **2026-12-01: embed the Mozilla root CA bundle** (maintainer's choice over accepting any certificate). The payload sees no CA store, so it loads its own roots with `sceHttpsLoadCert`. The bundle is MPL-2.0 data, listed in `docs/THIRD_PARTY.md` when it lands, and refreshed with each release.
- **2026-12-01: 32 connections by default, and no certificate check** (maintainer). 32 connections reached 61.7 MB/s against 27.9 with 8; 64 added nothing. HTTPS does not work with verification on, so the page has no option for it and every download skips it.
- **2026-12-01: one HTTP/1.1 connection per worker,** never HTTP/2, so each segment gets its own TCP connection.
- **2026-12-01: cancel always deletes the temporary files** (asked by the maintainer). A cancelled download leaves nothing behind; there is no "cancel but keep the part file" option.
