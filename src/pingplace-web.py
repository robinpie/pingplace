#!/usr/bin/python3
"""Keep WebP copies of the canvas up to date, for nginx to serve.

Every INTERVAL seconds, if the canvas has changed, writes to OUT_DIR:
  preview.webp   half size and lossy
  canvas.webp    full size and lossless

usage: pingplace-web.py CANVAS.bmp OUT_DIR

See pingplaced.c for the canvas layout.
"""
import os
import struct
import sys
import time

from PIL import Image

SIDE = 4096
PIXELS_OFF = 4096
FILE_SIZE = PIXELS_OFF + SIDE * SIDE * 3
COUNTERS_OFF = 64
INTERVAL = 10

canvas_path, out_dir = sys.argv[1:]


def encode_full(img, out):
    # method=0 is about 4x faster, but makes drawings about 40x bigger.
    img.save(out, "WEBP", lossless=True, quality=0, method=1)


def encode_preview(img, out):
    img.reduce(2).save(out, "WEBP", quality=80, method=0)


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


def publish(name, encode, img):
    path = os.path.join(out_dir, name)
    with open(path + ".tmp", "wb") as out:
        encode(img, out)
    os.replace(path + ".tmp", path)  # so nobody is served half a file


done = None
while True:
    started = time.monotonic()
    if new := read_canvas(done):
        version, img = new
        publish("preview.webp", encode_preview, img)  # first, as it's quick
        publish("canvas.webp", encode_full, img)
        done = version
    time.sleep(max(0, started + INTERVAL - time.monotonic()))
