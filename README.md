# pingplace

A 4096×4096 canvas that anyone can draw on with ICMPv6 echo requests.
Live at <https://pingplace.dreamstation.systems/>, on `mindcrash`.

## Addresses

`2620:c5:d000:a003::/64` is routed to this machine, and pingplace uses the `e` /68 in it:

    2620:c5:d000:a003:eXXX:YYYR:RGGB:B...

| Nibbles of the host part | Meaning                         |
|--------------------------|---------------------------------|
| 1                        | always `e`                      |
| 2-4                      | X, from the left                |
| 5-7                      | Y, from the top                 |
| 8-9, 10-11, 12-13        | red, green, blue                |
| 14-16                    | reserved, currently ignored     |

The website is on `2620:c5:d000:a003::1` and `23.167.20.230`.

## How it works

- `src/pingplaced.c` gets a copy of every echo request from a raw socket and
  writes the pixel into `/var/lib/pingplace/canvas.bmp`, which it has mmapped.
  Its unit adds a `local` route for the /68, so the kernel accepts those
  addresses and sends the replies itself.
- The canvas is a normal 24-bit BMP. The gap between its headers and pixels
  holds a creation time and a count of pixel changes.
- `src/pingplace-web.py` serves `/canvas.webp` on loopback port 8064. It
  re-encodes on request, only if the change count has moved, and simultaneous
  requests share encodes. The count also makes the ETag.
- nginx terminates TLS, serves `www/` and proxies `/canvas.webp`.

## Deploying

    ./setup.sh

This installs the Debian packages, builds, installs everything, gets the
certificate if there isn't one, and restarts the services. Re-run it after any
change here; don't edit the installed copies. It keeps the existing canvas.

It expects the network to exist already: the /64 routed here, `::1` on `dummy0`
(`/etc/network/interfaces.d/a003-dummy0`), and DNS. It also removes nginx's
default site. certbot's timer renews the certificate and reloads nginx.

The canvas and the certificate are the only state outside this directory.

## Operating

    journalctl -u pingplaced -u pingplace-web      # logs
    cat /proc/net/raw6                             # last column: dropped pings

    # back up the canvas
    cp /var/lib/pingplace/canvas.bmp somewhere/

    # wipe it
    sudo systemctl stop pingplaced
    sudo rm /var/lib/pingplace/canvas.bmp
    sudo systemctl start pingplaced

## Worth knowing

- There is no rate limit.
- The whole /68 is local, so anything listening on `[::]` (sshd, tor) also
  answers on every address in it. nginx listens on its two addresses only.
