#!/bin/sh
# Build Mesa with the sgx gallium driver (over powervr_sgx), the EGL fbdev
# platform, and GBM.
#
#   mesa/build.sh [x86_64] [i386] [armhf] [armhf-glibc] [armhf-glibc-gl] [x86_64-gl] [x86_64-x11] [i386-x11] [debian]   (default: x86_64 i386)
#
# Fetches the release in mesa/VERSION (checked against its sha256), unpacks
# it under $SGX_MESA_BUILD (default build/mesa in the repo), applies
# mesa/patches (the series for upstream, then mesa/patches/local: the fbdev
# platform and a surfaceless fallback, not for upstream), copies the mesa/src overlay over
# the tree, and builds with
# zig cc for each target:
#   x86_64  glibc 2.36 ABI: newer glibc userspaces (2.42) run it;
#   i386    glibc 2.36: the Debian bookworm i386 root the Minecraft runtime uses.
#   armhf   musl, ARMv7 (Cortex-A8): the SGX530 board's userspace. With
#           $SGX_LLVM (mesa/cross/llvm.sh's prefix), with LLVM, so the draw
#           module JITs the vertex shaders (gallivm).
#   armhf-glibc  glibc 2.38 ABI, ARMv7 (Cortex-A8), with EGL's Wayland and GBM
#           platforms (the Debian armhf Weston compositor and its clients):
#           finds the Wayland headers and libraries in $SGX_WAYLAND_SYSROOT
#           (Debian's armhf libwayland-dev and libwayland-egl-backend-dev
#           unpacked there, dpkg-deb -x), and in its usr/bin a wayland-scanner
#           of the same Wayland release that runs on the build machine.
#   armhf-glibc-gl  armhf-glibc with desktop GL through libglvnd (libEGL_mesa, the
#           "mesa" vendor) as well, for desktop GL clients and piglit on an
#           SGX544: $SGX_WAYLAND_SYSROOT holds Debian's armhf libglvnd-dev too.
#   x86_64-gl  x86_64 with desktop GL through libglvnd (libEGL_mesa), for
#           piglit (mesa/tests/piglit); finds glvnd in $GLVND_SYSROOT.
#   x86_64-x11 x86_64 with desktop GL, GLX and the X11 platform through
#           libglvnd, for an X server (DRI3 + Present) on the CE5300 board; compiles
#           against the Debian root in $X11_SYSROOT (mesa/tests/x11/mkroot.py).
#   i386-x11   the same for i386, against the Debian i386 root in $X11_SYSROOT
#           (the Clover Trail tablet: Xorg with glamor on simpledrm, GLX over DRI3).
#   debian  a native build on Debian (mesa/debian: CI) for /opt/sgx, for users;
#           $SGX_MESA_LIBDIR (default lib) is its libdir under /opt/sgx: the
#           i386 package uses lib/i386-linux-gnu, beside amd64's lib.
#           $SGX_MESA_MESON_ARGS adds meson setup options (a cross file, werror),
#           $SGX_MESA_C_ARGS and $SGX_MESA_CPP_ARGS compiler flags, and
#           $SGX_NINJA_ARGS ninja's (-k 0).
# Every x86 build probes each page of a frame bigger than one
# (-fstack-clash-protection): a thread stack overflow faults at its guard
# page instead of writing over whatever lies below it.
# Installs into $SGX_MESA_BUILD/<arch>/install (lib/libEGL.so.1,
# lib/libGLESv2.so.2, lib/libgallium-<ver>.so, ...), and copies the winsys
# tests (sgx_frame_test, sgx_hwt) next to it.
#
# Needs: zig (0.14+), meson, ninja, python3 with mako and pyyaml, bison 3,
# flex, network for the tarball and the libdrm wrap.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/.." && pwd)
. "$HERE/VERSION"
B=${SGX_MESA_BUILD:-$REPO/build/mesa}
TREE=$B/mesa-$MESA_VERSION
TARBALL=$B/mesa-$MESA_VERSION.tar.xz
FALLBACK=$B/mesa-$MESA_VERSION-gitlab.tar.gz
ARCHES=${*:-x86_64 i386}
SC=-fstack-clash-protection

fetch() {
	curl -fL --retry 5 --retry-all-errors --retry-delay 15 --connect-timeout 30 \
		-o "$2.part" "$1" && mv "$2.part" "$2"
}

