#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
#
# gma500 for a DKMS tree: mainline's, at one release, with the patches that
# publish the Cedarview SGX (drm/gma500/0001 to 0010; not the MSVDX host).
#
#   mkgma500.sh DIR [VERSION]     -> DIR (default VERSION: GMA500_LINUX, 7.3.3)
#
# Headers packages carry no gma500 source, so the package brings its own.
set -eu
DIR=$1
VER=${2:-${GMA500_LINUX:-7.3.3}}
HERE=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
curl -sfL "https://cdn.kernel.org/pub/linux/kernel/v${VER%%.*}.x/linux-$VER.tar.xz" |
	tar -xJ -C "$T" --strip-components=1 --wildcards \
		'*/drivers/gpu/drm/gma500' '*/MAINTAINERS' '*/Documentation/gpu/drivers.rst'
for p in "$HERE"/../gma500/000[1-9]-*.patch "$HERE"/../gma500/0010-*.patch; do
	patch -d "$T" -p1 --forward --batch -s < "$p"
done
rm -rf "$DIR"
mkdir -p "$DIR"
cp -R "$T/drivers/gpu/drm/gma500/." "$DIR/"
find "$DIR" \( -name '*.orig' -o -name '*.rej' \) -delete
[ -f "$DIR/sgx_aux.c" ]
