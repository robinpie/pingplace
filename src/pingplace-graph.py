#!/usr/bin/python3
"""Plot the number of pings per second over the last day, for nginx to serve.

Every INTERVAL seconds, notes pingplaced's ping counter in HISTORY, as
"UNIXTIME COUNT" lines, and has gnuplot draw OUT.png from it.

usage: pingplace-graph.py CANVAS.bmp HISTORY OUT.png

See pingplaced.c for the canvas layout.
"""
import os
import struct
import subprocess
import sys
import time

PINGS_OFF = 80
INTERVAL = 60
KEEP = 24 * 60 * 60

PLOT = """
set terminal png size 800,300 medium
set colorsequence classic
set title "Pings per second"
set xlabel "Time (UTC)"
set xdata time
set timefmt "%s"
set format x "%H:%M"
set yrange [0:*]
set grid
plot "-" using 1:2 notitle with lines
"""

canvas_path, history_path, out_path = sys.argv[1:]


def read_count():
    """Return the counter, or None if the canvas is being created or restored."""
    try:
        with open(canvas_path, "rb") as f:
            f.seek(PINGS_OFF)
            return struct.unpack("=Q", f.read(8))[0]
    except (FileNotFoundError, struct.error):
        return None


def load_history():
    try:
        with open(history_path) as f:
            return [tuple(map(int, line.split())) for line in f]
    except FileNotFoundError:
        return []


def write(path, data):
    with open(path + ".tmp", "wb") as out:
        out.write(data)
    os.replace(path + ".tmp", path)  # so nobody sees half a file


def rates(history):
    """Yield lines for gnuplot: the average rate between each two samples."""
    for (t0, n0), (t1, n1) in zip(history, history[1:]):
        # The counter goes back if the canvas is wiped or an old one restored.
        # An empty line is a gap in the plot.
        yield f"{t1} {(n1 - n0) / (t1 - t0)}\n" if n1 >= n0 else "\n"


def plot(history):
    script = PLOT + "".join(rates(history)) + "e\n"
    result = subprocess.run(["gnuplot"], input=script.encode(), stdout=subprocess.PIPE)
    if result.returncode == 0 and result.stdout:
        write(out_path, result.stdout)
    else:
        print("gnuplot failed, keeping the old graph", file=sys.stderr, flush=True)


history = load_history()
while True:
    started = time.monotonic()
    now, count = int(time.time()), read_count()
    if count is not None:
        history = [(t, n) for t, n in history if now - KEEP <= t < now]
        history.append((now, count))
        write(history_path, "".join(f"{t} {n}\n" for t, n in history).encode())
        if any(n1 >= n0 for (_, n0), (_, n1) in zip(history, history[1:])):
            plot(history)
    time.sleep(max(0, started + INTERVAL - time.monotonic()))
