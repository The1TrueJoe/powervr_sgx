#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
#
# Make a DKMS source tree for powervr_sgx:
#
#   mkdkms.sh [--cedarview] VERSION [OUT]     -> OUT/powervr_sgx-VERSION (default /usr/src)
#
# then: dkms add powervr_sgx/VERSION && dkms install powervr_sgx/VERSION.
# The tree has the driver's sources with the shared stream files copied in
# (they are symlinks in a checkout), the uAPI header under include/, and
# gma500's include/drm/gma500_sgx.h, which drm/gma500/0001 adds to a kernel.
#
# On ARM (with CONFIG_OF) it also builds the device tree binding,
# DRM_POWERVR_SGX_OF.
#
# --cedarview builds the binding to gma500's auxiliary device, and brings
# gma500 itself (mkgma500.sh: mainline's with drm/gma500/0001 to 0010), built
# as gma500_gfx beside the driver in the same DKMS unit. The Kconfig symbol
# goes in as a make variable (for the Makefile) and as a define (for
# IS_ENABLED() in the code).
set -eu
OPTIONS=
CDV=
if [ "${1:-}" = --cedarview ]; then
	OPTIONS=" CONFIG_DRM_POWERVR_SGX_GMA500=y CONFIG_DRM_GMA500=m KCFLAGS=-DCONFIG_DRM_POWERVR_SGX_GMA500=1"
	CDV=1
	shift
fi
VER=$1
OUT=${2:-/usr/src}
HERE=$(cd "$(dirname "$0")" && pwd)
DST=$OUT/powervr_sgx-$VER
rm -rf "$DST"
mkdir -p "$DST/include/drm"
cp -RL "$HERE/../powervr_sgx/." "$DST/"
rm -rf "$DST/tests"
cp "$HERE/../ci/compat.sh" "$HERE"/../ci/compat-*.patch "$HERE"/../compat/pvrsgx_compat.[ch] "$DST/"
# The header as gma500 0001 creates it: that hunk's added lines.
awk '/^\+\+\+ b\/include\/drm\/gma500_sgx.h$/ { on = 1; next }
     on && /^diff --git / { exit }
     on && /^@@/ { next }
     on && /^\+/ { print substr($0, 2) }' \
	"$HERE"/../gma500/0001-*.patch > "$DST/include/drm/gma500_sgx.h"
[ -s "$DST/include/drm/gma500_sgx.h" ]
# On ARM, the device tree binding: the reason to build there (an experimental
# core still waits for its module option). It must precede the object lists.
awk '{ print } /^ifneq \(\$\(KERNELRELEASE\),\)$/ && !done {
	print "ifeq ($(SRCARCH)$(CONFIG_OF),army)"
	print "CONFIG_DRM_POWERVR_SGX_OF := y"
	print "ccflags-y += -DCONFIG_DRM_POWERVR_SGX_OF=1"
	print "endif"
	done = 1 }' "$DST/Makefile" > "$DST/Makefile.new"
mv "$DST/Makefile.new" "$DST/Makefile"
grep -q 'CONFIG_DRM_POWERVR_SGX_OF := y' "$DST/Makefile"
if [ -n "$CDV" ]; then
	sh "$HERE/mkgma500.sh" "$DST/gma500"
	cp "$HERE/../ci/compat-gma500.sh" "$HERE/guard.sh" "$HERE"/../compat/gma500_compat.h "$DST/"
	sed -i 's|^obj-$(CONFIG_DRM_POWERVR_SGX) += powervr_sgx.o$|&\nobj-$(CONFIG_DRM_GMA500) += gma500/|' "$DST/Makefile"
	grep -q 'gma500/' "$DST/Makefile"
	printf '%s\n' 'ccflags-y += -I$(src)/../include -include $(src)/../gma500_compat.h' >> "$DST/gma500/Makefile"
	sed 's/^#@CDV@ //' "$HERE/dkms.conf" > "$DST/dkms.conf.in"
else
	grep -v '^#@CDV@' "$HERE/dkms.conf" > "$DST/dkms.conf.in"
fi
sed "s/@VERSION@/$VER/; s/@OPTIONS@/$OPTIONS/" "$DST/dkms.conf.in" > "$DST/dkms.conf"
rm "$DST/dkms.conf.in"
echo "$DST"