# the release tarball, else GitLab's archive of its tag (mesa/VERSION); each
# checked against its own sha256
mkdir -p "$B"
if [ ! -f "$TARBALL" ] && [ ! -f "$FALLBACK" ]; then
	fetch "$MESA_URL" "$TARBALL" || {
		echo "build.sh: $MESA_URL failed; trying $MESA_FALLBACK_URL" >&2
		rm -f "$TARBALL.part"
		fetch "$MESA_FALLBACK_URL" "$FALLBACK"
	}
fi
if [ -f "$TARBALL" ]; then
	echo "$MESA_SHA256  $TARBALL" | shasum -a 256 -c - >/dev/null || {
		echo "build.sh: $TARBALL does not match mesa/VERSION's sha256" >&2; exit 1; }
else
	echo "$MESA_FALLBACK_SHA256  $FALLBACK" | shasum -a 256 -c - >/dev/null || {
		echo "build.sh: $FALLBACK does not match mesa/VERSION's sha256" >&2; exit 1; }
fi

# the tree is unpacked and patched again whenever mesa/patches changes
PATCHSUM=$(cat "$HERE"/patches/*.patch "$HERE"/patches/local/*.patch | shasum -a 256 | cut -d' ' -f1)
if [ "$(cat "$TREE/.sgx-patched" 2>/dev/null)" != "$PATCHSUM" ]; then
	rm -rf "$TREE"
	if [ -f "$TARBALL" ]; then
		tar -xJf "$TARBALL" -C "$B"
	else
		mkdir -p "$TREE"
		tar -xzf "$FALLBACK" -C "$TREE" --strip-components=1
	fi
	for p in "$HERE"/patches/*.patch "$HERE"/patches/local/*.patch; do
		patch -d "$TREE" -p1 --batch --forward < "$p"
	done
	echo "$PATCHSUM" > "$TREE/.sgx-patched"
fi
# the overlay, every build
(cd "$HERE/src" && tar cf - .) | (cd "$TREE/src" && tar xf -)
# wrap tarballs kept in $B/cache (libdrm) survive a tree unpack
if [ -d "$B/cache" ]; then
	mkdir -p "$TREE/subprojects/packagecache"
	cp -n "$B"/cache/* "$TREE/subprojects/packagecache/" 2>/dev/null || true
fi
# the powervr_sgx uAPI (Mesa carries uAPI headers in include/drm-uapi), its
# command structs included (SGX_UAPI_H: another revision of the header, to
# build against a kernel branch)
cp "${SGX_UAPI_H:-$REPO/drm/powervr_sgx/include/uapi/drm/powervr_sgx_drm.h}" "$TREE/include/drm-uapi/powervr_sgx_drm.h"
rm -rf "$TREE/src/sgx/kmd_stream" "$TREE/src/gallium/winsys/sgx/drm/powervr_sgx_kmd_stream.h"

for arch in $ARCHES; do
	case $arch in
	x86_64|x86_64-gl|x86_64-x11) target=x86_64-linux-gnu.2.36; family=x86_64; cpu=x86_64 ;;
	i386|i386-x11) target=x86-linux-gnu.2.36; family=x86; cpu=i686 ;;
	armhf) target=arm-linux-musleabihf; family=arm; cpu=armv7 ;;
	armhf-glibc|armhf-glibc-gl) target=arm-linux-gnueabihf.2.38; family=arm; cpu=armv7 ;;
	debian) ;;
	*) echo "build.sh: unknown arch $arch" >&2; exit 1 ;;
	esac
	if [ "$arch" = debian ]; then
		# Native, on a Debian system with Mesa's build dependencies, for /opt/sgx:
		# GLX and EGL through glvnd as the "sgx" vendor, GBM, X11 and Wayland; only
		# sgx, on powervr_sgx. It installs beside Debian's Mesa: the vendor libraries
		# step aside where no render node is powervr_sgx's, so glvnd uses Debian's
		# (llvmpipe without the GPU). No LLVM, so a program start reads less. Our
		# libraries find each other by their run path, not ld.so.conf.
		O=$B/debian
		L=${SGX_MESA_LIBDIR:-lib}
		[ -f "$O/build/build.ninja" ] ||
			meson setup "$O/build" "$TREE" --buildtype=release --prefix=/opt/sgx --libdir="$L" \
				-Dplatforms=x11,wayland -Degl-native-platform=x11 -Dglx=dri -Dglvnd=enabled \
				-Dglvnd-vendor-name=sgx -Dglvnd-require-driver=powervr_sgx \
				-Dgallium-drivers=sgx -Dvulkan-drivers= -Dopengl=true \
				-Dgles1=enabled -Dgles2=enabled -Degl=enabled -Dgbm=enabled -Dllvm=disabled \
				-Dvalgrind=disabled -Dlibunwind=disabled -Dlmsensors=disabled \
				-Dc_args="$SC ${SGX_MESA_C_ARGS:-}" -Dcpp_args="$SC ${SGX_MESA_CPP_ARGS:-}" \
				-Dc_link_args="-Wl,-rpath,/opt/sgx/$L" -Dcpp_link_args="-Wl,-rpath,/opt/sgx/$L" \
				${SGX_MESA_MESON_ARGS:-}
		ninja -C "$O/build" ${SGX_NINJA_ARGS:-} all src/gallium/winsys/sgx/drm/sgx_frame_test src/gallium/winsys/sgx/drm/sgx_hwt
		rm -rf "$O/install"
		DESTDIR="$O/install" meson install -C "$O/build" --no-rebuild --quiet
		cp "$O/build/src/gallium/winsys/sgx/drm/sgx_frame_test" "$O/build/src/gallium/winsys/sgx/drm/sgx_hwt" "$O/install/opt/sgx/$L/"
		echo "build.sh: debian -> $O/install/opt/sgx ($L)"
		continue
	fi
	O=$B/$arch
	mkdir -p "$O"
	sed -e "s|@ZIGCC@|$HERE/cross/zigcc|" -e "s|@TARGET@|$target|" -e "s|@FAMILY@|$family|" \
		-e "s|@CPU@|$cpu|" "$HERE/cross/cross.ini.in" > "$O/cross.ini"
	# armhf: the Cortex-A8, and unwind tables, which GCC gives ARM Linux code by default and clang does not: without them a
	# thread canceled in our code, such as the display WSI's page-flip thread at a swapchain's end, aborts
	# the process, since glibc's forced unwind cannot get past the frame. Other arches: stack clash
	# protection ($SC)
	case $arch in
	armhf|armhf-glibc|armhf-glibc-gl) f="'-mcpu=cortex_a8', '-funwind-tables'" ;;
	*) f="'$SC'" ;;
	esac
	sed -i.bak "s|^c = \[\(.*\)\]|c = [\1, $f]|; s|^cpp = \[\(.*\)\]|cpp = [\1, $f]|" "$O/cross.ini"
	api="-Dopengl=false -Dglvnd=disabled"
	if [ "$arch" = x86_64-gl ]; then
		# a plain sysroot (usr/lib/pkgconfig) or a Debian one (multiarch)
		pc=
		for d in usr/lib/pkgconfig usr/lib/x86_64-linux-gnu/pkgconfig; do
			[ -f "${GLVND_SYSROOT:-/nonexistent}/$d/libglvnd.pc" ] && pc="$GLVND_SYSROOT/$d"
		done
		[ -n "$pc" ] || {
			echo "build.sh: x86_64-gl needs libglvnd in \$GLVND_SYSROOT" >&2; exit 1; }
		sed -i.bak "s|^pkg_config_libdir = .*|pkg_config_libdir = ['$pc', '$GLVND_SYSROOT/usr/share/pkgconfig']\nsys_root = '$GLVND_SYSROOT'|" "$O/cross.ini"
		api="-Dopengl=true -Dglvnd=enabled"
	fi
	platforms="-Dplatforms=fbdev -Degl-native-platform=fbdev -Dglx=disabled"
	if [ "$arch" = armhf-glibc ] || [ "$arch" = armhf-glibc-gl ]; then
		S=${SGX_WAYLAND_SYSROOT:?$arch needs the Wayland sysroot in SGX_WAYLAND_SYSROOT}
		sed -i.bak "s|^pkg_config_libdir = .*|pkg_config_libdir = ['$S/usr/lib/arm-linux-gnueabihf/pkgconfig', '$S/usr/share/pkgconfig']\nsys_root = '$S'|" "$O/cross.ini"
		x="'-idirafter', '$S/usr/include', '-L$S/usr/lib/arm-linux-gnueabihf'"
		sed -i.bak "s|^c = \[\(.*\)\]|c = [\1, $x]|; s|^cpp = \[\(.*\)\]|cpp = [\1, $x]|" "$O/cross.ini"
		# wayland-scanner of the sysroot's Wayland release (the wayland
		# module requires it to match wayland-client's version)
		PATH=$S/usr/bin:$PATH
		export PATH
		platforms="-Dplatforms=fbdev,wayland -Degl-native-platform=fbdev -Dglx=disabled"
		if [ "$arch" = armhf-glibc-gl ]; then
			[ -f "$S/usr/lib/arm-linux-gnueabihf/pkgconfig/libglvnd.pc" ] || {
				echo "build.sh: armhf-glibc-gl needs Debian's armhf libglvnd-dev in \$SGX_WAYLAND_SYSROOT" >&2; exit 1; }
			api="-Dopengl=true -Dglvnd=enabled"
		fi
	fi
	if [ "$arch" = x86_64-x11 ] || [ "$arch" = i386-x11 ]; then
		R=${X11_SYSROOT:?$arch needs a Debian root in X11_SYSROOT (mesa/tests/x11/mkroot.py)}
		ma=x86_64-linux-gnu; [ "$arch" = i386-x11 ] && ma=i386-linux-gnu
		sed -i.bak "s|^pkg_config_libdir = .*|pkg_config_libdir = ['$R/usr/lib/$ma/pkgconfig', '$R/usr/share/pkgconfig']\nsys_root = '$R'|" "$O/cross.ini"
		# the root's headers after zig's own (its libc's win), its libraries for the link
		x="'-idirafter', '$R/usr/include', '-L$R/usr/lib/$ma'"
		sed -i.bak "s|^c = \[\(.*\)\]|c = [\1, $x]|; s|^cpp = \[\(.*\)\]|cpp = [\1, $x]|" "$O/cross.ini"
		api="-Dopengl=true -Dglvnd=enabled"
		platforms="-Dplatforms=x11 -Degl-native-platform=x11 -Dglx=dri -Dxlib-lease=disabled"
	fi
	llvm="-Dllvm=disabled"
	if [ "$arch" = armhf ] && [ -n "${SGX_LLVM:-}" ]; then
		# Mesa's own fallback for LLVM: a subproject that hands it the archive
		# (docs/meson.rst "subprojects/llvm"), no llvm-config to run
		v=$(sed -n 's/^#define LLVM_VERSION_STRING "\(.*\)"$/\1/p' "$SGX_LLVM/include/llvm/Config/llvm-config.h")
		[ -n "$v" ] && [ -f "$SGX_LLVM/lib/libLLVM.a" ] || {
			echo "build.sh: no LLVM in $SGX_LLVM (mesa/cross/llvm.sh)" >&2; exit 1; }
		mkdir -p "$TREE/subprojects/llvm"
		ln -sfn "$SGX_LLVM/include" "$TREE/subprojects/llvm/include"
		cat > "$TREE/subprojects/llvm/meson.build" <<-EOF
		project('llvm', 'cpp')
		dep_llvm = declare_dependency(
		  include_directories : include_directories('include', is_system : true),
		  link_args : ['$SGX_LLVM/lib/libLLVM.a'],
		  version : '$v',
		)
		has_rtti = true
		EOF
		llvm="-Dllvm=enabled -Dshared-llvm=disabled -Ddraw-use-llvm=true --force-fallback-for=llvm"
	fi
	if [ ! -f "$O/build/build.ninja" ]; then
		meson setup "$O/build" "$TREE" --cross-file "$O/cross.ini" \
			--buildtype=release --prefix=/usr --libdir=lib \
			$platforms \
			-Dgallium-drivers=sgx -Dvulkan-drivers=${SGX_VULKAN_DRIVERS:-} \
			$api -Dgles1=enabled -Dgles2=enabled -Degl=enabled \
			-Dgbm=enabled $llvm -Dxmlconfig=disabled -Dexpat=disabled \
			-Dzstd=disabled -Dzlib=enabled -Dzlib:default_library=static -Dshader-cache=enabled -Dvalgrind=disabled \
			-Dlibunwind=disabled -Dlmsensors=disabled \
			-Dallow-fallback-for=libdrm -Dlibdrm:tests=false -Dlibdrm:man-pages=disabled
	fi
	ninja -j${SGX_NINJA_JOBS:-4} -C "$O/build" all src/gallium/winsys/sgx/drm/sgx_frame_test src/gallium/winsys/sgx/drm/sgx_hwt
	rm -rf "$O/install"
	DESTDIR="$O/install" meson install -C "$O/build" --no-rebuild --quiet
	cp "$O/build/src/gallium/winsys/sgx/drm/sgx_frame_test" "$O/build/src/gallium/winsys/sgx/drm/sgx_hwt" "$O/install/usr/lib/"
	echo "build.sh: $arch -> $O/install/usr/lib"
done
