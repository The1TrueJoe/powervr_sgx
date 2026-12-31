#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# Build dEQP-GLES2 for an SGX544 board (armhf, musl, Cortex-A8): the
# armhf case of build-deqp.sh, standalone: deqp-gles2 alone, no deqp-runner,
# against the armhf Mesa install (mesa/build.sh armhf). Same CTS release,
# backports and patches as the rest of the project (Mesa's CI, of the release
# in mesa/VERSION) plus our own surfaceless patch; dEQP's surfaceless target,
# which renders to pbuffers through EGL_PLATFORM_SURFACELESS_MESA.
#
#   mesa/tests/deqp/build-gles2-armhf.sh [-j N]
#
# The CTS lives in build/deqp-src (a shallow clone at the tag, patched once
# and marked .sgx-patched); everything else (the compiler wrappers, the
# cmake tree and out/) lives in build/deqp-armhf. Output:
# build/deqp-armhf/out/deqp-gles2, its data and mustpass/gles2-main.txt.
# The armhf Mesa is found where mesa/build.sh puts it, under $SGX_MESA_BUILD
# (default build/mesa).
#
# Needs: git, python3 (only for upstream's fetch_sources.py), cmake, ninja
# and zig on PATH; the compilers are mesa/cross/zigcc (arm-linux-musleabihf,
# -mcpu=cortex_a8). -j defaults to 4: dEQP's C++ compiles take a lot of
# memory each.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../../.." && pwd)
. "$REPO/mesa/VERSION"
SRC=$REPO/build/deqp-src
B=$REPO/build/deqp-armhf
MB=${SGX_MESA_BUILD:-$REPO/build/mesa}
MESA=$MB/armhf/install/usr
CI=$MB/mesa-$MESA_VERSION/.gitlab-ci
JOBS=4
[ "$1" = -j ] && { JOBS=$2; shift 2; }
[ $# -eq 0 ] || { echo "usage: build-gles2-armhf.sh [-j N]" >&2; exit 2; }
ZIG=$(command -v zig) || { echo "build-gles2-armhf.sh: no zig on PATH" >&2; exit 1; }
ZIGDIR=$(dirname "$ZIG")
# the toolchain file's armhf Mesa
SGX_DEQP_MESA=$MESA
export SGX_DEQP_MESA

[ -f "$CI/container/build-deqp.sh" ] || {
	echo "build-gles2-armhf.sh: no Mesa CI scripts in $CI (run mesa/build.sh armhf first)" >&2; exit 1; }
[ -f "$MESA/lib/libEGL.so" ] || {
	echo "build-gles2-armhf.sh: no armhf Mesa in $MESA" >&2; exit 1; }

# what Mesa's CI uses (build-deqp.sh of the release in mesa/VERSION)
DEQP_GLES_VERSION=$(sed -n 's/^DEQP_GLES_VERSION=//p' "$CI/container/build-deqp.sh")
GLES_BACKPORTS=$(sed -n '/^gles_cts_commits_to_backport=(/,/^)/p' "$CI/container/build-deqp.sh" | grep -E '^ +[0-9a-f]{40}$')
GLES_PATCHES=$(sed -n '/^gles_cts_patch_files=(/,/^)/p' "$CI/container/build-deqp.sh" | grep -E '\.patch$')
[ -n "$DEQP_GLES_VERSION" ] || { echo "build-gles2-armhf.sh: no DEQP_GLES_VERSION in $CI/container/build-deqp.sh" >&2; exit 1; }
mkdir -p "$B"

# ---- the CTS, as Mesa's CI patches it
if [ ! -f "$SRC/.sgx-patched" ]; then
	rm -rf "$SRC"
	git clone --depth 1 --branch "opengl-es-cts-$DEQP_GLES_VERSION" \
		https://github.com/KhronosGroup/VK-GL-CTS.git "$SRC"
	(
		cd "$SRC"
		export GIT_COMMITTER_NAME="powervr_sgx" GIT_COMMITTER_EMAIL="powervr_sgx@localhost"
		export GIT_AUTHOR_NAME="$GIT_COMMITTER_NAME" GIT_AUTHOR_EMAIL="$GIT_COMMITTER_EMAIL"
		for c in $GLES_BACKPORTS; do
			curl -fsL "https://github.com/KhronosGroup/VK-GL-CTS/commit/$c.patch" | git am -q
		done
		for p in $GLES_PATCHES; do
			git am -q < "$CI/container/patches/$p"
		done
		# ours: the surfaceless platform on an EGL 1.4 without
		# EGL_KHR_create_context or client extensions
		for p in "$HERE"/patches/*.patch; do
			git apply "$p"
		done
		python3 external/fetch_sources.py
	)
	touch "$SRC/.sgx-patched"
fi

# ---- the compilers: zigcc with the target baked in (CMake drops
# compiler arguments given any other way), zig for ar/ranlib
mkdir -p "$B/wrap"
for m in cc c++; do
	cat > "$B/wrap/$m" <<EOF
#!/bin/sh
PATH="$ZIGDIR:\$PATH"
export PATH
exec "$REPO/mesa/cross/zigcc" $m arm-linux-musleabihf -mcpu=cortex_a8 "\$@"
EOF
	chmod +x "$B/wrap/$m"
done
for t in ar ranlib; do
	printf '#!/bin/sh\nexec "%s" %s "$@"\n' "$ZIG" "$t" > "$B/wrap/$t"
	chmod +x "$B/wrap/$t"
done

# ---- deqp-gles2, against the armhf Mesa's EGL and GLESv2. DE_CPU is dEQP's
# own: its Delibs cmake infers the CPU from the pointer size alone (4 -> x86),
# so the toolchain's armv7 never reaches it; DE_CPU_ARM is what the tree's
# own arm toolchains set. GLES3 rides on libGLESv2 (as build-deqp.sh passes
# it): the armhf install has no libGLESv3.so, only the ES2 library.
# The armhf .pc files say prefix=/usr, so the sysroot (as cross.ini's
# sys_root) keeps pkg-config from handing back the host's /usr/include.
#
# PIE (-fPIE at compile, -pie at link): a non-PIE executable's preferred load
# range runs into the static-pie musl loader when the loader is invoked
# directly (qemu-arm ld-musl prog), and musl then refuses to map the program
# at its preferred address. PIE is what the board's musl loader expects of
# an executable; the kernel loads either the same way.
PKG_CONFIG_LIBDIR="$MESA/lib/pkgconfig" PKG_CONFIG_SYSROOT_DIR="$MB/armhf/install" \
cmake -S "$SRC" -B "$B/build" -G Ninja \
	-DCMAKE_TOOLCHAIN_FILE="$HERE/toolchain-armhf-musl.cmake" \
	-DCMAKE_BUILD_TYPE=Release \
	-DDEQP_TARGET=surfaceless \
	-DDE_CPU=DE_CPU_ARM \
	-DSELECTED_BUILD_TARGETS="deqp-gles2;" \
	-DCMAKE_C_FLAGS=-fPIE -DCMAKE_CXX_FLAGS=-fPIE \
	-DCMAKE_EXE_LINKER_FLAGS="-pie -L$MESA/lib" \
	-DGLES2_LIBRARIES="$MESA/lib/libGLESv2.so" -DGLES3_LIBRARIES="$MESA/lib/libGLESv2.so" \
	-DGLES2_INCLUDE_PATH="$MESA/include" -DGLES3_INCLUDE_PATH="$MESA/include"
ninja -C "$B/build" -j"$JOBS" deqp-gles2
mkdir -p "$B/out/mustpass"
cp "$B/build/modules/gles2/deqp-gles2" "$B/out/deqp-gles2"
[ -d "$B/out/gles2" ] || cp -R "$SRC/data/gles2" "$B/out/"
cp "$SRC/external/openglcts/data/gl_cts/data/mustpass/gles/aosp_mustpass/main/gles2-main.txt" \
	"$B/out/mustpass/"
echo "build-gles2-armhf.sh: $B/out"
