#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
#
# The powervr-sgx-video package, for this machine's architecture:
#
#   video/packaging/mkdeb.sh VERSION [OUT]   -> OUT/powervr-sgx-video_VERSION_ARCH.deb
#
# On Debian 13 with build-essential, pkg-config, libva-dev, libdrm-dev, python3
# and dpkg-dev. It builds video/ with Debian's hardening flags, runs its CPU
# checks, and packages the VA-API driver and broker (/opt/cedar-msvdx), the
# launchers (/usr/bin) and the broker's systemd units. Nothing is enabled: the
# kernel host needs gma500_gfx.msvdx=1 and Intel's firmware, which no package
# carries (docs/VIDEO.md).
set -eu
V=$1
OUT=$(cd "${2:-.}" && pwd)
R=$(cd "$(dirname "$0")/../.." && pwd)
P=powervr-sgx-video
A=$(dpkg --print-architecture)
KPKG=$(awk '{ print $1; exit }' "$R/mesa/debian/BREAKS")
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
B=$W/video S=$W/root

# a copy, so the checkout's video/build stays as it was
cp -R "$R/video" "$B"
rm -rf "$B/build"
export DEB_BUILD_MAINT_OPTIONS=hardening=+all
CFLAGS=$(dpkg-buildflags --get CFLAGS) CPPFLAGS=$(dpkg-buildflags --get CPPFLAGS) LDFLAGS=$(dpkg-buildflags --get LDFLAGS)
# from the environment, so the Makefile's CPPFLAGS += still applies
export CFLAGS CPPFLAGS LDFLAGS
make -C "$B" -j"$(nproc)" check
make -C "$B" DESTDIR="$S" PREFIX=/opt/cedar-msvdx BINDIR=/usr/bin install
# as dh_strip
strip --remove-section=.comment --remove-section=.note --strip-unneeded "$S/opt/cedar-msvdx/cedar_drv_video.so"
strip --remove-section=.comment --remove-section=.note "$S/opt/cedar-msvdx/cedar-decoder-broker"
install -Dm644 "$R/video/packaging/cedar-decoder@.service" "$S/usr/lib/systemd/system/cedar-decoder@.service"
install -Dm644 "$R/video/packaging/cedar-decoder@.path" "$S/usr/lib/systemd/system/cedar-decoder@.path"
D=$S/usr/share/doc/$P
install -Dm644 "$R/video/LICENSE" "$D/copyright"
# COMMIT and SOURCE_DATE_EPOCH from CI, which runs this in a container
commit=${COMMIT:-$(git -C "$R" rev-parse --short=8 HEAD 2>/dev/null || echo unknown)}
date=$(date -R -u -d "@${SOURCE_DATE_EPOCH:-$(date +%s)}")
printf '%s (%s) trixie; urgency=medium\n\n  * Built from powervr_sgx %s.\n\n -- Joseph Telaak <joseph@telaak.dev>  %s\n' \
	"$P" "$V" "$commit" "$date" | gzip -9n > "$D/changelog.gz"
chmod 644 "$D/changelog.gz"

# the libraries the binaries link, and the libva whose init symbol the driver has
mkdir -p "$W/shlibs/debian"
printf 'Source: %s\n\nPackage: %s\nArchitecture: any\n' "$P" "$P" > "$W/shlibs/debian/control"
shlibs=$(cd "$W/shlibs" && dpkg-shlibdeps -O "$S/opt/cedar-msvdx/cedar_drv_video.so" \
	"$S/opt/cedar-msvdx/cedar-decoder-broker" | sed -n 's/^shlibs:Depends=//p')
[ -n "$shlibs" ] || { echo "mkdeb.sh: dpkg-shlibdeps found nothing" >&2; exit 1; }
va=$(dpkg-query -W -f '${source:Upstream-Version}' libva-dev)
size=$(du -sk "$S" | cut -f1)

mkdir -p "$S/DEBIAN"
cat > "$S/DEBIAN/control" <<EOF
Package: $P
Version: $V
Architecture: $A
Maintainer: Joseph Telaak <joseph@telaak.dev>
Installed-Size: $size
Section: video
Priority: optional
Homepage: https://telaak.dev/powervr_sgx/
Depends: $shlibs, libva2 (>= $va)
Recommends: $KPKG, vainfo
Suggests: mpv, ffmpeg
Description: Experimental H.264 decoding for Intel Cedarview (VA-API)
 A VA-API driver ("cedar") and a root broker for the MSVDX video decoder
 of Intel Cedarview (Atom N2600, N2800, D2500, D2550, D2700): progressive
 8-bit H.264 up to 1920x1088, one decoder at a time. cedar-mpv plays a file
 through mpv with hardware decoding and CPU copies of the frames.
 .
 It needs a kernel with gma500's MSVDX host ($KPKG), turned on
 with gma500_gfx.msvdx=1, and Intel's decoder firmware, which no package
 may carry. https://telaak.dev/powervr_sgx/docs/video/ says where it comes
 from. Nothing is enabled until then.
EOF
cat > "$S/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -e
if [ "$1" = configure ] && [ -d /run/systemd/system ]; then
	systemctl --system daemon-reload >/dev/null || true
fi
EOF
cat > "$S/DEBIAN/prerm" <<'EOF'
#!/bin/sh
set -e
if [ "$1" = remove ] && [ -d /run/systemd/system ]; then
	systemctl stop 'cedar-decoder@*.path' 'cedar-decoder@*.service' >/dev/null 2>&1 || true
fi
EOF
cat > "$S/DEBIAN/postrm" <<'EOF'
#!/bin/sh
set -e
if [ "$1" = purge ]; then
	rm -f /etc/systemd/system/multi-user.target.wants/cedar-decoder@*.path
fi
if [ -d /run/systemd/system ]; then
	systemctl --system daemon-reload >/dev/null || true
fi
EOF
chmod 755 "$S/DEBIAN/postinst" "$S/DEBIAN/prerm" "$S/DEBIAN/postrm"
F=$OUT/${P}_${V}_$A.deb
dpkg-deb --root-owner-group -Zxz --build "$S" "$F" > /dev/null
dpkg-deb -I "$F"
dpkg-deb -c "$F"
echo "$F"
