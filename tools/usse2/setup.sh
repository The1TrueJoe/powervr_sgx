#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
#
# Build the sysroot usse2c runs in: an Android 4.x /system/bin/linker and the
# bionic libraries the compiler needs, from a ROM zip, plus the SGX544 user
# space libraries from a directory. Everything lands in SYSROOT, outside the
# repository; nothing here is committed.
#
#   setup.sh ROM.zip VENDOR_LIB_DIR SYSROOT
set -eu
[ $# -eq 3 ] || { echo "usage: $0 ROM.zip VENDOR_LIB_DIR SYSROOT" >&2; exit 2; }
rom=$1 vendor=$2 root=$3
mkdir -p "$root"
unzip -o -q "$rom" -d "$root" system/bin/linker \
	system/lib/libc.so system/lib/libdl.so system/lib/libm.so \
	'system/lib/libstdc++.so' system/lib/liblog.so system/lib/libcutils.so \
	system/lib/libhardware.so system/lib/libcorkscrew.so \
	system/lib/libgccdemangle.so system/lib/libz.so
for l in libglslcompiler.so libusc.so libsrv_um.so; do
	cp "$vendor/$l" "$root/system/lib/"
done
echo "sysroot ready: $root"
