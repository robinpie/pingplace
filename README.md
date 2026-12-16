# pingplace

A 4096×4096 canvas that anyone can draw on with ICMPv6 echo requests.
Live at <https://pingplace.dreamstation.systems/>.

Takes copies of echo requests from raw sockets and uses them to write pixels into a mmapped `bmp`. We then encode it as a `webp` really fast and cheap (a small lossy preview and the full lossless expansion) and serve it.

Each source /64 is limited to 150 pings per second.

## Deploying

`./setup.sh`

The script is hacked together for my machine, caveat emptor.

The first run asks for a password for the admin panel. To change it, `sudo rm /etc/pingplace/admin.htpasswd` and deploy again.

## Moderating

Log in at `/admin` as `admin`. Click a pixel to see which /64 drew it and when, and to ban that /64 or its /48. Switch to the rectangle tool to white out an area or fill it with "ADMIN REMOVED".

Banned networks' pings are still answered, they just don't draw. What they already drew stays. The bans are in `/var/lib/pingplace/bans.txt`.

Erasing can't be undone except by restoring a backup. It isn't in the pixel logs, but it is in pingplaced's journal.

## Operating

    journalctl -u pingplaced -u pingplace-web -u pingplace-admin  # general logs
    cat /proc/net/raw6                             # last column: dropped pings

    # backups: per 10 min, cap 7 days
    ls /var/lib/pingplace-backups/
    sudo systemctl start pingplace-backup          # take an extra one now

    # restore one
    sudo systemctl stop pingplaced
    sudo -u pingplace zstd -d -f /var/lib/pingplace-backups/canvas-TIMESTAMP.bmp.zst -o /var/lib/pingplace/canvas.bmp
    sudo systemctl start pingplaced
    sudo systemctl restart pingplace-web

    # logs for moderation purposes
    ls /var/lib/pingplace-log/
    sudo /usr/local/lib/pingplace/pingplace-log.py /var/lib/pingplace-log/pixels-*.log | grep 2001:db8:

    # wipe it
    sudo systemctl stop pingplaced
    sudo rm /var/lib/pingplace/canvas.bmp
    sudo systemctl start pingplaced
