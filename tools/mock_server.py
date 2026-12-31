#!/usr/bin/env python3
"""Serve web/index.html with a fake PS5 Download Manager API, to work on the page without a PS5.

Downloads progress by themselves; the file manager works on an in-memory tree.
Usage: python tools/mock_server.py [port]   (default port 8130)
http://localhost:8130 is the page of a phone or PC, http://127.0.0.1:8130 the one on the TV.
"""
import json
import re
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

ROOT = Path(__file__).resolve().parent.parent
PAGE = ROOT / "web" / "index.html"
_VER = (ROOT / "src" / "version.h").read_text(encoding="utf-8")
VERSION = re.search(r'#define PSDM_VERSION "([^"]+)"', _VER).group(1)
BUILD = int(re.search(r"#define PSDM_BUILD\s+(\d+)", _VER).group(1))
START = time.time()
LOCK = threading.Lock()
GB = 1024 ** 3

TREE = {
    "/data": {"dir": True},
    "/data/ps5dm": {"dir": True},
    "/data/games": {"dir": True},
    "/data/games/backup-saves.zip": {"dir": False, "size": 12 * GB},
    "/data/homebrew": {"dir": True},
    "/data/homebrew/store.pkg": {"dir": False, "size": 48 * 1024 ** 2},
    "/data/homebrew/store-update.pkg": {"dir": False, "size": 12 * 1024 ** 2},
    "/data/homebrew/Homebrew Store": {"dir": True},
    "/data/homebrew/Homebrew Store/sce_sys": {"dir": True},
    "/data/homebrew/extra-levels.pkg": {"dir": False, "size": 2 * GB},
    "/data/readme.txt": {"dir": False, "size": 2048},
    "/mnt/usb0": {"dir": True},
    "/mnt/usb0/backup": {"dir": True},
    "/mnt/usb0/games": {"dir": True},
    "/mnt/usb0/games/big-game.pkg": {"dir": False, "size": int(60.1 * GB)},
}
DOWNLOADS = [
    {"id": 1, "name": "my-homebrew.zip", "host": "files.example.org", "dir": "/data/games", "state": "running",
     "size": int(25.69 * GB), "done": int(3.1 * GB), "speed": 0, "avg": 0, "eta": -1, "conns": 8, "active": 4,
     "accepted": 4, "refused": 4, "ranges": True, "insecure": False, "cert_error": False, "error": ""},
    {"id": 2, "name": "OBS-Studio-30.2.3-Windows.zip", "host": "github.com", "dir": "/data", "state": "done",
     "size": 158525553, "done": 158525553, "speed": 0, "avg": 18_400_000, "eta": -1, "conns": 8, "active": 0,
     "accepted": 8, "refused": 0, "ranges": True, "insecure": False, "cert_error": False, "error": ""},
    {"id": 3, "name": "", "host": "example.org", "dir": "/data", "state": "failed", "size": -1, "done": 0, "speed": 0,
     "avg": 0, "eta": -1, "conns": 8, "active": 0, "accepted": 0, "refused": 0, "ranges": False, "insecure": False,
     "cert_error": False, "page_error": True, "error": "the link opens a web page, not a file"},
]
JOB = None


def pkg(path, name, kind, size, title_id="CUSA00000", icon=True, installed=False):
    return {"path": path, "name": name, "title_id": title_id, "content_id": "UP0000-%s_00-0000000000000000" % title_id, "version": "01.00",
            "kind": kind, "size": size, "icon": icon, "installed": installed, "installed_version": "01.000.000" if installed else ""}


FOUND = [pkg("/data/homebrew/store.pkg", "Homebrew Store", "game", 48 * 1024 ** 2),
         pkg("/data/homebrew/store-update.pkg", "Homebrew Store", "update", 12 * 1024 ** 2),
         pkg("/data/homebrew/extra-levels.pkg", "Space Racer", "dlc", 2 * GB, "PPSA09999", icon=False),
         pkg("/mnt/usb0/games/big-game.pkg", "Big Game", "game", int(60.1 * GB), "PPSA01234", icon=False, installed=True)]
# Game folders, as /api/pkg/games tells them
GAMES = {"/data/homebrew": [{"path": "/data/homebrew/Homebrew Store", "name": "Homebrew Store", "title_id": "LAPY20001",
                             "content_id": "", "version": "01.000.000", "kind": "game", "size": 0, "icon": True}]}
