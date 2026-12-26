#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
#
# The powervr-sgx-dkms package:
#
#   mkdeb.sh [--cedarview] VERSION [OUT]     -> OUT/powervr-sgx-dkms_VERSION_all.deb (default .)
#
# --cedarview makes powervr-sgx-cedarview-dkms instead: the same unit with our
# gma500 beside the driver (mkdkms.sh --cedarview), for the Cedarview machines
# whose distribution kernel's gma500 doesn't hand the GPU over. It replaces
# powervr-sgx-dkms; both are the DKMS package powervr_sgx.
#
# mkdkms.sh's tree in /usr/src/powervr_sgx-<VERSION with ~ as .>, which DKMS
# builds for every installed kernel dkms.conf accepts, now and as kernels come.
# The maintainer scripts are the ones dh_dkms writes: dkms's common.postinst
# adds, builds and installs; prerm removes it from every kernel.
set -eu
PKG=powervr-sgx-dkms
CDV=
if [ "${1:-}" = --cedarview ]; then
	PKG=powervr-sgx-cedarview-dkms
	CDV=--cedarview
	shift
fi
DV=$1
OUT=$(cd "${2:-.}" && pwd)
MV=$(printf %s "$DV" | tr '~' '.')
HERE=$(cd "$(dirname "$0")" && pwd)
S=$(mktemp -d)
trap 'rm -rf "$S"' EXIT
mkdir -p "$S/DEBIAN" "$S/usr/src" "$S/usr/share/doc/$PKG"
sh "$HERE/mkdkms.sh" $CDV "$MV" "$S/usr/src" > /dev/null
cp "$HERE/../../LICENSES/GPL-2.0" "$S/usr/share/doc/$PKG/copyright"

if [ -n "$CDV" ]; then
	REL="Conflicts: powervr-sgx-dkms
Replaces: powervr-sgx-dkms
Provides: powervr-sgx-dkms"
	DESC="PowerVR SGX kernel driver (powervr_sgx) and gma500 for Cedarview, built by DKMS
 The open powervr_sgx DRM driver and the gma500 display driver with the
 patches that hand it the Cedarview GPU (GMA3600/3650, Atom D2000/N2000),
 as source. DKMS builds both together for every installed kernel that is
 Linux 6.8 or newer, and installs them only if both build: otherwise the
 distribution's own gma500 keeps the display, without the GPU. Leaves alone
 a kernel that carries the driver already, as linux-image-*-sgx does."
else
	REL=""
	DESC="PowerVR SGX kernel driver (powervr_sgx), built by DKMS
 The open powervr_sgx DRM driver as source. DKMS builds it for every
 installed kernel that is Linux 6.8 or newer and has the DRM helpers it
 uses (DRM_GPUVM, DRM_EXEC, DRM_SCHED, DRM_GEM_SHMEM_HELPER), and leaves
 alone a kernel that carries the driver already, as linux-image-*-sgx does.
 .
 For the CE5300, Clover Trail and device tree boards. Cedarview needs
 powervr-sgx-cedarview-dkms instead: Debian's gma500 doesn't hand the GPU over."
fi
{
	printf '%s\n' "Package: $PKG" "Version: $DV" "Architecture: all" \
		"Maintainer: Joseph Telaak <joseph@telaak.dev>" "Section: kernel" "Priority: optional" \
		"Depends: dkms (>= 3.0.11)" "Recommends: powervr-sgx-firmware"
	[ -z "$REL" ] || printf '%s\n' "$REL"
	printf 'Description: %s\n' "$DESC"
} > "$S/DEBIAN/control"

cat > "$S/DEBIAN/postinst" <<EOF
#!/bin/sh
set -e
if [ "\$1" = configure ]; then
	/usr/lib/dkms/common.postinst powervr_sgx "$MV" "" "" "\$2"
fi
EOF
cat > "$S/DEBIAN/prerm" <<EOF
#!/bin/sh
set -e
case "\$1" in
remove|upgrade|deconfigure)
	if [ -n "\$(dkms status powervr_sgx/$MV 2>/dev/null)" ]; then
		dkms remove powervr_sgx/"$MV" --all
	fi
	;;
esac
EOF
chmod 755 "$S/DEBIAN/postinst" "$S/DEBIAN/prerm"
dpkg-deb --root-owner-group -Zxz --build "$S" "$OUT/${PKG}_${DV}_all.deb" > /dev/null
echo "$OUT/${PKG}_${DV}_all.deb"
