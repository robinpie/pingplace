# pingplace

A 4096×4096 canvas that anyone can draw on with ICMPv6 echo requests.
Live at <https://pingplace.dreamstation.systems/>.

Takes copies of echo requests from raw sockets and uses them to write pixels into a mmapped `bmp`. We then encode it as a `webp` really fast and cheap (a small lossy preview and the full lossless expansion) and serve it.

Each source /64 is limited to 150 pings per second.

## Deploying

`./setup.sh`

The script is hacked together for my machine, caveat emptor.

## Operating

    journalctl -u pingplaced -u pingplace-web      # logs
    cat /proc/net/raw6                             # last column: dropped pings

    # backups: every 10 minutes, kept for 7 days
    ls /var/lib/pingplace-backups/
    sudo systemctl start pingplace-backup          # take one now

    # restore one
    sudo systemctl stop pingplaced
    sudo -u pingplace zstd -d -f /var/lib/pingplace-backups/canvas-TIMESTAMP.bmp.zst -o /var/lib/pingplace/canvas.bmp
    sudo systemctl start pingplaced
    sudo systemctl restart pingplace-web           # or it keeps serving the newer canvas

    # wipe it
    sudo systemctl stop pingplaced
    sudo rm /var/lib/pingplace/canvas.bmp
    sudo systemctl start pingplaced
