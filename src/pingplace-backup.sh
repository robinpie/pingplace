#!/bin/sh
# Save a compressed, timestamped copy of the canvas. Backups are never deleted.
#
# usage: pingplace-backup.sh CANVAS.bmp BACKUP_DIR
#
# The canvas may be drawn on during the copy. That's fine: the BMP
# headers never change, and the change counter and each pixel are just from
# slightly earlier or later than one another.
set -eu

canvas=$1 dir=$2
out=$dir/canvas-$(date -u +%Y%m%dT%H%M%SZ).bmp.zst

# Only a finished backup gets the final name.
trap 'rm -f "$dir/.partial"' EXIT
zstd -q -19 -f "$canvas" -o "$dir/.partial"
mv "$dir/.partial" "$out"
