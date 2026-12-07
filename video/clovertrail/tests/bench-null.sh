#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Throughput with and without the decoder, through the whole pipeline.
#
#   tests/bench-null.sh FILE [FRAMES]
#
# Two hardware routes and the software one, three runs each:
#   hw        -hwaccel vaapi            (decode, download, convert)
#   hw-nodec  -hwaccel_output_format vaapi (decode only, no download)
#   sw        software, 4 threads
# Reports the fps and frame count ffmpeg prints, not a computed rate: a run
# that aborted early would otherwise look fast.
set -e

V=${1:?usage: $0 FILE [FRAMES]}
N=${2:-900}
D=$(cd "$(dirname "$0")/.." && pwd)

run() {
    label=$1
    shift
    out=$("$@" 2>&1) || { echo "$label FAILED"; return 1; }
    fps=$(printf '%s' "$out" | tr '\r' '\n' | grep -o 'fps= *[0-9.]*' | tail -1)
    frames=$(printf '%s' "$out" | tr '\r' '\n' | grep -o 'frame= *[0-9]*' | tail -1)
    echo "$label $frames $fps"
}

for i in 1 2 3; do
    run "hw      run $i" env LIBVA_DRIVER_NAME=pvr LIBVA_DRIVERS_PATH="$D" \
        ffmpeg -nostdin -loglevel info -hwaccel vaapi -i "$V" -frames:v "$N" -f null -
    run "hw-nodec run $i" env LIBVA_DRIVER_NAME=pvr LIBVA_DRIVERS_PATH="$D" \
        ffmpeg -nostdin -loglevel info -hwaccel vaapi -hwaccel_output_format vaapi \
        -i "$V" -frames:v "$N" -f null -
    run "sw      run $i" ffmpeg -nostdin -loglevel info -threads 4 -i "$V" -frames:v "$N" -f null -
done
