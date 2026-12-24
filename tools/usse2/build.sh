#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
#
# Build usse2c for ARM with the Android NDK's clang, linked against the
# sysroot's own (Android 4.x) libc and libdl, so the old dynamic linker can
# load it: SysV hash only, no packed relocations, no stack protector.
#
#   NDK=/path/to/ndk build.sh SYSROOT [OUT]
#   build.sh --glibc SYSROOT [OUT]   a glibc (Debian armhf) sysroot, clang-18
#
# --glibc: the sysroot holds only libraries (no headers), so the host's
# freestanding headers are used and the program links straight against the
# sysroot's libc.so.6 and its own dynamic linker.
set -eu
[ $# -ge 1 ] || { echo "usage: NDK=... $0 SYSROOT [OUT] | $0 --glibc SYSROOT [OUT]" >&2; exit 2; }
if [ "$1" = --glibc ]; then
	[ $# -ge 2 ] || { echo "usage: $0 --glibc SYSROOT [OUT]" >&2; exit 2; }
	root=$(cd "$2" && pwd)
	out=${3:-$root/usse2c}
	here=$(dirname "$0")
	libdir=$root/usr/lib/arm-linux-gnueabihf
	cc="clang-18 --target=armv7a-linux-gnueabihf -mthumb -mfloat-abi=hard
		-mfpu=vfpv3-d16 -O1 -Wall -nostdlib -ffreestanding -fno-builtin
		-fno-stack-protector -DUSSE2C_GLIBC"
	# No libgcc in the sysroot: the compiler calls it for integer division.
	$cc -c "$here/usse2c.c" -o "$out.o"
	$cc -c "$here/start.S" -o "$out.start.o"
	clang-18 --target=armv7a-linux-gnueabihf -nostdlib -fuse-ld=lld -pie \
		-Wl,-z,notext -Wl,--dynamic-linker=/lib/ld-linux-armhf.so.3 \
		-Wl,-rpath-link,"$libdir" "$out.start.o" "$out.o" \
		"$libdir/libc.so.6" "$libdir/libgcc_s.so.1" -o "$out"
	rm -f "$out.o" "$out.start.o"
	echo "built $out"
	exit 0
fi
root=$1
out=${2:-$root/usse2c}
here=$(dirname "$0")
tc=$NDK/toolchains/llvm/prebuilt/linux-x86_64
crt=$tc/sysroot/usr/lib/arm-linux-androideabi/21
"$tc/bin/armv7a-linux-androideabi21-clang" -O1 -Wall -fno-stack-protector \
	-Wl,--hash-style=sysv -Wl,--pack-dyn-relocs=none -nostdlib \
	"$crt/crtbegin_dynamic.o" "$here/usse2c.c" "$crt/crtend_android.o" \
	-L"$root/system/lib" -lc -ldl -o "$out"
echo "built $out"