ICON = ROOT / "assets" / "launcher" / "icon0.png"
PKG_FREE = 42 * GB  # free on the console, for the installations
INSTALLS = [dict(pkg("/mnt/usb0/backup/old.pkg", "Old Homebrew", "game", 3 * GB), id=1, state="failed", time=int(START), got=0, total=0,
                 code=0x80b21104, error="space"),
            dict(pkg("/data/homebrew/store.pkg", "Homebrew Store", "game", 48 * 1024 ** 2), id=2, state="done", time=int(START), got=0,
                 total=0, code=0, error="")]
SCANNED = False
PHONE = 0
EXTRACTIONS = [
    {"id": 2, "time": int(START), "state": "done", "code": "", "error": "", "name": "my-homebrew.zip", "out": "/data/homebrew",
     "pkgs": ["/data/homebrew/store.pkg", "/data/homebrew/store-update.pkg"]},
    {"id": 1, "time": int(START) - 90000, "state": "failed", "code": "damaged", "error": "damaged: part2.rar", "name": "backup.part1.rar",
     "out": "/data/games", "pkgs": []},
]
SAVED = [{"id": 2, "url": "https://files.example.org/games/my-homebrew.zip?token=abc", "note": "Homebrew pack for the weekend", "added": int(START) - 86400, "downloaded": 0},
         {"id": 1, "url": "magnet:?xt=urn:btih:0123456789abcdef&dn=Some+Linux+ISO", "note": "", "added": int(START) - 172800, "downloaded": int(START) - 3600}]
SAVED_NEXT = 3
HISTORY = [{"id": 1, "state": "done", "name": "store.pkg", "path": "/data/homebrew/store.pkg", "size": 48 * 1024 ** 2, "time": int(START)}]
CATCH = None
SETTINGS = {"limit": 0, "favorites": ["/data/games"], "torbox": False}
# A newer release, as GitHub would answer; POST /api/update walks it through downloading and launching
UPDATE = {"current": VERSION, "latest": "1.3.0", "available": True, "state": "idle", "error": "",
          "loaded": 0, "total": -1}
UPDATE_AT = 0
SUPPORT = True              # the support balloon is due until the page answers it
TORBOX = []  # magnet links waiting for TorBox: adding, waiting (progress grows), then choose
NEXT_ID = 4
TORRENT = {"running": True, "accepted": False, "down": 0, "up": 0, "port": 28130, "open": "open", "dht": 214, "up_limit": 2 * 1024 ** 2, "ratio": 100,
           "awake": False, "map_port": True, "error": ""}


def torrent(tid, state, name, size, **more):
    t = {"id": tid, "state": state, "sub": "", "check": -1, "size": size, "done": 0, "down": 0, "up": 0, "sent": 0, "ratio": 0.0, "goal": -2, "peers": 0, "seeds": 0,
         "added": int(START) - 9000, "finished": 0, "files": 3, "single": False, "keep": True, "name": name, "dir": "/data/downloads", "path": "/data/downloads/" + name if name else "",
         "why": "", "error": "", "pkg": "", "arc": ""}
    t.update(more)
    return t


