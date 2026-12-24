#!/bin/sh
# The gallium driver's output for one checkout of this repository, through
# the drm-shim (README.md here): build the checkout's Mesa, then run the
# programs in programs.txt as each core, dumping every compiled program and
# every submitted job.
#
#   sh mesa/tests/driver-diff/driver_diff.sh CHECKOUT WORK OUT
#
# The shim, the programs and their list come from the tree this script is in,
# so both sides of a comparison run the same ones. Looks for the Mesa tarball
# in $SGX_MESA_TARBALLS (default WORK) and fetches it there when it isn't,
# checked against the checkout's mesa/VERSION.
set -eu
H=$(cd "$(dirname "$0")/../../.." && pwd)
C=$(cd "$1" && pwd)
mkdir -p "$2" "$3"
W=$(cd "$2" && pwd)
O=$(cd "$3" && pwd)
. "$C/mesa/VERSION"
D=${SGX_MESA_TARBALLS:-$W}
mkdir -p "$D"
T=$D/mesa-$MESA_VERSION.tar.xz
F=$D/mesa-$MESA_VERSION-gitlab.tar.gz

fetch() {
	curl -fL --retry 5 --retry-all-errors --retry-delay 15 --connect-timeout 30 \
		-o "$2.part" "$1" && mv "$2.part" "$2"
}
if [ ! -f "$T" ] && [ ! -f "$F" ]; then
	fetch "$MESA_URL" "$T" || { rm -f "$T.part"; fetch "$MESA_FALLBACK_URL" "$F"; }
fi

TREE=$W/mesa-$MESA_VERSION
rm -rf "$TREE" "${W:?}/build" "${W:?}/install" "${W:?}/bin"
if [ -f "$T" ]; then
	echo "$MESA_SHA256  $T" | shasum -a 256 -c - >/dev/null
	tar -xJf "$T" -C "$W"
else
	echo "$MESA_FALLBACK_SHA256  $F" | shasum -a 256 -c - >/dev/null
	mkdir -p "$TREE"
	tar -xzf "$F" -C "$TREE" --strip-components=1
fi
for p in "$C"/mesa/patches/*.patch "$C"/mesa/patches/local/*.patch; do
	[ -f "$p" ] || continue
	patch -d "$TREE" -p1 --batch --forward --quiet < "$p"
done
(cd "$C/mesa/src" && tar cf - .) | (cd "$TREE/src" && tar xf -)
cp "$C/drm/powervr_sgx/include/uapi/drm/powervr_sgx_drm.h" "$TREE/include/drm-uapi/powervr_sgx_drm.h"
rm -rf "$TREE/src/sgx/kmd_stream" "$TREE/src/gallium/winsys/sgx/drm/powervr_sgx_kmd_stream.h"

# this tree's shim, on both sides
rm -rf "$TREE/src/sgx/drm-shim"
cp -R "$H/mesa/src/sgx/drm-shim" "$TREE/src/sgx/drm-shim"
grep -q "subdir('drm-shim')" "$TREE/src/sgx/meson.build" ||
	printf "if with_tools.contains('drm-shim')\n  subdir('drm-shim')\nendif\n" >> "$TREE/src/sgx/meson.build"

meson setup "$W/build" "$TREE" --buildtype=release --prefix=/usr --libdir=lib \
	-Dgallium-drivers=sgx -Dvulkan-drivers= -Dplatforms= -Dglx=disabled \
	-Degl=enabled -Dgbm=disabled -Dglvnd=disabled -Dllvm=disabled \
	-Dopengl=true -Dgles1=disabled -Dgles2=enabled -Dtools=drm-shim \
	-Dvalgrind=disabled -Dlibunwind=disabled -Dzstd=disabled
ninja -C "$W/build"
DESTDIR="$W/install" ninja -C "$W/build" install >/dev/null
L=$W/install/usr/lib
SHIM=$(find "$W/build/src/sgx/drm-shim" -name 'libpowervr_sgx_noop_drm_shim.so' | head -1)
test -n "$SHIM"

# the programs, against this build
mkdir -p "$W/bin"
grep -v '^#' "$H/mesa/tests/driver-diff/programs.txt" | while read -r t args; do
	[ -n "$t" ] || continue
	cc -O2 -Wall -I "$W/install/usr/include" -o "$W/bin/$t" "$H/mesa/tests/$t.c" \
		-L "$L" -Wl,-rpath,"$L" -lEGL -lGLESv2 -lm -lpthread
done

# each program as each core: its compiled programs, its jobs and its exit
# status (its output is kept, not compared: it can hold timings; EGL's debug
# log says why a display or context failed).
# SGX_DIFF_RUNS=2 runs them all again into OUT/again, which compare.py checks
# the first run against: what two runs of the same driver don't agree on.
run_all() {
	for core in sgx545 sgx530; do
		grep -v '^#' "$H/mesa/tests/driver-diff/programs.txt" | while read -r t args; do
			[ -n "$t" ] || continue
			R=$1/$core/$t
			rm -rf "$R"
			mkdir -p "$R/code"
			set +e
			# shellcheck disable=SC2086 # args are words
			(cd "$R" && env LD_PRELOAD="$SHIM" LD_LIBRARY_PATH="$L" \
				LIBGL_DRIVERS_PATH="$L/dri" EGL_PLATFORM=surfaceless EGL_LOG_LEVEL=debug \
				MESA_SHADER_CACHE_DISABLE=true SGX_CORE=$core SGX_DEBUG=sync,draw,frame \
				SGX_DUMP_CODE="$R/code" SGX_DUMP_JOBS="$R/jobs" \
				timeout 60 "$W/bin/$t" $args > "$R/log" 2>&1 < /dev/null)
			echo $? > "$R/exit"
			set -e
			echo "$core $t: exit $(cat "$R/exit"), $(grep -c '^job' "$R/jobs" 2>/dev/null) jobs, $(ls "$R/code" | wc -l) programs"
		done
	done
}
rm -rf "${O:?}/again"
run_all "$O"
[ "${SGX_DIFF_RUNS:-1}" -lt 2 ] || run_all "$O/again"
echo "driver_diff.sh: $O"
