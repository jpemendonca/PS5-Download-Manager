# PS5 Download Manager

A payload for jailbroken PS5 consoles. Paste a link on a web page served by the console, and the PS5 downloads the file straight to the folder you choose, using several connections at once to go faster. It extracts archives and installs PKGs on the console too, and a small file manager on the same page moves, copies, renames and deletes files.

Download: [latest release](https://github.com/jpemendonca/PS5-Download-Manager/releases/latest). Tutorial em português: [imagem passo a passo](docs/images/tutorial-pt.png).

If PS5 Download Manager helps you, you can support it on [Buy Me a Coffee](https://buymeacoffee.com/jpemendonca), or with Pix on [LivePix](https://livepix.gg/jpemendonca) from Brazil.

## How to use it

1. Send `PS5-Download-Manager.elf` to the PS5 with your payload loader and start it. A notification shows the address of the page.
2. Open the page from the tile in the Media tab, or go to `http://<PS5_IP>:8130` on a phone or PC on the same network. On the TV, the page shows a QR code and the address to open it on your phone, where you can paste the link instead of typing it with the controller. Both screens show the progress.
3. On the phone or PC, paste a link, pick a folder, press Download.
4. In the Files tab, or in the download history, extract the file if it is an archive, and move it where it belongs.
5. If it is a PKG, press Install.

![Step by step](docs/images/tutorial-en.png)

## What it does

Downloads:

- Up to 64 connections per file, 32 by default. If the server takes fewer, the download goes on with the ones it accepts.
- Pause, resume (also after a restart of the payload), retry, and a new link for a download whose link expired. Cancelling deletes what was downloaded.
- A queue: more links can be added while one downloads.
- Saves to the console or straight to an external drive, with favourite folders and a speed limit.
- A history of finished and cancelled downloads, where each file can be extracted, moved or deleted.
- Asks the console to stay awake while it works.

Archives:

- Extracts zip, rar, 7z, tar, tar.gz and tar.xz on the console, also with a password or split in parts.
- Extracts into a new subfolder or straight into the folder you pick. It checks first that everything fits and never replaces a file.
- A history of extractions, with the PKGs that came out of each archive.
- Solid archives in the old RAR4 format are not supported.

PKGs:

- Installs PKGs from the Files tab, the histories, or the Install PKG tab, which finds the ones on the console and the drives. Before installing, it shows how much space the console will have left, and a package that does not fit is not installed. The PKG can be deleted there once the game is installed.
- A queue that puts the game first, then its update, then its DLC. It shows the progress, and the reason when the PS5 refuses one.
- Says "installed" only when the PS5 says so. The PKG file is never deleted on its own.

Updates:

- When a new version is out, the PS5 tells you, and the page shows it with an Update button. The payload downloads it from this project's GitHub and starts it in place of the running one. It never updates on its own.
- To look for updates, the payload asks GitHub for this project's latest release, at start and every 6 hours. It sends nothing else there, and there is no telemetry.

Files:

- Browse, create folders, rename, copy, move and delete on `/data`, USB drives (`/mnt/usb0` to `/mnt/usb7`), `/mnt/ext0` and `/mnt/ext1`.
- Deleting always asks first. The PS5 has no recycle bin.

The page is in English and Portuguese.

## Which links work

- Direct HTTP and HTTPS links to a file.
- Page links of Pixeldrain, MediaFire, Google Drive, Dropbox and GitHub.
- Pages of other sites, with a captcha for example: the page opens by itself in the PS5's browser. Pass the check and press the site's download button on the TV. For 2 minutes the payload looks for the file's link and starts the download by itself. It does not work with every site. The other way is to do it on a phone or PC and paste the direct link.

To find that link, the payload reads the memory of the PS5's browser. It does so only after you give it a link that opens a page, only for those 2 minutes, changes nothing there and keeps nothing but the link. It asks the hosts of the likely links whether they are the file.

Torrents and Mega do not work.

## Good to know

- **HTTPS certificates are not checked.** The PS5 gives a payload no certificate store. Downloads over HTTPS are encrypted, but the payload cannot tell whether the server is the real one.
- **Anyone on your network can open the page.** It has no password. Use it on a network you trust.
- The log is behind the Log button at the bottom of the page, and on the console at `/data/ps5dm/ps5dm.txt`. Send it along when you report a problem. It holds the hosts and paths of your links, without their query strings.

## Building

Get the extraction libraries once with `bash tools/get-deps.sh`. Then, in WSL or Linux, with the [PS5 payload SDK](https://github.com/ps5-payload-dev/sdk) in `/opt/ps5-payload-sdk`:

```bash
make test
```

```bash
export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk && make
```

To work on the page without a PS5, run the mock server and open `http://localhost:8130`, or `http://127.0.0.1:8130` for what the TV shows. Its API is fake: downloads move by themselves and the files live in memory.

```bash
python tools/mock_server.py
```

## Licence

GPL-3.0. See `LICENSE`. Third-party parts are listed in `docs/THIRD_PARTY.md`.
