#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
#
# DKMS POST_INSTALL of the Cedarview unit: keep gma500_gfx and powervr_sgx
# only if they resolve against the kernel they were installed for. If not,
# remove both, so the stock gma500 (whose display always works) loads instead.
#
#   guard.sh KERNEL
kver=$1
map=/boot/System.map-$kver
[ -f "$map" ] || exit 0
if /sbin/depmod -e -F "$map" -n "$kver" 2>&1 | grep -E 'updates/dkms/(gma500_gfx|powervr_sgx)' | grep -q 'unknown symbol'; then
	echo "powervr_sgx: the modules don't resolve against $kver; leaving the stock gma500 in place" >&2
	rm -f /lib/modules/"$kver"/updates/dkms/gma500_gfx.ko* /lib/modules/"$kver"/updates/dkms/powervr_sgx.ko*
	/sbin/depmod -a "$kver"
fi
exit 0