# One in every state the page can show
TORRENTS = [
    torrent(1, "finished", "Old Homebrew Pack", 3 * GB, done=3 * GB, sent=int(3.1 * GB), finished=int(START) - 86400, why="ratio"),
    torrent(2, "finished", "Deleted Demo.zip", GB, done=GB, sent=GB // 5, finished=int(START) - 90000, why="deleted", single=True),
    torrent(3, "seeding", "Homebrew Store Pack", 5 * GB, done=5 * GB, sent=2 * GB, up=1200 * 1024, peers=14, seeds=2, finished=int(START) - 4000,
            path="/data/homebrew", pkg="/data/homebrew/store.pkg"),
    torrent(4, "seeding", "Another Archive.zip", GB, sub="queued", done=GB, sent=0, goal=-1, finished=int(START) - 2000, single=True, arc="/data/downloads/Another Archive.zip"),
    torrent(5, "failed", "Broken Drive Set", 9 * GB, done=2 * GB, error="the drive gave an error: Input/output error"),
    torrent(6, "downloading", "Waiting In Line", 4 * GB, sub="queued"),
    torrent(7, "downloading", "On The Unplugged Drive", 4 * GB, sub="no_drive", done=GB, dir="/mnt/usb0"),
    torrent(8, "downloading", "Nobody Has This", 700 * 1024 ** 2, sub="no_peers", done=90 * 1024 ** 2),
    torrent(9, "downloading", "Being Checked", 8 * GB, sub="checking", check=41),
    torrent(10, "downloading", "A Paused One", 8 * GB, sub="paused", done=3 * GB, sent=GB // 3),
    torrent(11, "getting", "", 0, files=0),
    torrent(12, "choosing", "Some Linux ISO", 6 * GB),
    torrent(14, "choosing", "Big Homebrew Game", 9 * GB, pkgs=True),
    torrent(15, "downloading", "Homebrew Installed Meanwhile", 30 * GB, done=9 * GB, down=52 * 1024 ** 2, up=400 * 1024, peers=31, seeds=20, sub=""),
    torrent(16, "downloading", "Homebrew The PS5 Refused", 30 * GB, done=3 * GB, down=21 * 1024 ** 2, peers=12, seeds=4),
    torrent(17, "downloading", "Homebrew That Is Not Kept", 60 * GB, done=21 * GB, down=71 * 1024 ** 2, up=300 * 1024, peers=40, seeds=22, keep=False, path=""),
    torrent(18, "finished", "Homebrew Installed And Not Kept", 20 * GB, done=20 * GB, sent=GB, finished=int(START) - 3000, why="installed", keep=False, path=""),
    torrent(19, "failed", "Homebrew Not Kept And Refused", 20 * GB, error="the PS5 did not install the package", keep=False, path=""),
    torrent(13, "downloading", "Linux Collection 2026 with a rather long name to see how it wraps", 40 * GB, done=11 * GB, sent=GB, down=38 * 1024 ** 2, up=900 * 1024, peers=57, seeds=31),
]
# Packages installed while their torrent downloads
STREAMS = [{"torrent": 15, "state": "installing", "ready": 9 * GB, "start": 64 * 1024 ** 2, "size": 30 * GB, "got": 8 * GB, "total": 30 * GB, "code": 0, "error": ""},
           {"torrent": 16, "state": "failed", "ready": 3 * GB, "start": 64 * 1024 ** 2, "size": 30 * GB, "got": 0, "total": 0, "code": 0x80B2116F, "error": ""},
           {"torrent": 17, "state": "installing", "ready": 21 * GB, "start": 64 * 1024 ** 2, "size": 60 * GB, "got": 19 * GB, "total": 60 * GB, "code": 0, "error": ""},
           {"torrent": 18, "state": "done", "ready": 20 * GB, "start": 64 * 1024 ** 2, "size": 20 * GB, "got": 20 * GB, "total": 20 * GB, "code": 0, "error": ""},
           {"torrent": 19, "state": "failed", "ready": 0, "start": 64 * 1024 ** 2, "size": 20 * GB, "got": 0, "total": 0, "code": 0x80B2116F, "error": ""}]
PKG_FILES = [("game/Big Homebrew Game.pkg", 0.9), ("game/update.PKG", 0.09), ("read me.txt", 0.01)]
TOR_FILES = [("disc/linux-1.iso", 0.6), ("disc/linux-2.iso", 0.39), ("readme and checksums.txt", 0.01)]


def torrent_detail(t):
    return {"id": t["id"], "state": t["state"], "hash": "0123456789abcdef0123456789abcdef01234567", "piece": 4194304, "hold": 5 * GB, "name": t["name"], "dir": t["dir"], "error": t["error"],
            "files": [{"i": i, "size": int(t["size"] * part), "done": int(t["done"] * part), "want": i not in t.get("off", []), "path": path}
                      for i, (path, part) in enumerate(PKG_FILES if t.get("pkgs") else TOR_FILES)] if t["size"] else [],
            "trackers": [{"ok": True, "host": "tracker.example.org", "answer": ""}, {"ok": False, "host": "tracker.example.com", "answer": "timed out"}]}


def tick_torrents():
    for t in TORRENTS:
        if t["state"] == "getting" and t["sub"] != "paused" and t["id"] > 19:
            t["age"] = t.get("age", 0) + 1
            if t["age"] > 3:
                t.update(state="choosing", name=t["name"] or "Freshly Added", size=6 * GB, files=3)
        if t["state"] == "downloading" and not t["sub"]:
            t["done"] = min(t["size"], t["done"] + (t["down"] if t["id"] in (13, 15, 16, 17) else t["size"] // 12))
            if t["done"] == t["size"]:
                t.update(state="seeding", down=0, up=700 * 1024, finished=int(time.time()), path=t["dir"] + "/" + t["name"])
                if not t["keep"]:
                    t.update(state="finished", up=0, why="installed", path="")
        if t["state"] == "seeding" and not t["sub"]:
            t["sent"] += t["up"]
    for s in STREAMS:
        if s["state"] == "waiting":
            s["ready"] += 16 * 1024 ** 2
            if s["ready"] > s["start"]:
                s.update(state="installing", total=s["size"])
        elif s["state"] == "installing":
            s["got"] = min(s["total"], s["got"] + s["total"] // 40)
            if s["got"] == s["total"]:
                s["state"] = "done"
    TORRENT.update(down=sum(t["down"] for t in TORRENTS), up=sum(t["up"] for t in TORRENTS))


def post_torrents(rest, b, raw):
    """What the page sent to /api/torrents/<rest>: the status and the answer"""
    if rest == ["settings"]:
        TORRENT.update(b)
        return 200, {"ok": True}
    if not rest or rest[0] in ("file", "open"):
        link = b.get("link", "")
        if not TORRENT["accepted"]:
            return 400, {"ok": False, "error": "the notice about torrents was not accepted"}
        if not rest and not link.startswith(("magnet:", "http")):
            return 400, {"ok": False, "error": "this is not a magnet link or a link to a .torrent"}
        if rest == ["file"] and not raw.startswith(b"d"):
            return 400, {"ok": False, "error": "this is not a .torrent file"}
        tid = max([t["id"] for t in TORRENTS] + [19]) + 1
        TORRENTS.append(torrent(tid, "getting", parse_qs(urlparse(link).query).get("dn", [""])[0], 0, files=0, dir=b.get("dir", "/data")))
        return 200, {"ok": True, "id": tid}
    t = next((x for x in TORRENTS if x["id"] == int(rest[0])), None)
    act = rest[1]
    if not t:
        return 409, {"ok": False, "error": "no such torrent"}
    if act in ("start", "files"):
        if not b.get("files"):
            return 409, {"ok": False, "error": "choose at least one file"}
        t["off"] = [i for i in range(len(TOR_FILES)) if i not in b["files"]]
        if act == "start":
            t.update(state="downloading", dir=b["dir"], down=60 * 1024 ** 2, peers=22, seeds=9)
            t.update(keep=b.get("keep", True))
            if not t["keep"]:
                t["path"] = ""
            if b.get("stream", -1) >= 0:
                STREAMS.append({"torrent": t["id"], "state": "waiting", "ready": 0, "start": 64 * 1024 ** 2, "size": t["size"], "got": 0, "total": 0, "code": 0, "error": ""})
    elif act == "pause":
        t.update(sub="paused", down=0, up=0)
    elif act == "resume":
        t.update(sub="", error="", state="downloading" if t["state"] == "failed" else t["state"], down=9 * 1024 ** 2)
    elif act == "check":
        t.update(sub="checking", check=3, state="downloading")
    elif act == "seed":
        t["goal"] = b.get("goal", t["goal"])
        if not b["on"]:
            t.update(state="finished", why="user", up=0, sub="")
        elif t["state"] == "finished":
            t.update(state="seeding", why="", up=500 * 1024)
    return 200, {"ok": True}
LOG = [f"[12:00:00.000] main | PS5 Download Manager {VERSION} (mock)"]


def tick():
    tick_torrents()
    for d in DOWNLOADS:
        if d["state"] == "running":
            d["speed"] = 30 * 1024 * 1024 if d["active"] >= 4 else 9 * 1024 * 1024
            d["done"] = min(d["size"], d["done"] + d["speed"] // 2) if d["size"] > 0 else d["done"]
            d["avg"] = d["speed"] * 0.9
            d["eta"] = int((d["size"] - d["done"]) / d["speed"]) if d["size"] > 0 else -1
            if d["size"] > 0 and d["done"] >= d["size"]:
                d["state"] = "done"
        if d["state"] == "queued" and not any(x["state"] == "running" for x in DOWNLOADS):
            d["state"] = "running"
            d["size"] = d["size"] if d["size"] > 0 else 2 * GB
            d["name"] = d["name"] or "file.bin"
    for i in INSTALLS:
        if i["state"] == "installing":
            i["got"] = min(i["total"], i["got"] + i["total"] // 10)
            if i["got"] == i["total"]:
                i["state"] = "done"
    if not any(i["state"] == "installing" for i in INSTALLS):
        for i in reversed(INSTALLS):
            if i["state"] == "waiting":
                i["state"], i["total"] = "installing", i["size"]
                break
    if CATCH and CATCH["state"] == "opening":
        CATCH.update(state="watching", left=120)
    elif CATCH and CATCH["state"] == "watching":
        CATCH["left"] -= 1
        if CATCH["left"] < 112:
            CATCH.update(state="choose", files=[{"size": 2 * GB, "name": "game.part1.rar", "host": "cdn.example.org"},
                                                {"size": 700 * 1024, "name": "installer.zip", "host": "ads.example.com"}])
    for j in TORBOX:
        if j["state"] == "adding":
            j.update(state="waiting", size=3 * GB)
        elif j["state"] == "waiting":
            j["progress"] = min(1.0, j["progress"] + 0.08)
            j["speed"] = 80 * 1024 * 1024
            if j["progress"] >= 1:
                j.update(state="choose", speed=0, files=[{"id": 0, "size": 2 * GB, "name": "game.part1.rar"},
                                                         {"id": 1, "size": GB, "name": "game.part2.rar"},
                                                         {"id": 2, "size": 1200, "name": "readme.txt"}])
    global JOB
    if JOB and JOB["state"] == "running":
        # An extraction goes slower, as on the console, so its section on the page can be looked at
        step = JOB["total"] // 40 if JOB["op"] == "extract" else JOB["total"] // 6
        JOB["done"] = min(JOB["total"], JOB["done"] + max(1, step))
        if JOB["op"] == "extract":
            JOB["current"] = "Image0/sce_module/libc.prx"
        if JOB["done"] >= JOB["total"]:
            JOB["state"] = "done"
            finish_job(JOB)


def finish_job(job):
    for src in job["paths"]:
        name = src.rsplit("/", 1)[1]
        moved = {k: v for k, v in TREE.items() if k == src or k.startswith(src + "/")}
        if job["op"] in ("copy", "move"):
            for k, v in moved.items():
                TREE[job["to"] + "/" + name + k[len(src):]] = dict(v)
        if job["op"] in ("move", "delete"):
            for k in moved:
                TREE.pop(k, None)


def roots():
    return [{"path": p, "free": 410 * GB if p == "/data" else 900 * GB, "total": 825 * GB if p == "/data" else 1000 * GB}
            for p in ("/data", "/mnt/usb0")]


def listing(path):
    path = path.rstrip("/") or "/"
    if path not in TREE or not TREE[path]["dir"]:
        return None
    entries = []
    for k, v in TREE.items():
        if k != path and k.rsplit("/", 1)[0] == path:
            entries.append({"name": k.rsplit("/", 1)[1], "dir": v["dir"], "size": v.get("size", 0), "mtime": int(START)})
    entries.sort(key=lambda e: (not e["dir"], e["name"].lower()))
    return {"path": path, "root": path in ("/data", "/mnt/usb0"), "entries": entries}


def update_state():
    if UPDATE_AT:
        t = time.time() - UPDATE_AT
        total = 1381768
        UPDATE.update(state="downloading" if t < 4 else "manual", loaded=min(total, int(total * t / 4)), total=total,
                      error="" if t < 4 else "no loader answers on port 9021 (Connection refused)")
    return UPDATE


class H(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def send(self, code, body, ctype="application/json", extra=None):
        data = body if isinstance(body, bytes) else (json.dumps(body) if not isinstance(body, str) else body).encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(data)

    def body(self):
        n = int(self.headers.get("Content-Length") or 0)
        self.raw = self.rfile.read(n)
        try:
            return json.loads(self.raw or b"{}")
        except ValueError:
            return {}

    def do_GET(self):
        global PHONE
        u = urlparse(self.path)
        q = parse_qs(u.query)
        with LOCK:
            tick()
            if u.path in ("/", "/index.html"):
                return self.send(200, PAGE.read_bytes(), "text/html; charset=utf-8")
            if u.path == "/start":
                return self.send(200, (ROOT / "web" / "start.html").read_bytes(), "text/html; charset=utf-8")
            if u.path.startswith("/art/") and "/" not in u.path[5:] and (ROOT / "web" / "art" / u.path[5:]).is_file():
                return self.send(200, (ROOT / "web" / "art" / u.path[5:]).read_bytes(), "image/jpeg" if u.path.endswith(".jpg") else "image/png")
            if u.path == "/ping":
                return self.send(200, "ps5dm-ok", "text/plain", {"Access-Control-Allow-Origin": "*"})
            if u.path == "/ping.gif":
                return self.send(200, bytes.fromhex("47494638396101000100800000000000ffffff21f90401000000002c00000000010001000002024401003b"), "image/gif")
            if u.path == "/api/state":
                if any(x in (self.headers.get("User-Agent") or "") for x in ("iPhone", "Android", "Mobile")):
                    PHONE = time.time()
                return self.send(200, {"version": VERSION, "build": BUILD, "firmware": "9.60", "lang": "pt", "uptime": int(time.time() - START),
                                       "roots_loaded": 121, "phone": time.time() - PHONE < 6, "address": f"http://192.168.100.14:{self.server.server_port}", "downloads": DOWNLOADS, "settings": SETTINGS, "catch": CATCH, "torbox": TORBOX, "torrents": TORRENTS, "torrent": TORRENT, "streams": STREAMS, "update": update_state(), "support": SUPPORT, "job": JOB and {k: v for k, v in JOB.items() if k != "paths"}})
            if u.path == "/api/log":
                text = "\n".join(LOG) + "\n"
                return self.send(200, text, "text/plain", {"X-Log-Offset": str(len(text))})
            if u.path.startswith("/api/torrents/"):
                t = next((x for x in TORRENTS if x["id"] == int(u.path.rsplit("/", 1)[1])), None)
                return self.send(200, torrent_detail(t)) if t else self.send(404, "not found", "text/plain")
            if u.path == "/api/history":
                return self.send(200, {"history": HISTORY})
            if u.path == "/api/saved":
                return self.send(200, {"saved": SAVED})
            if u.path == "/api/extractions":
                return self.send(200, {"extractions": EXTRACTIONS})
            if u.path == "/api/pkg/games":
                return self.send(200, {"games": GAMES.get(q.get("dir", [""])[0], [])})
            if u.path == "/api/pkg/icon":
                path = q.get("path", [""])[0]
                if any(f["path"] == path and f["icon"] for f in FOUND) or any(g["path"] == path for gs in GAMES.values() for g in gs):
                    return self.send(200, ICON.read_bytes(), "image/png")
                return self.send(404, "no picture", "text/plain")
            if u.path == "/api/pkg":
                return self.send(200, {"installs": INSTALLS, "free": PKG_FREE, "margin": 512 * 1024 ** 2, "scanning": False, "scanned": SCANNED, "found": FOUND if SCANNED else []})
            if u.path == "/api/fs/roots":
                return self.send(200, {"roots": roots()})
            if u.path == "/api/fs/list":
                data = listing(q.get("path", [""])[0])
                return self.send(200, data) if data else self.send(409, {"ok": False, "error": "folder outside the allowed drives"})
        self.send(404, "not found", "text/plain")

    def do_DELETE(self):
        with LOCK:
            did = int(urlparse(self.path).path.rsplit("/", 1)[1])
            items = {"history": HISTORY, "saved": SAVED, "extractions": EXTRACTIONS, "pkg": INSTALLS, "torbox": TORBOX, "torrents": TORRENTS}.get(self.path.split("/")[2], DOWNLOADS)
            items[:] = [d for d in items if d["id"] != did]
        self.send(200, {"ok": True})

    def do_POST(self):
        global NEXT_ID, JOB, SCANNED, CATCH, SAVED_NEXT, UPDATE_AT, SUPPORT
        u = urlparse(self.path)
        b = self.body()
        with LOCK:
            parts = u.path.split("/")
            if parts[:3] == ["", "api", "torrents"]:
                return self.send(*post_torrents(parts[3:], dict(b, dir=b.get("dir") or parse_qs(u.query).get("dir", ["/data"])[0]), self.raw))
            if parts[:3] == ["", "api", "saved"]:
                if len(parts) == 5 and parts[4] == "done":
                    for x in SAVED:
                        if x["id"] == int(parts[3]):
                            x["downloaded"] = int(time.time())
                    return self.send(200, {"ok": True})
                url = str(b.get("url", "")).strip()
                if not url.startswith(("http://", "https://", "magnet:")):
                    return self.send(400, {"ok": False, "error": "only http, https and magnet links can be saved"})
                if len(parts) == 4:
                    for x in SAVED:
                        if x["id"] == int(parts[3]):
                            x.update(url=url, note=b.get("note", ""))
                    return self.send(200, {"ok": True})
                SAVED.insert(0, {"id": SAVED_NEXT, "url": url, "note": b.get("note", ""), "added": int(time.time()), "downloaded": 0})
                SAVED_NEXT += 1
                return self.send(200, {"ok": True, "id": SAVED_NEXT - 1})
            if u.path == "/api/downloads":
                if not str(b.get("url", "")).startswith(("http://", "https://")):
                    return self.send(400, {"ok": False, "error": "the link must start with http:// or https://"})
                DOWNLOADS.append({"id": NEXT_ID, "name": "", "host": urlparse(b["url"]).hostname or "?", "dir": b.get("dir", "/data"),
                                  "state": "queued", "size": -1, "done": 0, "speed": 0, "avg": 0, "eta": -1,
                                  "conns": b.get("connections", 8), "active": 0, "accepted": 0, "refused": 0, "ranges": True,
                                  "insecure": bool(b.get("insecure")), "cert_error": False, "error": ""})
                if "/f/" in b["url"]:
                    DOWNLOADS[-1].update(state="failed", page_error=True, error="the link opens a web page, not a file")
                    CATCH = {"state": "opening", "download": NEXT_ID, "left": 0, "error": "", "host": DOWNLOADS[-1]["host"], "files": []}
                NEXT_ID += 1
                return self.send(200, {"ok": True, "id": NEXT_ID - 1})
            if len(parts) == 5 and parts[2] == "downloads":
                d = next((x for x in DOWNLOADS if x["id"] == int(parts[3])), None)
                if not d:
                    return self.send(409, {"ok": False, "error": "no such download"})
                act = parts[4]
                if act == "pause":
                    d["state"], d["speed"], d["active"] = "paused", 0, 0
                elif act == "conns":
                    c = int(b.get("connections", 0))
                    d["auto_conns"] = (c == 0)
                    d["conns"] = 8 if c == 0 else max(1, min(64, c))
                    if d["state"] == "running":
                        d["active"] = min(d["conns"], 8)
                elif act in ("resume", "retry", "url"):
                    d["state"], d["error"], d["cert_error"], d["active"] = "queued", "", False, 4
                return self.send(200, {"ok": True})
            if u.path == "/api/fs/mkdir":
                p = b.get("path", "")
                if p in TREE:
                    return self.send(409, {"ok": False, "error": "a file or folder with that name exists"})
                TREE[p] = {"dir": True}
                return self.send(200, {"ok": True})
            if u.path == "/api/fs/rename":
                src = b["path"]
                dst = src.rsplit("/", 1)[0] + "/" + b["name"]
                for k in [k for k in TREE if k == src or k.startswith(src + "/")]:
                    TREE[dst + k[len(src):]] = TREE.pop(k)
                return self.send(200, {"ok": True})
            if u.path in ("/api/fs/paste", "/api/fs/delete"):
                op = b.get("op", "delete")
                paths = b.get("from") or b.get("paths") or []
                JOB = {"op": op, "state": "running", "count": len(paths), "total": 6 * GB if op != "delete" else 12, "done": 0,
                       "current": paths[0].rsplit("/", 1)[1] if paths else "", "to": b.get("to", ""), "error": "", "paths": paths}
                return self.send(200, {"ok": True})
            if u.path == "/api/fs/extract":
                JOB = {"op": "extract", "state": "running", "count": 1, "total": 6 * GB, "done": 0, "current": b["path"].rsplit("/", 1)[1],
                       "to": b.get("to", ""), "path": b["path"], "code": "", "error": "", "paths": []}
                return self.send(200, {"ok": True})
            if u.path == "/api/pkg/scan":
                SCANNED = True
                return self.send(200, {"ok": True})
            if u.path == "/api/pkg/check":
                known = next((f for f in FOUND if f["path"] == b["path"]), None)
                if not known:
                    return self.send(409, {"ok": False, "error": "this file is not a package the PS5 can install"})
                return self.send(200, dict(known, free=PKG_FREE, margin=512 * 1024 ** 2))
            if u.path == "/api/pkg/install":
                known = next((f for f in FOUND if f["path"] == b["path"]), None)
                if not known:
                    return self.send(409, {"ok": False, "error": "this file is not a package the PS5 can install"})
                if known["size"] + 512 * 1024 ** 2 > PKG_FREE:
                    return self.send(409, {"ok": False, "error": "not enough space on the PS5: needs %.2f GB, %.2f GB free" % (known["size"] / GB, PKG_FREE / GB)})
                INSTALLS.insert(0, dict(known, id=max([i["id"] for i in INSTALLS] or [0]) + 1, state="waiting", time=int(time.time()), got=0,
                                        total=0, code=0, error=""))
                return self.send(200, {"ok": True})
            if u.path == "/api/catch":
                CATCH = {"state": "opening", "download": b["download"], "left": 0, "error": "", "host": "example.org", "files": []}
                return self.send(200, {"ok": True})
            if u.path == "/api/catch/cancel":
                CATCH = None
                return self.send(200, {"ok": True})
            if u.path == "/api/catch/pick":
                CATCH.update(state="added", files=[])
                return self.send(200, {"ok": True})
            if u.path == "/api/torbox/key":
                key = b.get("key", "")
                if key and len(key) < 8:
                    return self.send(400, {"ok": False, "error": "TorBox did not accept this key"})
                SETTINGS["torbox"] = bool(key)
                return self.send(200, {"ok": True})
            if u.path == "/api/torbox":
                if not SETTINGS["torbox"]:
                    return self.send(400, {"ok": False, "error": "a magnet link needs a TorBox key: save yours in the TorBox box"})
                link = b.get("link") or b.get("magnet", "")
                name = parse_qs(urlparse(link).query).get("dn", [""])[0] or link.rsplit("/", 1)[-1]
                TORBOX.append({"id": NEXT_ID, "name": name, "state": "adding", "progress": 0, "size": 0, "speed": 0, "error": "", "files": []})
                NEXT_ID += 1
                return self.send(200, {"ok": True})
            if u.path == "/api/torbox/pick":
                j = next((x for x in TORBOX if x["id"] == b.get("id")), None)
                for f in (j["files"] if j else []):
                    if f["id"] in b.get("files", []):
                        DOWNLOADS.append({"id": NEXT_ID, "name": f["name"], "host": "api.torbox.app", "dir": b.get("dir", "/data"),
                                          "state": "queued", "size": f["size"], "done": 0, "speed": 0, "avg": 0, "eta": -1, "conns": 4,
                                          "active": 0, "accepted": 0, "refused": 0, "ranges": True, "insecure": True, "cert_error": False, "error": ""})
                        NEXT_ID += 1
                TORBOX[:] = [x for x in TORBOX if x is not j]
                return self.send(200, {"ok": True})
            if u.path == "/api/support":
                if b.get("action") not in ("closed", "opened"):
                    return self.send(400, {"ok": False, "error": "action must be closed or opened"})
                SUPPORT = False
                return self.send(200, {"ok": True})
            if u.path == "/api/settings":
                SETTINGS["limit"] = b["limit"]
                return self.send(200, {"ok": True})
            if u.path == "/api/update":
                if any(d["state"] in ("running", "queued") for d in DOWNLOADS) or JOB:
                    return self.send(400, {"ok": False, "error": "busy"})
                UPDATE_AT = time.time()
                return self.send(200, {"ok": True})
            if u.path == "/api/favorites":
                SETTINGS["favorites"] = [f for f in SETTINGS["favorites"] if f != b["path"]] + ([b["path"]] if b.get("on") else [])
                return self.send(200, {"ok": True})
            if u.path == "/api/fs/job/cancel":
                if JOB:
                    JOB["state"] = "cancelled"
                return self.send(200, {"ok": True})
            if u.path == "/api/exit":
                return self.send(200, {"ok": True})
        self.send(404, "not found", "text/plain")


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8130
    print(f"mock PS5 Download Manager on http://127.0.0.1:{port}/")
    ThreadingHTTPServer(("127.0.0.1", port), H).serve_forever()


if __name__ == "__main__":
    main()
