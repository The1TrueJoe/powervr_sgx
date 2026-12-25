#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
#
# The packages that go with the kernel and Mesa, for one build:
#
#   sgx-debs.sh FWDIR VERSION MESA_VERSION [BREAKS]
#
# FWDIR holds each core's sgx<core>.usse. Into the current directory:
#
#   powervr-sgx-firmware_VERSION_all.deb   every core's firmware, as
#       /lib/firmware/powervr_sgx/sgx<core>.usse with the old sgx<core>_ukernel.bin
#       name as a link for older kernels; powervr-sgx-detect and its cores.json
#   sgx545-firmware_VERSION_all.deb        transitional, for 0.3.x: depends on
#       powervr-sgx-firmware, so `apt upgrade` moves to it
#   powervr-sgx_VERSION_{amd64,i386}.deb   the metapackage: mesa-sgx, the firmware,
#       and the kernel piece: our kernel, or powervr-sgx-dkms when that is named
#       on the same apt line (docs/INSTALL.md); it suggests powervr-sgx-video
#
# BREAKS, a release's mesa/debian/BREAKS, goes on the firmware as on Mesa. The
# kernel package's name comes from that file too.
set -eu
FW=$(cd "$1" && pwd) V=$2 MV=$3 BRK=${4:-}
R=$(cd "$(dirname "$0")/../.." && pwd)
KPKG=$(awk '{ print $1; exit }' "$R/mesa/debian/BREAKS")
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT

doc() {   # PACKAGE DIR LICENSE
	mkdir -p "$2/usr/share/doc/$1"
	cp "$R/LICENSES/$3" "$2/usr/share/doc/$1/copyright"
}
build() {   # DIR
	dpkg-deb --root-owner-group -Zxz --build "$1" . > /dev/null
}

# powervr-sgx-firmware
F=$W/firmware
mkdir -p "$F/DEBIAN" "$F/lib/firmware/powervr_sgx" "$F/usr/bin" "$F/usr/share/powervr-sgx"
n=0
for u in "$FW"/sgx*.usse; do
	[ -e "$u" ] || continue
	c=$(basename "$u" .usse)
	install -m 644 "$u" "$F/lib/firmware/powervr_sgx/"
	ln -s "$c.usse" "$F/lib/firmware/powervr_sgx/${c}_ukernel.bin"
	n=$((n + 1))
done
[ "$n" -gt 0 ] || { echo "sgx-debs.sh: no sgx*.usse in $FW" >&2; exit 1; }
install -m 755 "$R/tools/detect/powervr-sgx-detect" "$F/usr/bin/"
install -m 644 "$R/docs/data/cores.json" "$F/usr/share/powervr-sgx/"
doc powervr-sgx-firmware "$F" MIT
cat > "$F/DEBIAN/control" <<EOF
Package: powervr-sgx-firmware
Version: $V
Architecture: all
Maintainer: Joseph Telaak <joseph@telaak.dev>
Section: kernel
Priority: optional
Recommends: python3
Breaks: sgx545-firmware (<< $V)${BRK:+, $BRK}
Replaces: sgx545-firmware (<< $V)
Description: Open microkernels for PowerVR SGX GPUs (powervr_sgx)
 The firmware the powervr_sgx kernel driver loads, one file per SGX core
 (powervr_sgx/sgx<core>.usse), built from source (MIT). No Intel or
 Imagination code.
 .
 Also powervr-sgx-detect, which names the SGX a machine has, its status,
 and what to install for it.
EOF
printf '#!/bin/sh\nset -e\nif command -v update-initramfs >/dev/null; then update-initramfs -u; fi\n' > "$F/DEBIAN/postinst"
cp "$F/DEBIAN/postinst" "$F/DEBIAN/postrm"
chmod 755 "$F/DEBIAN/postinst" "$F/DEBIAN/postrm"
build "$F"

# sgx545-firmware, transitional
T=$W/transitional
mkdir -p "$T/DEBIAN"
doc sgx545-firmware "$T" MIT
cat > "$T/DEBIAN/control" <<EOF
Package: sgx545-firmware
Version: $V
Architecture: all
Maintainer: Joseph Telaak <joseph@telaak.dev>
Section: oldlibs
Priority: optional
Depends: powervr-sgx-firmware (>= $V)
Description: Transitional package for powervr-sgx-firmware
 The SGX545's firmware is in powervr-sgx-firmware now, with every other
 SGX core's. This empty package can be removed.
EOF
build "$T"

# powervr-sgx, per architecture
for a in amd64 i386; do
	M=$W/meta-$a
	mkdir -p "$M/DEBIAN"
	doc powervr-sgx "$M" MIT
	cat > "$M/DEBIAN/control" <<EOF
Package: powervr-sgx
Version: $V
Architecture: $a
Maintainer: Joseph Telaak <joseph@telaak.dev>
Section: metapackages
Priority: optional
Depends: mesa-sgx (>= $MV), powervr-sgx-firmware (>= $V), $KPKG | powervr-sgx-dkms
Suggests: powervr-sgx-video
Description: Open driver stack for PowerVR SGX GPUs
 Installs what a PowerVR SGX needs: Mesa with the sgx driver (mesa-sgx),
 the GPU firmware (powervr-sgx-firmware) and the kernel driver.
 .
 The kernel driver comes with $KPKG, which Cedarview machines need
 for its gma500 change. Other machines (CE5300 boards, Clover Trail
 tablets) build it for their own kernel with DKMS: name powervr-sgx-dkms
 on the same line, "apt install powervr-sgx-dkms powervr-sgx".
 powervr-sgx-detect says which applies.
 .
 Cedarview's experimental H.264 decoding is powervr-sgx-video, which this
 package only suggests: it needs firmware no package may carry.
EOF
	build "$M"
done

for f in powervr-sgx-firmware_*_all.deb sgx545-firmware_*_all.deb powervr-sgx_*.deb; do
	dpkg-deb -I "$f" | sed -n '/Package:/,/Description:/p'
	dpkg-deb -c "$f"
done
