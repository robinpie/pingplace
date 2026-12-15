#!/usr/bin/python3
"""Serve the canvas as WebP, re-encoding only when it has changed.

/canvas.webp is full size and lossless, /preview.webp half size and lossy.

usage: pingplace-web.py CANVAS.bmp PORT      (loopback only; nginx is in front)

See pingplaced.c for the canvas layout.
"""
import io
import mmap
import struct
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from PIL import Image

SIDE = 4096
PIXELS_OFF = 4096
COUNTERS_OFF = 64

canvas_path = sys.argv[1]


def encode_full(img, out):
    # method=0 is about 4x faster, but makes drawings about 40x bigger.
    img.save(out, "WEBP", lossless=True, quality=0, method=1)


def encode_preview(img, out):
    img.reduce(2).save(out, "WEBP", quality=80, method=0)


class Rendition:
    """One encoding of the canvas, cached until the canvas changes."""

    def __init__(self, encode):
        self.encode = encode
        self.lock = threading.Lock()
        self.cached = (None, b"")  # ((created, changes), webp)

    def get(self):
        with open(canvas_path, "rb") as f, \
                mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
            def version():
                return struct.unpack_from("=QQ", m, COUNTERS_OFF)

            wanted = version()
            # Requests queue here while one encodes. Any encode that covers
            # what was on the canvas when we arrived will do, so a crowd of
            # viewers shares encodes even while the canvas keeps changing.
            with self.lock:
                if self.cached[0] is None or self.cached[0] < wanted:
                    # Read the version before the pixels: a pixel landing
                    # midway then just causes one more encode later.
                    v = version()
                    img = Image.frombytes("RGB", (SIDE, SIDE), m[PIXELS_OFF:], "raw", "BGR")
                    out = io.BytesIO()
                    self.encode(img, out)
                    self.cached = (v, out.getvalue())
                return self.cached


renditions = {
    "/canvas.webp": Rendition(encode_full),
    "/preview.webp": Rendition(encode_preview),
}


class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        rendition = renditions.get(self.path.partition("?")[0])
        if rendition is None:
            return self.send_error(404)
        try:
            (created, changes), body = rendition.get()
        except FileNotFoundError:
            return self.send_error(503, "No canvas yet")
        etag = f'"{created:x}-{changes:x}"'
        fresh = self.headers.get("If-None-Match", "").removeprefix("W/") == etag
        self.send_response(304 if fresh else 200)
        self.send_header("ETag", etag)
        self.send_header("Cache-Control", "no-cache")  # store, but revalidate
        if not fresh:
            self.send_header("Content-Type", "image/webp")
            self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if not fresh and self.command != "HEAD":
            self.wfile.write(body)

    do_HEAD = do_GET

    def log_message(self, *args):
        pass  # nginx logs requests


ThreadingHTTPServer(("127.0.0.1", int(sys.argv[2])), Handler).serve_forever()
