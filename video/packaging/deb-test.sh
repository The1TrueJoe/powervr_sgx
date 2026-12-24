#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
#
# powervr-sgx-video in a clean Debian 13 container (as root), for the container's
# architecture: lintian, apt install, what it put where, the driver loading and
# naming the docs without a decoder, the systemd units, then remove and purge.
#
#   video/packaging/deb-test.sh DEB
#
# There is no MSVDX here, so nothing decodes: that needs a Cedarview.
set -eu
DEB=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
P=powervr-sgx-video
O=/opt/cedar-msvdx
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y --no-install-recommends lintian systemd binutils python3 > /dev/null

# Errors and warnings fail. Allowed: /opt, as mesa-sgx's /opt/sgx; launchers
# without man pages; systemctl in maintainer scripts written without debhelper.
lintian --fail-on error,warning --info --display-level '>=warning' \
	--suppress-tags dir-or-file-in-opt,no-manual-page,maintainer-script-calls-systemctl "$DEB"

apt-get install -y --no-install-recommends "$DEB"
dpkg-query -W -f '${Status}\n' "$P" | grep -qx 'install ok installed'
for f in $O/cedar_drv_video.so $O/cedar-decoder-broker /usr/bin/cedar-vaapi /usr/bin/cedar-mpv \
	/usr/bin/cedar-mpv-wayland-gpu /usr/lib/systemd/system/cedar-decoder@.service \
	/usr/lib/systemd/system/cedar-decoder@.path /usr/share/doc/$P/copyright /usr/share/doc/$P/changelog.gz; do
	[ -e "$f" ] || { echo "deb-test: no $f"; exit 1; }
done
# never the firmware, nor anything that enables the decoder
if dpkg -L "$P" | grep -E '^/(usr/)?lib/firmware|\.bin$|^/etc/'; then exit 1; fi
for f in /usr/bin/cedar-*; do sh -n "$f"; done

# Every library found; libva's entry point for this libva.
if ldd $O/cedar_drv_video.so $O/cedar-decoder-broker | grep 'not found'; then exit 1; fi
init=$(nm -D --defined-only $O/cedar_drv_video.so | awk '$3 ~ /^__vaDriverInit_1_/ { print $3 }')
[ -n "$init" ]
# Without the broker, the driver's init fails before it touches the context,
# and says what it needs and where to read.
CEDAR_DECODER_SOCKET=/run/cedar-decoder/decoder.sock CEDAR_VA_DMABUF=1 python3 -I - "$O/cedar_drv_video.so" "$init" \
	2> va-init.txt <<'EOF'
import ctypes, sys
lib = ctypes.CDLL(sys.argv[1])
ctx = ctypes.create_string_buffer(1 << 16)
r = getattr(lib, sys.argv[2])(ctx)
sys.exit(0 if r != 0 else 1)
EOF
cat va-init.txt
grep -q 'capability query failed' va-init.txt
grep -qF 'https://telaak.dev/powervr_sgx/docs/video/' va-init.txt
rm va-init.txt

# The broker refuses to start without root's socket and a UID, as its unit gives.
rc=0; $O/cedar-decoder-broker 2> /dev/null || rc=$?
[ "$rc" = 2 ]
systemd-analyze verify --man=no cedar-decoder@1000.path cedar-decoder@1000.service

apt-get remove -y "$P"
[ ! -e $O/cedar_drv_video.so ]
apt-get purge -y "$P"
if dpkg-query -W -f '${Status}\n' "$P" 2> /dev/null | grep -q installed; then exit 1; fi
echo "deb-test: $(dpkg --print-architecture) passed"
