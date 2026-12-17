#!/usr/bin/python3
"""Keep WebP copies of the canvas, and of what changed, for nginx to serve.

Every INTERVAL seconds, if the canvas has changed, writes to OUT_DIR:
  preview.webp   half size and lossy
  canvas.webp    full size and lossless
  delta/EPOCH/SEQ.webp   the pixels that changed since SEQ - 1, lossless, and
                         transparent everywhere else
  delta/latest.json      which deltas there are; see the README

Every start is a new epoch, beginning at SEQ 0, as we don't know what changed
while we weren't running.

usage: pingplace-web.py CANVAS.bmp OUT_DIR

See pingplaced.c for the canvas layout.
"""
import json
import os
import shutil
import struct
import sys
import time
from collections import deque

from PIL import Image, ImageChops

SIDE = 4096
PIXELS_OFF = 4096
FILE_SIZE = PIXELS_OFF + SIDE * SIDE * 3
COUNTERS_OFF = 64
INTERVAL = 10
DELTAS_MAX = 360  # an hour's worth, if the canvas never stops changing
DELTAS_MAX_BYTES = 64 << 20  # they live in RAM

canvas_path, out_dir = sys.argv[1:]


def encode_full(img, out):
    # method=0 is about 4x faster, but makes drawings about 40x bigger.
    img.save(out, "WEBP", lossless=True, quality=0, method=1)


def encode_preview(img, out):
    img.reduce(2).save(out, "WEBP", quality=80, method=0)


def encode_delta(changes, out):
    changes.save(out, "WEBP", lossless=True, quality=0, method=1)


def encode_json(value, out):
    out.write(json.dumps(value).encode())


def find_changes(old, new):
    """Return new with the unchanged pixels transparent, or None if all are."""
    r, g, b = ImageChops.difference(old, new).split()
    most = ImageChops.lighter(ImageChops.lighter(r, g), b)
    if not most.getbbox():
        return None
    changes = new.copy()
    changes.putalpha(most.point([0] + [255] * 255))
    return changes


def read_canvas(done):
    """Return (version, image), or None if there is nothing new to encode."""
    try:
        with open(canvas_path, "rb") as f:
            # Read the version before the pixels: a pixel landing midway then
            # just causes one more encode later.
            header = f.read(PIXELS_OFF)
            if os.fstat(f.fileno()).st_size != FILE_SIZE:
                return None  # still being created or restored
            version = struct.unpack_from("=QQ", header, COUNTERS_OFF)
            if version == done:
                return None
            pixels = f.read()
    except FileNotFoundError:
        return None
    if len(pixels) != FILE_SIZE - PIXELS_OFF:
        return None
    return version, Image.frombytes("RGB", (SIDE, SIDE), pixels, "raw", "BGR")


def publish(name, encode, value):
    """Write a file and return its size."""
    path = os.path.join(out_dir, name)
    with open(path + ".tmp", "wb") as out:
        encode(value, out)
        size = out.tell()
    os.replace(path + ".tmp", path)  # so nobody is served half a file
    return size


class Deltas:
    def __init__(self):
        # Also how moderators get rid of old deltas: by restarting us.
        shutil.rmtree(os.path.join(out_dir, "delta"), ignore_errors=True)
        self.epoch = str(time.time_ns())
        os.makedirs(os.path.join(out_dir, "delta", self.epoch))
        self.seq = 0
        self.sizes = deque()  # of the deltas we still have, oldest first

    def path(self, seq):
        return f"delta/{self.epoch}/{seq}.webp"

    def add(self, changes):
        size = publish(self.path(self.seq + 1), encode_delta, changes)
        self.seq += 1
        self.sizes.append(size)

    def announce(self):
        """Update latest.json, then delete what it no longer mentions."""
        first = self.seq - len(self.sizes) + 1
        expired = []
        while len(self.sizes) > DELTAS_MAX or sum(self.sizes) > DELTAS_MAX_BYTES:
            self.sizes.popleft()
            expired.append(first)
            first += 1
        publish("delta/latest.json", encode_json, {
            "epoch": self.epoch,
            "seq": self.seq,
            "oldest": first - 1,  # the oldest state that can be caught up from
            "interval": INTERVAL,
        })
        for seq in expired:
            os.remove(os.path.join(out_dir, self.path(seq)))


deltas = Deltas()
done = old = None
while True:
    started = time.monotonic()
    if new := read_canvas(done):
        version, img = new
        changes = find_changes(old, img) if old else None
        if changes or not old:
            publish("preview.webp", encode_preview, img)  # first, as it's quick
            # Before latest.json: clients read that first, so the canvas they
            # get is never older than the seq they start from.
            publish("canvas.webp", encode_full, img)
            if changes:
                deltas.add(changes)
            deltas.announce()
        done, old = version, img
    time.sleep(max(0, started + INTERVAL - time.monotonic()))
