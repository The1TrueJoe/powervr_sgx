#!/bin/sh
# Build sgxc from one checkout of this repository, for shader_diff.py: the
# checkout's Mesa release, patches, mesa/src overlay and tools/usc, the way
# mesa/build.sh prepares its tree.
#
#   sh tools/usc/shader_diff.sh CHECKOUT WORK
#
# Writes WORK/sgxc. Looks for the Mesa tarball in $SGX_MESA_TARBALLS (default
# WORK) and fetches it there when it isn't, checked against the checkout's
# mesa/VERSION.
set -eu
C=$(cd "$1" && pwd)
mkdir -p "$2"
W=$(cd "$2" && pwd)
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
rm -rf "$TREE" "$W/build"
if [ -f "$T" ]; then
	echo "$MESA_SHA256  $T" | shasum -a 256 -c - >/dev/null
	tar -xJf "$T" -C "$W"
else
	echo "$MESA_FALLBACK_SHA256  $F" | shasum -a 256 -c - >/dev/null
	mkdir -p "$TREE"
	tar -xzf "$F" -C "$TREE" --strip-components=1
fi
for p in "$C"/mesa/patches/*.patch "$C"/mesa/patches/local/*.patch; do
	patch -d "$TREE" -p1 --batch --forward --quiet < "$p"
done
(cd "$C/mesa/src" && tar cf - .) | (cd "$TREE/src" && tar xf -)
cp "$C/drm/powervr_sgx/include/uapi/drm/powervr_sgx_drm.h" "$TREE/include/drm-uapi/powervr_sgx_drm.h"
rm -rf "$TREE/src/sgx/kmd_stream" "$TREE/src/gallium/winsys/sgx/drm/powervr_sgx_kmd_stream.h"

# sgxc in the tree, after the compiler (tools/usc/README.md, "Building")
mkdir "$TREE/src/sgx/sgxc"
cp "$C/tools/usc/meson.build" "$C/tools/usc/sgxc.cpp" "$C/tools/usc/sgx_usp.c" \
	"$C/tools/usc/sgx_usp.h" "$TREE/src/sgx/sgxc/"
printf "if gallium_drivers.contains('sgx')\n  subdir('sgxc')\nendif\n" >> "$TREE/src/sgx/meson.build"

meson setup "$W/build" "$TREE" --buildtype=release \
	-Dgallium-drivers=sgx -Dvulkan-drivers= -Dplatforms= -Dglx=disabled \
	-Degl=disabled -Dgbm=disabled -Dllvm=disabled -Dopengl=true -Dgles2=enabled \
	-Dvalgrind=disabled -Dlibunwind=disabled -Dzstd=disabled
ninja -C "$W/build" src/sgx/sgxc/sgxc
cp "$W/build/src/sgx/sgxc/sgxc" "$W/sgxc"
echo "shader_diff.sh: $W/sgxc"
