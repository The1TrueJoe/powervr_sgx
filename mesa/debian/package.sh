#!/bin/sh
# Pack a `mesa/build.sh debian` install as mesa-sgx for one architecture:
#
#   mesa/debian/package.sh <install dir> <amd64|i386> <version>
#
# amd64 lives in /opt/sgx/lib, i386 in /opt/sgx/lib/i386-linux-gnu (SGX_MESA_LIBDIR
# at build time). mesa-sgx installs beside Debian's Mesa and shadows none of it:
# it is the "sgx" glvnd vendor, and its libraries find each other by their run
# path. What selects it:
#   - EGL: the glvnd vendor file (mesa/debian/etc.<arch>), by full path;
#   - GLX: the X server names "sgx" ahead of "mesa" for an SGX545's display
#     (mesa/debian/xorg.conf.d), and glvnd loads libGLX_sgx.so.0 by that name;
#   - the X server's own GLX: <kernel driver>_dri.so in the system's dri
#     directory, the name modesetting's DRI2 gives it (Debian's Mesa links its
#     driver and loads none of these; it has none of these names);
#   - GBM (glamor): <kernel driver>_gbm.so, which libgbm tries before dri_gbm.so.
# And the EGL fast path: where powervr_sgx drives a render node, a login
# (/etc/profile.d, /etc/X11/Xsession.d, the systemd user manager's environment
# generator) sets __EGL_VENDOR_LIBRARY_FILENAMES to our vendor file alone, so
# glvnd doesn't load Debian's Mesa (and LLVM) into every EGL program; without
# the device, or with the user's own value, it sets nothing (env/egl-vendor.sh).
# Only the vendor file, the X snippet and the env scripts are files; the rest are symlinks into
# /opt/sgx under names Debian's Mesa doesn't use. Where no render node is
# powervr_sgx's, the vendor libraries and the GBM backend step aside and Debian's
# Mesa (llvmpipe) takes over. Each architecture brings its own vendor file and
# symlinks, so the two packages share only /opt/sgx/share and the X snippet,
# which are the same in both, as are the env scripts: Multi-Arch: same,
# co-installable. Neither needs
# the other: i386 alone serves an i386 system.
# MESA_SGX_BREAKS, when set, is the control file's Breaks (a release's: the kernel
# packages too old for its uAPI). Writes mesa-sgx_<version>_<arch>.deb here.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
INSTALL=$1 ARCH=$2 VER=$3
case $ARCH in
amd64) L=lib T=x86_64-linux-gnu ;;
i386) L=lib/i386-linux-gnu T=i386-linux-gnu ;;
*) echo "package.sh: no layout for $ARCH" >&2; exit 1 ;;
esac
O=/opt/sgx/$L
test -e "$INSTALL$O/dri/gma500_dri.so"
test -e "$INSTALL$O/libGLX_sgx.so.0"
test -e "$INSTALL$O/libEGL_sgx.so.0"

P=$(mktemp -d)/mesa-sgx
mkdir -p "$P/DEBIAN"
cp -a "$INSTALL/opt" "$P/"
cp -a "$HERE/etc.$ARCH" "$P/etc"
rm -rf "$P/opt/sgx/include" "$P$O/pkgconfig"
install -D -m 644 "$HERE/xorg.conf.d/50-sgx.conf" "$P/usr/share/X11/xorg.conf.d/50-sgx.conf"
install -D -m 644 "$HERE/env/egl-vendor.sh" "$P/usr/lib/mesa-sgx/egl-vendor.sh"
install -D -m 644 "$HERE/env/profile.sh" "$P/etc/profile.d/mesa-sgx.sh"
install -D -m 644 "$HERE/env/profile.sh" "$P/etc/X11/Xsession.d/60mesa-sgx"
install -D -m 755 "$HERE/env/generator.sh" "$P/usr/lib/systemd/user-environment-generators/60-mesa-sgx"
# the display drivers of SGX machines: Cedarview's, a CE5300 board's, and vkms (a
# headless board's virtual display)
KMS="gma500 ce5300 simpledrm vkms"
mkdir -p "$P/usr/lib/$T/dri" "$P/usr/lib/$T/gbm"
ln -s "$O/libGLX_sgx.so.0" "$P/usr/lib/$T/libGLX_sgx.so.0"
for k in $KMS; do
	test -e "$P$O/dri/${k}_dri.so"
	ln -s "$O/dri/${k}_dri.so" "$P/usr/lib/$T/dri/${k}_dri.so"
	ln -s "$O/gbm/dri_gbm.so" "$P/usr/lib/$T/gbm/${k}_gbm.so"
done
test -e "$P$O/gbm/dri_gbm.so"
cat > "$P/DEBIAN/control" <<CTL
Package: mesa-sgx
Version: $VER
Architecture: $ARCH
Multi-Arch: same
Maintainer: Joseph Telaak <joseph@telaak.dev>
Depends: libc6, libdrm2, libglvnd0, libgl1, libegl1, libgles2, libgbm1, libx11-6, libx11-xcb1, libxcb1, libxcb-dri3-0, libxcb-present0, libxcb-sync1, libxcb-xfixes0, libxcb-randr0, libxcb-shm0, libxcb-glx0, libxshmfence1, libxxf86vm1, libwayland-client0, libwayland-server0, libexpat1, zlib1g, libzstd1
Recommends: libegl-mesa0, libglx-mesa0, libgl1-mesa-dri, powervr-sgx-firmware
${MESA_SGX_BREAKS:+Breaks: $MESA_SGX_BREAKS
}Section: libs
Priority: optional
Description: Mesa with the sgx driver for the PowerVR SGX545
 OpenGL, OpenGL ES, EGL and GBM for the PowerVR SGX545 of Intel's
 Cedarview and CE5300 SoCs, under the powervr_sgx kernel driver.
 Installed in /opt/sgx beside Debian's Mesa as the "sgx" glvnd vendor:
 programs use it where the powervr_sgx driver is loaded and Debian's Mesa
 everywhere else. The i386 package is for 32-bit programs (games) beside
 the amd64 one, or alone on an i386 system.
CTL
# Earlier packages put /opt/sgx/lib ahead of the system's libraries through an
# ld.so.conf entry (a conffile, so dpkg would keep it on an upgrade).
case $ARCH in amd64) C=/etc/ld.so.conf.d/00-sgx.conf ;; i386) C=/etc/ld.so.conf.d/00-sgx-i386.conf ;; esac
for s in preinst postinst postrm; do
	{
		printf '#!/bin/sh\nset -e\n'
		printf 'dpkg-maintscript-helper rm_conffile %s %s -- "$@"\n' "$C" "$VER"
		[ $s = preinst ] || printf 'ldconfig\n'
	} > "$P/DEBIAN/$s"
	chmod 755 "$P/DEBIAN/$s"
done
dpkg-deb --root-owner-group --build "$P" "mesa-sgx_${VER}_${ARCH}.deb"
rm -rf "$(dirname "$P")"
