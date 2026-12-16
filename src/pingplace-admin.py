#!/usr/bin/python3
"""The admin panel: look up who drew a pixel, ban them, erase areas.

usage: pingplace-admin.py CANVAS.bmp OWNERS BANS CONTROL LISTEN

Listens on the unix socket LISTEN. There is no authentication here: nginx does
that, and the socket's directory keeps everyone else out.

See pingplaced.c for the file formats and the CONTROL commands. The daemon does
all the work on the canvas; we only edit the ban list.
"""
import json
import os
import socket
import struct
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler
from ipaddress import IPv6Address, IPv6Network
from pathlib import Path
from socketserver import ThreadingMixIn, UnixStreamServer
from urllib.parse import parse_qs, urlsplit

SIDE = 4096
PIXELS_OFF = 4096
OWNERS_OFF = 4096
OWNER = struct.Struct("=I8s3sx")

canvas_path, owners_path, bans_path, control_path, listen_path = sys.argv[1:]
page = Path(__file__).with_name("admin.html").read_bytes()
bans_lock = threading.Lock()


class Problem(Exception):
    """Something to tell the admin about."""


def command(text):
    with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as s:
        s.bind("")  # any unused abstract address, so the daemon can reply
        s.settimeout(5)
        try:
            s.sendto(text.encode(), control_path)
            reply = s.recv(64)
        except OSError as e:
            raise Problem(f"pingplaced isn't responding: {e}") from e
    if reply != b"ok":
        raise Problem("pingplaced refused; see its log")


def read_at(path, offset, size):
    with open(path, "rb") as f:
        f.seek(offset)
        return f.read(size)


def read_bans():
    """{network: unix time of the ban, or None}, oldest first"""
    try:
        lines = Path(bans_path).read_text().splitlines()
    except FileNotFoundError:
        return {}
    bans = {}
    for line in lines:
        if fields := line.split():
            bans[IPv6Network(fields[0])] = int(fields[1]) if len(fields) > 1 else None
    return bans


def write_bans(bans):
    tmp = bans_path + ".new"
    with open(tmp, "w") as f:
        for net, when in bans.items():
            f.write(f"{net} {when}\n" if when else f"{net}\n")
        f.flush()
        os.fsync(f.fileno())
    os.rename(tmp, bans_path)
    command("bans")


def get_pixel(query):
    x, y = int(query["x"][0]), int(query["y"][0])
    if not (0 <= x < SIDE and 0 <= y < SIDE):
        raise ValueError("off the canvas")
    i = y * SIDE + x
    color = read_at(canvas_path, PIXELS_OFF + i * 3, 3)[::-1]
    when, net, drawn = OWNER.unpack(read_at(owners_path, OWNERS_OFF + i * OWNER.size, OWNER.size))
    result = {"x": x, "y": y, "color": "#" + color.hex(), "owner": None}
    if when:
        addr = int(IPv6Address(net + bytes(8)))
        result["owner"] = {
            "time": when,
            "color": "#" + drawn.hex(),
            "net64": str(IPv6Network((addr, 64))),
            "net48": str(IPv6Network((addr >> 80 << 80, 48))),
        }
    return result


def get_bans(_query):
    return [{"net": str(net), "time": when} for net, when in read_bans().items()]


def parse_net(body):
    net = IPv6Network(body["net"])
    if net.prefixlen not in (48, 64):
        raise ValueError("only /48s and /64s can be banned")
    return net


def post_ban(body):
    net = parse_net(body)
    with bans_lock:
        bans = read_bans()
        bans.setdefault(net, int(time.time()))
        write_bans(bans)


def post_unban(body):
    net = IPv6Network(body["net"])
    with bans_lock:
        bans = read_bans()
        bans.pop(net, None)
        write_bans(bans)


def post_erase(body):
    x, y, w, h = (int(body[k]) for k in "xywh")
    command(f"{'removed' if body['label'] else 'white'} {x} {y} {w} {h}")


GET = {"/admin/pixel": get_pixel, "/admin/bans": get_bans}
POST = {"/admin/ban": post_ban, "/admin/unban": post_unban, "/admin/erase": post_erase}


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

    def run(self, function, get_argument):
        if function is None:
            return self.reply(404, {"error": "not found"})
        try:
            self.reply(200, function(get_argument()))
        except Problem as e:
            self.reply(502, {"error": str(e)})
        except (KeyError, TypeError, ValueError) as e:
            self.reply(400, {"error": f"bad request: {e}"})
        except OSError as e:
            self.reply(500, {"error": str(e)})

    def do_GET(self):
        url = urlsplit(self.path)
        if url.path == "/admin":
            return self.reply(200, page, "text/html; charset=utf-8")
        self.run(GET.get(url.path), lambda: parse_qs(url.query))

    def do_POST(self):
        # Browsers attach the password to requests from other sites too, but
        # those can't send this content type without our permission.
        if self.headers.get("Content-Type") != "application/json":
            return self.reply(415, {"error": "expected application/json"})
        self.run(POST.get(self.path), lambda: json.loads(
            self.rfile.read(int(self.headers.get("Content-Length", 0)))))

    def log_message(self, *args):
        pass  # nginx logs requests


class Server(ThreadingMixIn, UnixStreamServer):
    daemon_threads = True


Path(listen_path).unlink(missing_ok=True)
server = Server(listen_path, Handler)
os.chmod(listen_path, 0o660)  # nginx gets in through the group
server.serve_forever()
