#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
#
# The powervr-sgx-dkms package:
#
#   mkdeb.sh VERSION [OUT]     -> OUT/powervr-sgx-dkms_VERSION_all.deb (default .)
#
# mkdkms.sh's tree in /usr/src/powervr_sgx-<VERSION with ~ as .>, which DKMS
# builds for every installed kernel dkms.conf accepts, now and as kernels come.
# The maintainer scripts are the ones dh_dkms writes: dkms's common.postinst
# adds, builds and installs; prerm removes it from every kernel.
set -eu
DV=$1
OUT=$(cd "${2:-.}" && pwd)
MV=$(printf %s "$DV" | tr '~' '.')
HERE=$(cd "$(dirname "$0")" && pwd)
S=$(mktemp -d)
trap 'rm -rf "$S"' EXIT
mkdir -p "$S/DEBIAN" "$S/usr/src" "$S/usr/share/doc/powervr-sgx-dkms"
sh "$HERE/mkdkms.sh" "$MV" "$S/usr/src" > /dev/null
cp "$HERE/../../LICENSES/GPL-2.0" "$S/usr/share/doc/powervr-sgx-dkms/copyright"

cat > "$S/DEBIAN/control" <<EOF
Package: powervr-sgx-dkms
Version: $DV
Architecture: all
Maintainer: Joseph Telaak <joseph@telaak.dev>
Section: kernel
Priority: optional
Depends: dkms (>= 3.0.11)
Recommends: powervr-sgx-firmware
Description: PowerVR SGX kernel driver (powervr_sgx), built by DKMS
 The open powervr_sgx DRM driver as source. DKMS builds it for every
 installed kernel that is Linux 7.1 or newer and has the DRM helpers it
 uses (DRM_GPUVM, DRM_EXEC, DRM_SCHED, DRM_GEM_SHMEM_HELPER), and leaves
 alone a kernel that carries the driver already, as linux-image-*-sgx does.
 .
 For the CE5300, Clover Trail and device tree boards. Cedarview needs
 linux-image-*-sgx instead: Debian's gma500 doesn't hand the GPU over.
 On Debian 13, whose own kernel is 6.12, use trixie-backports' kernel.
EOF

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
dpkg-deb --root-owner-group -Zxz --build "$S" "$OUT/powervr-sgx-dkms_${DV}_all.deb" > /dev/null
echo "$OUT/powervr-sgx-dkms_${DV}_all.deb"
