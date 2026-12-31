# PS5 Download Manager

A payload for jailbroken PS5 consoles. Paste a link on a web page served by the console, and the PS5 downloads the file straight to the folder you choose, using several connections at once to go faster. It downloads and seeds torrents, extracts archives and installs PKGs on the console too, and a small file manager on the same page moves, copies, renames and deletes files.

Download: [latest release](https://github.com/jpemendonca/PS5-Download-Manager/releases/latest). Tutorial em português: [imagem passo a passo](docs/images/tutorial-pt.png).

If PS5 Download Manager helps you, you can support it on [Ko-fi](https://ko-fi.com/jpemendonca), or with Pix on [LivePix](https://livepix.gg/jpemendonca) from Brazil. The Support button on the page shows both, with a QR code to scan from the TV. After your second finished download, a small balloon at the top of the page asks for support now and then; close it and it waits a week.

## How to use it

1. Send `PS5-Download-Manager.elf` to the PS5 with your payload loader and start it. A notification shows the address of the page.
2. Open the page from the tile in the Media tab (if PS5 Download Manager is not running, the tile says how to start it and opens the page by itself once it is), or go to `http://<PS5_IP>:8130` on a phone or PC on the same network. On the TV, the page shows a QR code and the address to open it on your phone (or a brief offline notice when the PS5 is not connected to a network), and automatically follows new downloads, extractions and PKG installs started from another device. Both screens show the progress.
3. On the phone or PC, paste a link, pick a folder, press Download.
4. In the Files tab, or in the download history, extract the file if it is an archive, and move it where it belongs.
5. If it is a PKG, press Install.

![Step by step](docs/images/tutorial-en.png)

## What it does

Downloads:

- Up to 64 connections per file, 32 by default (with an Automatic option), and editable per download at any time (even while running). If the server takes fewer, the download goes on with the ones it accepts.
- Pause, resume (also after a restart or unexpected reboot, with synced state backups), retry, and a new link for a download whose link expired. If the server no longer supports resume or the file has changed, the partial file is kept. Check the drive and retry with a link to the original file. Cancelling deletes what was downloaded.
- A queue: more links can be added while one downloads.
- Saves to the console or straight to an external drive, with favourite folders and a speed limit.
- A unified Downloads list with quick filters (All, Active, Done, Extractions): running downloads and extractions sit at the top, freshly completed PKGs and archives stay right below with direct Install and Extract buttons, and older history is kept underneath.
- A Saved tab for links to download later, each with a description. Save one there or with "Save for later" beside Download; the list stays on the console.
- Asks the console to stay awake while it works.

Torrents:

- Paste a magnet link or a link to a `.torrent` file, open a `.torrent` file from your phone or PC, or pick one in the Files tab. A window shows the files, the size and the free space: choose what you want and where it goes.
- The Torrents tab shows what is downloading, what is being seeded and what is finished, with the speed, the people connected and how much was sent.
- When a torrent finishes, the PS5 seeds it until it has sent as much as it downloaded. You can change that, stop it at any time, seed again later, or turn seeding off.
- A PKG can be installed while its torrent downloads: tick "Install the PKG while it downloads" when you choose the files. This is being tested. It needs a folder on the console's own storage, with room for the PKG and for the installed game, and it can fail when the torrent stops for long; the download goes on, and you install the PKG when it ends. Tick "Do not keep the PKG" below it to need room for only one copy: what was installed is thrown away as it goes, nothing is seeded afterwards, and a failed installation means downloading it all again.
- Finished files can be moved, installed and extracted while they are seeded.
- An upload limit (2 MB/s at first), and the speed limit of the Downloads tab holds for torrents too. The port is opened on the router by itself when the router allows it.
- Everything goes on from where it was after a restart.

Archives:

- Extracts zip, rar, 7z, tar, tar.gz and tar.xz on the console, also with a password or split in parts.
- Extracts into a new subfolder or straight into the folder you pick. It checks first that everything fits and never replaces a file.
- Active extractions and finished results (with the PKGs found inside each archive) appear right inside the Downloads list alongside your downloads.
- Solid archives in the old RAR4 format are not supported.

PKGs:

- Installs PKGs from the Files tab, the histories, or the Install PKG tab, which finds the ones on the console and the drives. Before installing, it shows the packages by game, with the game's picture, each package's type and the order they install in, warns when an update or DLC has no base game on the console or in the list, and shows how much space the console will have left; a package that does not fit is not installed. The PKG can be deleted there once the game is installed.
- A queue that puts the game first, then its update, then its DLC. It shows the progress, and the reason when the PS5 refuses one.
- Shows the game's picture on the packages, and on game and app folders in the Files tab (such as `/data/homebrew`).
- Says "installed" only when the PS5 says so. The PKG file is never deleted on its own.

Files:

- Browse, create folders, rename, copy, move and delete on `/data`, USB drives (`/mnt/usb0` to `/mnt/usb7`), `/mnt/ext0` and `/mnt/ext1`.
- Deleting always asks first, and cannot be undone.

A Help tab answers the common questions: rest mode (don't: the console freezes the download and can crash on waking), playing while it downloads, extracts or installs, and external drives.

The page and notifications are in English, Portuguese, Spanish, French, German, Russian and Japanese. They follow the console's language, and the page has a selector at the top.

Horizonte is the default theme. Its astronaut rides the progress bar as your download advances. Choose **Electric** for a simple navy and cyan layout with the app icon and a plain progress bar. The **Theme** menu also offers Cartucho, Sky, Akira, Arcade, Neko and Turbo. Each browser remembers its own choice. Progress animations follow your device's reduced motion preference.

## Which links work

- Direct HTTP and HTTPS links to a file.
- Page links of Pixeldrain, MediaFire, Google Drive, Dropbox and GitHub.
- Pages of other sites, with a captcha for example: the page opens by itself in the PS5's browser. Pass the check and press the site's download button on the TV. For 2 minutes the payload looks for the file's link and starts the download by itself. It does not work with every site. The other way is to do it on a phone or PC and paste the direct link.

To find that link, the payload reads the memory of the PS5's browser. It does so only after you give it a link that opens a page, only for those 2 minutes, changes nothing there and keeps nothing but the link. It asks the hosts of the likely links whether they are the file.

- Magnet links and links to `.torrent` files.
- With a [TorBox](https://torbox.app) account, links can go through it instead. Open the TorBox box under the link box and save your TorBox API key once. "Use TorBox" then appears under the link box: it starts ticked for magnet links, and you can tick it for any other link. TorBox downloads the torrent on its servers, and the PS5 then downloads the files from TorBox, with the connections you picked. With several files, the page asks which ones you want. The key stays on the console and is sent only to TorBox.

Mega does not work.

## Good to know

- **HTTPS certificates are not checked.** The PS5 gives a payload no certificate store. Downloads over HTTPS are encrypted, but the payload cannot tell whether the server is the real one.
- **Torrents show your IP address to others.** Everyone who shares a torrent sees the address of everyone else in it. The page says so before the first one, and nothing connects until you accept. Only download what you have the right to.
- **Anyone on your network can open the page.** It has no password. Use it on a network you trust.
- The log is behind the Log button at the bottom of the page, and on the console at `/data/ps5dm/ps5dm.txt`. Send it along when you report a problem. It holds the hosts and paths of your links, without their query strings.
- **Updates.** From this version on, a balloon at the top of the page says when a new version is out. Press Update and PS5 Download Manager downloads it from GitHub into `/data/ps5dm/update/` and restarts, once nothing is downloading, extracting or installing. The updated file stays there: even if you start an older copy after a reboot (from a USB drive, Payload Manager, ProsperoMgr or any loader, online or offline), it automatically hands over to the newer version. The file is checked against the SHA-256 GitHub publishes before it runs, and it is started through your loader's elfldr (port 9021); if your loader has none, the new file waits in `/data/ps5dm/update/` and you send it yourself. It asks GitHub for the latest version when it starts and every 6 hours, and sends nothing else.
- **Sending a report.** Something not working? Press "Send report" at the bottom of the page, say what happened if you want, and press Send. Nothing leaves your console unless you do. A report holds the log, the version and build, the console firmware, the state of your downloads, file jobs and TorBox list, how your torrents are going without their names (links without their query strings, never your TorBox key) and your message. It goes to a small API run by the maintainer on Cloudflare and is deleted after 90 days. Your IP address is not stored: only a salted hash of it, kept for up to two days, to limit how often one address can send. You get a 4-character code: quote it on GitHub or Reddit so the report can be found.

## Building

Get the extraction and torrent libraries once with `bash tools/get-deps.sh`. Then, in WSL or Linux, with the [PS5 payload SDK](https://github.com/ps5-payload-dev/sdk) in `/opt/ps5-payload-sdk`:

```bash
make test
```

```bash
export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk && make
```

The SDK decides which firmware the payload starts on: built with one that does not know the console's firmware, it exits before `main`, with no notification and no log. SDK v0.50 covers up to 14.22. For 14.23, 14.40 and 14.42, install the SDK from its main branch at commit [`dfcd88c5`](https://github.com/ps5-payload-dev/sdk/commit/dfcd88c5) or newer.

To work on the page without a PS5, run the mock server and open `http://localhost:8130`, or `http://127.0.0.1:8130` for what the TV shows. Its API is fake: downloads move by themselves and the files live in memory.

```bash
python tools/mock_server.py
```

## Credits

- [ProsperoMgr](https://github.com/notmaj0r/ProsperoMgr) by notmaj0r: the reference for how a PS5 file manager behaves, for updating the payload from GitHub, and for showing game pictures and reviewing packages by game before installing. No code was copied from it.
- [OmniPad CE](https://github.com/jpemendonca/OmniPad-CE) and BlueBird, sibling projects: the payload's shell (log, notifications, page server, Media tab tile and build) comes from them.
- The [PS5 payload SDK](https://github.com/ps5-payload-dev/sdk), which builds the payload.
- [libarchive](https://github.com/libarchive/libarchive), [mbedTLS](https://github.com/Mbed-TLS/mbedtls), [zlib](https://github.com/madler/zlib), [XZ Utils](https://github.com/tukaani-project/xz) and [zstd](https://github.com/facebook/zstd) for extraction, [libtorrent](https://github.com/arvidn/libtorrent), [Boost](https://www.boost.org) and [OpenSSL](https://github.com/openssl/openssl) for torrents, and Mozilla's root certificates for HTTPS.

## Licence

GPL-3.0. See `LICENSE`. Third-party parts are listed in `docs/THIRD_PARTY.md`.
