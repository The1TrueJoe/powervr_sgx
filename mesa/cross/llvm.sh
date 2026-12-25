#!/bin/sh
# LLVM for the armhf kit (musl, Cortex-A8): the libraries gallivm needs, so the
# draw module JITs vertex shaders instead of interpreting them. Static, ARM
# target only, cross-built with zig c++ (zig's libc++, as Mesa's C++ links),
# merged into one archive, lib/libLLVM.a, that mesa/build.sh links when
# SGX_LLVM is set.
#
#   mesa/cross/llvm.sh PREFIX
#
# mesa/cross/llvm/*.patch go on LLVM's tree first.
#
# Needs: zig, cmake, ninja, patch, and the same release's llvm-tblgen for the
# build machine ($LLVM_TBLGEN, default llvm-tblgen-19; Debian's llvm-19).
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
LLVM_VERSION=19.1.7
LLVM_URL=https://github.com/llvm/llvm-project/releases/download/llvmorg-$LLVM_VERSION
LLVM_SHA256="96f833c6ad99a3e8e1d9aca5f439b8fd2c7efdcf83b664e0af1c0712c5315910  llvm-$LLVM_VERSION.src.tar.xz
11c5a28f90053b0c43d0dec3d0ad579347fc277199c005206b963c19aae514e3  cmake-$LLVM_VERSION.src.tar.xz
b96deca1d3097c7ffd4ff2bb904a50bdd56bec7ed1413ffb0d1d01af87b72c12  third-party-$LLVM_VERSION.src.tar.xz"
TRIPLE=armv7a-unknown-linux-musleabihf

P=$(mkdir -p "$1" && cd "$1" && pwd)
B=${SGX_LLVM_BUILD:-$P.build}
TBLGEN=$(command -v "${LLVM_TBLGEN:-llvm-tblgen-19}")
"$TBLGEN" --version | grep -q "version $LLVM_VERSION" || {
	echo "llvm.sh: $TBLGEN is not LLVM $LLVM_VERSION" >&2; exit 1; }

mkdir -p "$B/src" "$B/bin"
cd "$B/src"
for t in llvm cmake third-party; do
	f=$t-$LLVM_VERSION.src.tar.xz
	[ -f "$f" ] || {
		curl -fL --retry 5 --retry-all-errors --retry-delay 15 -o "$f.part" "$LLVM_URL/$f"
		mv "$f.part" "$f"
	}
done
echo "$LLVM_SHA256" | shasum -a 256 -c -
for t in llvm cmake third-party; do
	rm -rf "$t" && tar -xJf "$t-$LLVM_VERSION.src.tar.xz" && mv "$t-$LLVM_VERSION.src" "$t"
done
for p in "$HERE"/llvm/*.patch; do
	patch -d "$B/src/llvm" -p1 --batch --forward < "$p"
done

# zig as cmake's single-path compilers
for t in cc:cc cxx:c++; do
	printf '#!/bin/sh\nexec zig %s -target arm-linux-musleabihf -mcpu=cortex_a8 -g0 "$@"\n' "${t#*:}" > "$B/bin/z${t%:*}"
done
printf '#!/bin/sh\nexec zig ar "$@"\n' > "$B/bin/zig-ar"
printf '#!/bin/sh\nexec zig ranlib "$@"\n' > "$B/bin/zig-ranlib"
chmod +x "$B/bin/"*

rm -rf "$B/build"
cmake -G Ninja -S "$B/src/llvm" -B "$B/build" \
	-DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$P" \
	-DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=arm \
	-DCMAKE_C_COMPILER="$B/bin/zcc" -DCMAKE_CXX_COMPILER="$B/bin/zcxx" \
	-DCMAKE_AR="$B/bin/zig-ar" -DCMAKE_RANLIB="$B/bin/zig-ranlib" \
	-DLLVM_HOST_TRIPLE=$TRIPLE -DLLVM_DEFAULT_TARGET_TRIPLE=$TRIPLE \
	-DLLVM_TARGETS_TO_BUILD=ARM -DLLVM_TARGET_ARCH=ARM \
	-DLLVM_TABLEGEN="$TBLGEN" -DLLVM_HEADERS_TABLEGEN="$TBLGEN" \
	-DLLVM_INCLUDE_TOOLS=OFF -DLLVM_BUILD_TOOLS=OFF \
	-DLLVM_INCLUDE_UTILS=OFF -DLLVM_BUILD_UTILS=OFF \
	-DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF \
	-DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_DOCS=OFF \
	-DLLVM_ENABLE_RTTI=ON -DLLVM_ENABLE_EH=OFF -DLLVM_ENABLE_ASSERTIONS=OFF \
	-DLLVM_ENABLE_PIC=ON -DBUILD_SHARED_LIBS=OFF -DLLVM_BUILD_LLVM_DYLIB=OFF \
	-DLLVM_ENABLE_THREADS=ON -DLLVM_ENABLE_UNWIND_TABLES=OFF \
	-DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF -DLLVM_ENABLE_LIBXML2=OFF \
	-DLLVM_ENABLE_LIBEDIT=OFF -DLLVM_ENABLE_LIBPFM=OFF -DLLVM_ENABLE_TERMINFO=OFF \
	-DLLVM_ENABLE_BINDINGS=OFF -DLLVM_ENABLE_OCAMLDOC=OFF
ninja -C "$B/build" install-llvm-headers install-llvm-libraries

# one archive: any linker resolves it whatever the order of LLVM's own deps
cd "$P/lib"
rm -f libLLVM.a
{
	echo "CREATE libLLVM.a"
	for a in libLLVM?*.a; do echo "ADDLIB $a"; done
	echo "SAVE"
	echo "END"
} | zig ar -M
rm -rf libLLVM?*.a cmake
grep -q "define LLVM_NATIVE_TARGET LLVMInitializeARMTarget" "$P/include/llvm/Config/llvm-config.h"
ls -l "$P/lib"
du -sh "$P"
