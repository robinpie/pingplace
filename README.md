# pingplace

A 4096×4096 canvas that anyone can draw on with ICMPv6 echo requests.
Live at <https://pingplace.dreamstation.systems/>.

Takes copies of echo requests from raw sockets and uses them to write pixels into a mmapped `bmp`. We then encode it as a `webp` really fast and cheap (a small lossy preview and the full lossless expansion) every 10 seconds, if anything changed, and nginx serves the files. A gnuplot of the pings per second over the last day is redrawn every minute.

Each source /64 is limited to 150 pings per second, each /48 to 1000 in total, and each /32 to 10000. If several ASes share a /32, each gets its own 10000 there. The AS table comes from [iptoasn.com](https://iptoasn.com/) and is updated daily.

## API

    GET /canvas.webp
    GET /delta/latest.json
    GET /delta/EPOCH/1234.webp

To get an up‐to‐date canvas with minimal data usage, you can fetch `canvas.webp` once then just the deltas. A delta is a 4096×4096 WebP, with the changed pixels present and all others completely transparent. Simply “superimpose” it on your copy.

1. Get `latest.json` and remember its `epoch` and `seq`.
2. *Then* get `canvas.webp`. It may be slightly newer than `seq`. That’s fine, the deltas still add up.
3. Every `interval` seconds, get `latest.json` again, and apply every delta after your `seq` up to the new one, in order.
4. If `epoch` changed, your `seq` is less than `oldest`, or a delta is a 404, start over from 1.

Every backup of the canvas (one per 10 minutes, zstd‐compressed BMPs) is listed at `/backups/`.

## Deploying

`./setup.sh`

The script is hacked together for my machine, caveat emptor.

The first run asks for a password for the admin panel. To change it, `sudo rm /etc/pingplace/admin.htpasswd` and deploy again.

## Moderating

Log in at `/admin` to ban prefixes and remove pixels.

To censor the backups too, log in at `/censor/` with the same password.

## Operating

    journalctl -u pingplaced -u pingplace-web -u pingplace-admin -u pingplace-censor -u pingplace-asn -u pingplace-graph  # general logs
    cat /proc/net/raw6                             # last column: dropped pings

    sudo systemctl start pingplace-asn             # update the AS table now

    # backups: per 10 min, kept forever (~2 GB/day)
    ls /var/lib/pingplace-backups/
    sudo systemctl start pingplace-backup          # take an extra one now

    # restore one
    sudo systemctl stop pingplaced
    sudo -u pingplace zstd -d -f /var/lib/pingplace-backups/canvas-TIMESTAMP.bmp.zst -o /var/lib/pingplace/canvas.bmp
    sudo systemctl start pingplaced

    # logs for moderation purposes
    ls /var/lib/pingplace-log/
    sudo /usr/local/lib/pingplace/pingplace-log.py /var/lib/pingplace-log/pixels-*.log | grep 2001:db8:

    # wipe it
    sudo systemctl stop pingplaced
    sudo rm /var/lib/pingplace/canvas.bmp
    sudo systemctl start pingplaced
