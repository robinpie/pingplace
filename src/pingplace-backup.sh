#!/bin/sh
# Save a compressed, timestamped copy of the canvas and delete old ones.
#
# usage: pingplace-backup.sh CANVAS.bmp BACKUP_DIR KEEP_DAYS
#
# The canvas may be drawn on during the copy. That's fine: the BMP
# headers never change, and the change counter and each pixel are just from
# slightly earlier or later than one another.
set -eu

canvas=$1 dir=$2 days=$3
out=$dir/canvas-$(date -u +%Y%m%dT%H%M%SZ).bmp.zst

# Only a finished backup gets the final name, and only then are old ones pruned.
trap 'rm -f "$dir/.partial"' EXIT
zstd -q -f "$canvas" -o "$dir/.partial"
touch "$dir/.partial"    # zstd copies the canvas's mtime; we prune by backup time
mv "$dir/.partial" "$out"
find "$dir" -maxdepth 1 -name 'canvas-*.bmp.zst' -mmin "+$((days * 1440))" -delete
