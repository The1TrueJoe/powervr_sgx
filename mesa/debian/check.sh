#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
#
# With mesa-sgx:<arch> installed (as root, Debian 13, Debian's Mesa beside it),
# on a machine without the powervr_sgx driver: what selects ours is in place
# (the EGL vendor file, libGLX_sgx.so.0, the X server's DRI drivers, the GBM
# backends, the X snippet), none of Debian's Mesa is shadowed, every library of
# ours finds its dependencies by its run path, and EGL steps aside to Debian's
# llvmpipe.
#
#   mesa/debian/check.sh amd64|i386
set -eu
case $1 in
amd64) L=/opt/sgx/lib T=x86_64-linux-gnu C='libc6,x86-64' J=/etc/glvnd/egl_vendor.d/10_sgx.json ;;
i386) L=/opt/sgx/lib/i386-linux-gnu T=i386-linux-gnu C=libc6 J=/etc/glvnd/egl_vendor.d/10_sgx_i386.json ;;
*) echo "check.sh: amd64 or i386, not '$1'" >&2; exit 2 ;;
esac
fail() { echo "check.sh: $*" >&2; exit 1; }
test -e "$L/dri/gma500_dri.so" || fail "no gma500_dri.so"
test "$(sed -n 's/.*"library_path" *: *"\([^"]*\)".*/\1/p' "$J")" = "$L/libEGL_sgx.so.0" || fail "$J"
test -e "$L/libEGL_sgx.so.0" || fail "no libEGL_sgx.so.0"
for f in libGLX_sgx.so.0 dri/gma500_dri.so dri/ce5300_dri.so dri/simpledrm_dri.so \
	gbm/gma500_gbm.so gbm/ce5300_gbm.so gbm/simpledrm_gbm.so; do
	test -e "/usr/lib/$T/$f" || fail "/usr/lib/$T/$f does not lead into $L"
	readlink "/usr/lib/$T/$f" | grep -q "^$L/" || fail "/usr/lib/$T/$f is not ours"
done
grep -q '"GlxVendorLibrary" "sgx mesa"' /usr/share/X11/xorg.conf.d/50-sgx.conf || fail "no X snippet"
ldconfig -p | grep -q "libGLX_sgx.so.0 ($C)" || fail "ld.so can't find libGLX_sgx.so.0"
# nothing of ours in front of Debian's libraries
! ldconfig -p | grep "($C)" | grep -q "=> /opt/sgx" || {
	ldconfig -p | grep "=> /opt/sgx" >&2; fail "ld.so takes a library from /opt/sgx"; }
# no LLVM, and every library of ours resolves through its run path
for f in $(find "$L" -name '*.so*' -type f); do
	ldd "$f" > /tmp/check-ldd.txt 2>&1 || continue
	! grep -q 'not found' /tmp/check-ldd.txt || { cat /tmp/check-ldd.txt >&2; fail "$f: missing libraries"; }
	! grep -q 'libLLVM' /tmp/check-ldd.txt || fail "$f links LLVM"
done
rm -f /tmp/check-ldd.txt
# no powervr_sgx here: glvnd skips ours and Debian's llvmpipe serves EGL
if [ "$(dpkg --print-architecture)" = "$1" ] && command -v eglinfo >/dev/null &&
	! ls /sys/class/drm/renderD*/device/driver 2>/dev/null | xargs -r -n1 readlink | grep -q powervr_sgx; then
	eglinfo -B > /tmp/check-egl.txt 2>&1 || true
	grep -q llvmpipe /tmp/check-egl.txt || { cat /tmp/check-egl.txt >&2; fail "EGL did not fall back to llvmpipe"; }
	rm -f /tmp/check-egl.txt
fi
echo "check.sh: mesa-sgx:$1 is in place beside Debian's Mesa"
