#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
#
# Compile a corpus file with the stock compiler under qemu-arm. X="-x OFF:MASK"
# passes an experiment option through (usse2c.c).
#
#   [X="-u 0:48 ..."] run.sh SYSROOT CORPUS.glsl OUTDIR
set -eu
[ $# -eq 3 ] || { echo "usage: $0 SYSROOT CORPUS.glsl OUTDIR" >&2; exit 2; }
root=$(cd "$1" && pwd)
mkdir -p "$3"
exec qemu-arm -L "$root" -E LD_LIBRARY_PATH=/system/lib "$root/usse2c" ${X:-} "$2" "$3"
