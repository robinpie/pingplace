#!/usr/bin/python3
"""Download which AS announces which addresses, for pingplaced's rate limits.

usage: pingplace-asn.py ASNS CONTROL

Writes ASNS as "FIRST LAST ASN" lines, sorted, without the unrouted ranges, and
has the daemon read it. If anything looks wrong, the old file is kept.
"""
import gzip
import os
import socket
import sys
from urllib.request import Request, urlopen

URL = "https://iptoasn.com/data/ip2asn-v6.tsv.gz"
MIN_RANGES = 50000  # there were 120000 in 2026; far fewer means a broken file

asns_path, control_path = sys.argv[1:]

request = Request(URL, headers={"User-Agent": "pingplace"})
with urlopen(request, timeout=60) as response:
    table = gzip.decompress(response.read()).decode()

lines = []
for line in table.splitlines():
    first, last, asn, _ = line.split("\t", 3)
    if int(asn):
        lines.append(f"{first} {last} {asn}\n")
if len(lines) < MIN_RANGES:
    sys.exit(f"only {len(lines)} ranges in {URL}, keeping the old ones")

with open(asns_path + ".new", "w") as f:
    f.writelines(lines)
    f.flush()
    os.fsync(f.fileno())
os.rename(asns_path + ".new", asns_path)

with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as s:
    s.bind("")  # any unused abstract address, so the daemon can reply
    s.settimeout(5)
    s.sendto(b"asns", control_path)
    if s.recv(64) != b"ok":
        sys.exit("pingplaced refused; see its log")
print(f"{len(lines)} ranges")
