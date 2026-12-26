#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
#
# DKMS POST_INSTALL of the Cedarview unit: keep gma500_gfx and powervr_sgx
# only if they match the kernel they were installed for: the vermagic names
# that kernel, and every symbol resolves. If not, remove both, so the stock
# gma500 (whose display always works) loads instead.
#
#   guard.sh KERNEL
kver=$1
dir=/lib/modules/$kver/updates/dkms
bad=

# The vermagic's first word is the kernel release the module was built for.
for m in "$dir"/gma500_gfx.ko* "$dir"/powervr_sgx.ko*; do
	[ -f "$m" ] || continue
	vm=$(/sbin/modinfo -F vermagic "$m" 2>/dev/null | cut -d' ' -f1)
	[ "$vm" = "$kver" ] || bad="$m vermagic '$vm' is not $kver"
done

# Symbols: the kernel's System.map, else the running kernel's /proc/kallsyms
# (same format; only if it is the target). Without either there is nothing to
# check against.
map=/boot/System.map-$kver
tmp=
if [ ! -f "$map" ] && [ "$(uname -r)" = "$kver" ] && [ -r /proc/kallsyms ]; then
	tmp=$(mktemp) && cp /proc/kallsyms "$tmp" && map=$tmp
fi
if [ -z "$bad" ] && [ -f "$map" ]; then
	if /sbin/depmod -e -F "$map" -n "$kver" 2>&1 | grep -E 'updates/dkms/(gma500_gfx|powervr_sgx)' | grep -q 'unknown symbol'; then
		bad="unresolved symbols against $kver"
	fi
elif [ -z "$bad" ]; then
	echo "powervr_sgx: no System.map or running kernel to check $kver against; symbols not checked" >&2
fi
[ -n "$tmp" ] && rm -f "$tmp"

if [ -n "$bad" ]; then
	echo "powervr_sgx: $bad; leaving the stock gma500 in place" >&2
	rm -f "$dir"/gma500_gfx.ko* "$dir"/powervr_sgx.ko*
	/sbin/depmod -a "$kver"
fi
exit 0
