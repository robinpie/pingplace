#!/usr/bin/python3
"""Browse the canvas backups and paint over parts of them, in a web browser.

usage: censor.py BACKUP_DIR LISTEN

Listens on the unix socket LISTEN. There is no authentication here: nginx does
that, and the socket's directory keeps everyone else out.

Censored backups replace the originals for good. Each one is written under a
hidden temporary name, checked, and renamed, so it is safe to interrupt. This
doesn't touch the live canvas: erase things there first, in the admin panel, or
the next backup will have them again.

Needs the Debian packages python3, python3-pil and zstd.
"""
import io
import json
import os
import re
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from functools import lru_cache
from http.server import BaseHTTPRequestHandler
from pathlib import Path
from socketserver import ThreadingMixIn, UnixStreamServer
from urllib.parse import parse_qs, urlsplit

from PIL import Image

# See pingplaced.c for the canvas layout.
SIDE = 4096
PIXELS_OFF = 4096
FILE_SIZE = PIXELS_OFF + SIDE * SIDE * 3

NAME = re.compile(r"canvas-\d{8}T\d{6}Z\.bmp\.zst", re.ASCII)  # sorts by time
TMP_PREFIX = ".censor-"  # nginx doesn't serve or list dotfiles
WORKERS = max(1, (os.cpu_count() or 1) // 2)  # each takes about 200 MB
SEARCH_SECONDS = 2

backup_dir, listen_path = map(Path, sys.argv[1:])
page = Path(__file__).with_name("index.html").read_bytes()


# --- backups ---

def list_backups():
    return sorted(n for n in os.listdir(backup_dir) if NAME.fullmatch(n))


def backup_path(name):
    if not NAME.fullmatch(name):
        raise ValueError("not the name of a backup")
    return backup_dir / name


def run_zstd(*arguments, data=None):
    result = subprocess.run(["nice", "-n", "19", "zstd", "-q", *arguments],
                            input=data, capture_output=True)
    if result.returncode:
        raise OSError(result.stderr.decode(errors="replace").strip()
                      or f"zstd failed ({result.returncode})")
    return result.stdout


def read_backup(path):
    data = run_zstd("-dc", str(path))
    if (len(data) != FILE_SIZE or data[:2] != b"BM"
            or int.from_bytes(data[10:14], "little") != PIXELS_OFF):
        raise OSError(f"{path.name} is not a canvas")
    return data


@lru_cache(maxsize=8)  # 64 MB each
def load_image(name, _mtime):
    data = read_backup(backup_path(name))
    return Image.frombytes("RGB", (SIDE, SIDE), memoryview(data)[PIXELS_OFF:], "raw", "BGR")


def parse_rect(source):
    x, y, w, h = (int(source[k]) for k in "xywh")
    if not (0 <= x < x + w <= SIDE and 0 <= y < y + h <= SIDE):
        raise ValueError("off the canvas")
    return x, y, w, h


def rows(rect):
    """The slice of the file that each row of a rectangle is in."""
    x, y, w, h = rect
    for row in range(y, y + h):
        start = PIXELS_OFF + (row * SIDE + x) * 3
        yield slice(start, start + w * 3)


def read_rect(name, rect):
    data = read_backup(backup_path(name))
    return b"".join(data[s] for s in rows(rect))


def censor(name, blocks, bgr):
    """Paint over blocks in one backup. Return whether that changed anything."""
    path = backup_path(name)
    data = bytearray(read_backup(path))
    changed = False
    for rect in blocks:
        paint = bgr * rect[2]
        for s in rows(rect):
            if data[s] != paint:
                data[s] = paint
                changed = True
    if not changed:
        return False
    tmp = backup_dir / (TMP_PREFIX + name)
    try:
        # As pingplace-backup.sh does it, but on one core, as we run several.
        run_zstd("-19", "--single-thread", f"--stream-size={FILE_SIZE}",
                 "-f", "-o", str(tmp), data=data)
        if read_backup(tmp) != data:
            raise OSError("the compressed copy came out wrong")
        with open(tmp, "rb") as f:
            os.fchmod(f.fileno(), path.stat().st_mode & 0o777)
            os.fsync(f.fileno())
        os.replace(tmp, path)
    finally:
        tmp.unlink(missing_ok=True)
    return True


class Job:
    """Censors many backups in the background."""

    def __init__(self, work, bgr):
        self.work = work  # [(name, rects)]
        self.bgr = bgr
        self.lock = threading.Lock()
        self.cancelled = threading.Event()
        self.changed = self.unchanged = 0
        self.failed = []
        self.running = True

    def start(self):
        threading.Thread(target=self.run).start()

    def run(self):
        try:
            with ThreadPoolExecutor(WORKERS) as pool:
                for item in self.work:
                    pool.submit(self.one, *item)
        finally:
            self.running = False

    def one(self, name, rects):
        if self.cancelled.is_set():
            return
        try:
            changed = censor(name, rects, self.bgr)
        except Exception as e:
            with self.lock:
                self.failed.append(f"{name}: {e}")
            return
        with self.lock:
            if changed:
                self.changed += 1
            else:
                self.unchanged += 1

    def status(self):
        with self.lock:
            return {"running": self.running, "total": len(self.work),
                    "changed": self.changed, "unchanged": self.unchanged,
                    "failed": list(self.failed), "cancelled": self.cancelled.is_set()}


job = None
job_lock = threading.Lock()


# --- requests ---

def get_backups(_query):
    return {"backups": list_backups(), "job": job.status() if job else None}


def get_view(query):
    """Part of a backup, scaled down to at most `width` pixels across."""
    x, y, w, h = parse_rect(query)
    name = query["name"]
    img = load_image(name, backup_path(name).stat().st_mtime_ns)
    width = min(w, max(1, int(query["width"])))
    out = io.BytesIO()
    box = (x, y, x + w, y + h)
    if width == w:
        img.crop(box).save(out, "WEBP", lossless=True, quality=0, method=1)
    else:
        img.resize((width, max(1, round(h * width / w))), Image.Resampling.BOX, box) \
            .save(out, "WEBP", quality=80, method=0)
    return out.getvalue()


def get_change(query):
    """Find the closest backup where a rectangle differs from how it is in `base`.

    Looks from `start` on, backwards or forwards. Gives up after a while,
    and then returns where to resume from.
    """
    rect = parse_rect(query)
    start, backwards = query["start"], query["backwards"] == "1"
    names = list_backups()
    if backwards:
        names = [n for n in reversed(names) if n < start]
    else:
        names = [n for n in names if n > start]
    base = read_rect(query["base"], rect)
    deadline = time.monotonic() + SEARCH_SECONDS
    with ThreadPoolExecutor(WORKERS) as pool:
        for i in range(0, len(names), WORKERS):
            batch = names[i:i + WORKERS]
            for name, same in zip(batch, pool.map(lambda n: read_rect(n, rect) == base, batch)):
                if not same:
                    return {"found": name}
            if time.monotonic() > deadline:
                return {"resume": batch[-1]}
    return {}


def post_censor(body):
    global job
    if not re.fullmatch(r"#[0-9a-f]{6}", body["color"]):
        raise ValueError("not a colour")
    bgr = bytes.fromhex(body["color"][1:])[::-1]
    blocks = []
    for block in body["blocks"]:
        first, last = block["from"], block["to"]
        backup_path(first), backup_path(last)  # just to check them
        if first > last:
            raise ValueError("a block ends before it starts")
        blocks.append((first, last, parse_rect(block)))
    work = []
    for name in list_backups():
        if rects := [rect for first, last, rect in blocks if first <= name <= last]:
            work.append((name, rects))
    with job_lock:
        if job and job.running:
            raise ValueError("still busy with the last ones")
        job = Job(work, bgr)
        job.start()
    return job.status()


def post_cancel(_body):
    if job:
        job.cancelled.set()


GET = {"backups": get_backups, "view": get_view, "change": get_change}
POST = {"censor": post_censor, "cancel": post_cancel}


class Handler(BaseHTTPRequestHandler):
    def reply(self, status, body, content_type="application/json"):
        if not isinstance(body, bytes):
            body = json.dumps(body).encode()
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Frame-Options", "DENY")
        self.end_headers()
        self.wfile.write(body)

    def run(self, functions, get_argument):
        url = urlsplit(self.path)
        name = url.path.removeprefix("/censor/")
        if name == "" and functions is GET:
            return self.reply(200, page, "text/html; charset=utf-8")
        if name not in functions:
            return self.reply(404, {"error": "not found"})
        try:
            result = functions[name](get_argument(url))
        except (KeyError, TypeError, ValueError) as e:
            return self.reply(400, {"error": f"bad request: {e}"})
        except OSError as e:
            return self.reply(500, {"error": str(e)})
        self.reply(200, result, "image/webp" if isinstance(result, bytes) else "application/json")

    def do_GET(self):
        self.run(GET, lambda url: {k: v[0] for k, v in parse_qs(url.query).items()})

    def do_POST(self):
        # Browsers attach the password to requests from other sites too, but
        # those can't send this content type without our permission.
        if self.headers.get("Content-Type") != "application/json":
            return self.reply(415, {"error": "expected application/json"})
        self.run(POST, lambda _url: json.loads(
            self.rfile.read(int(self.headers.get("Content-Length", 0)))))

    def log_message(self, *args):
        pass  # nginx logs requests


class Server(ThreadingMixIn, UnixStreamServer):
    daemon_threads = True


for leftover in backup_dir.glob(TMP_PREFIX + "*"):  # from being killed
    leftover.unlink()
listen_path.unlink(missing_ok=True)
server = Server(str(listen_path), Handler)
os.chmod(listen_path, 0o660)  # nginx gets in through the group
server.serve_forever()
