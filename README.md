# pingplace

A 4096×4096 canvas that anyone can draw on with ICMPv6 echo requests.
Live at <https://pingplace.dreamstation.systems/>.

Takes copies of echo requests from raw sockets and uses them to write pixels into a mmapped `bmp`. We then encode it as a `webp` really fast and cheap (a small lossy preview and the full lossless expansion) and serve it.

Each source /64 is limited to 150 pings per second (`RATE` in `src/pingplaced.c`). Pings over that still get a reply, but don't draw.

## Deploying

`./setup.sh`

The script is hacked together for my machine, caveat emptor.

## Operating

    journalctl -u pingplaced -u pingplace-web      # logs
    cat /proc/net/raw6                             # last column: dropped pings

    # back up the canvas
    cp /var/lib/pingplace/canvas.bmp somewhere/

    # wipe it
    sudo systemctl stop pingplaced
    sudo rm /var/lib/pingplace/canvas.bmp
    sudo systemctl start pingplaced
