#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Compare hardware and software decoding frame by frame.
#
#   tests/verify-bit-exact.sh FILE [FRAMES]
#
# FILE is any H.264 stream ffmpeg can demux; FRAMES defaults to 300.
# Requires msvdx loaded, the VA driver built in this directory, and ffmpeg.
# Writes only to a temporary directory.
set -e

V=${1:?usage: $0 FILE [FRAMES]}
N=${2:-300}
D=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT

echo "video $V, $N frames, driver $D"

ffmpeg -nostdin -y -loglevel error -i "$V" -frames:v "$N" -pix_fmt nv12 \
    -f framemd5 "$T/sw.framemd5"

LIBVA_DRIVER_NAME=pvr LIBVA_DRIVERS_PATH="$D" \
ffmpeg -nostdin -y -loglevel error -hwaccel vaapi -hwaccel_output_format vaapi \
    -i "$V" -frames:v "$N" -vf hwdownload,format=nv12 -f framemd5 "$T/hw.framemd5"

grep -v '^#' "$T/sw.framemd5" | awk '{print $NF}' > "$T/sw.h"
grep -v '^#' "$T/hw.framemd5" | awk '{print $NF}' > "$T/hw.h"

echo "frames: software $(wc -l < "$T/sw.h"), hardware $(wc -l < "$T/hw.h")"
md5sum "$T/sw.h" "$T/hw.h"

if cmp -s "$T/sw.h" "$T/hw.h"; then
    echo "IDENTICAL"
else
    echo "DIFFER: $(cmp -l "$T/sw.h" "$T/hw.h" | wc -l) frames differ"
    exit 1
fi
