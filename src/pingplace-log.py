#!/usr/bin/python3
"""Print pixel logs as text: UTC time, source /64, x, y, colour.

usage: pingplace-log.py LOG...

See struct record in pingplaced.c for the format.
"""
import signal
import struct
import sys
from datetime import datetime, timezone
from ipaddress import IPv6Address

RECORD = struct.Struct("=I8s3s3s")

signal.signal(signal.SIGPIPE, signal.SIG_DFL)  # for piping into head

for path in sys.argv[1:]:
    with open(path, "rb") as f:
        # A chunk is whole records, except perhaps at the end of the file,
        # where the daemon may have been cut off mid-write.
        while chunk := f.read(RECORD.size * 65536):
            chunk = chunk[:len(chunk) // RECORD.size * RECORD.size]
            for time, net, xy, rgb in RECORD.iter_unpack(chunk):
                when = datetime.fromtimestamp(time, timezone.utc)
                xy = int.from_bytes(xy, "big")
                print(f"{when:%Y-%m-%dT%H:%M:%SZ} {IPv6Address(net + bytes(8))}/64 "
                      f"{xy >> 12} {xy & 0xfff} #{rgb.hex()}")
