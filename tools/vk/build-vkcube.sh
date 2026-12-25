#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
#
# Build Khronos vkcube (Vulkan-Tools cube/cube.c, unchanged) for the sgx Vulkan driver's
# checks, with the Wayland and VK_KHR_display presentation it has on Linux:
#
#   tools/vk/build-vkcube.sh SRC OUT [native|armhf]
#
# SRC is a Vulkan-Tools checkout, OUT the program to write. native is the PC's cc (the
# emulator's runs); armhf is zig cc for Debian's armhf glibc (a board under Weston, or on
# its own display through VK_KHR_display). vkcube opens libvulkan.so.1 and
# libwayland-client.so.0 itself (dlopen), so it links against nothing but libc.
#
# Needs: the Vulkan headers ($VK_INCLUDE: a Mesa tree's include directory), and the Wayland
# protocols, headers and scanner ($WL_SYSROOT: a root with Debian's Wayland files, for armhf
# Debian's armhf ones).
set -eu
SRC=$1
OUT=$2
TARGET=${3:-native}
VK_INCLUDE=${VK_INCLUDE:?the Vulkan headers: the include directory of a Mesa tree}
WL_SYSROOT=${WL_SYSROOT:?a root with the Wayland protocols, headers and wayland-scanner}
SCANNER=$WL_SYSROOT/usr/bin/wayland-scanner
PROTOCOLS=$WL_SYSROOT/usr/share/wayland-protocols
GEN=$(dirname "$OUT")/vkcube-gen-$TARGET

mkdir -p "$GEN"
"$SCANNER" private-code "$WL_SYSROOT/usr/share/wayland/wayland.xml" "$GEN/wayland-client.c"
"$SCANNER" private-code "$PROTOCOLS/stable/xdg-shell/xdg-shell.xml" "$GEN/xdg-shell-code.c"
"$SCANNER" client-header "$PROTOCOLS/stable/xdg-shell/xdg-shell.xml" \
	"$GEN/xdg-shell-client-header.h"
"$SCANNER" private-code \
	"$PROTOCOLS/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml" \
	"$GEN/xdg-decoration-code.c"
"$SCANNER" client-header \
	"$PROTOCOLS/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml" \
	"$GEN/xdg-decoration-client-header.h"

case $TARGET in
native) CC="cc" ;;
armhf) CC="zig cc -target arm-linux-gnueabihf.2.38 -mcpu=cortex_a8" ;;
*) echo "build-vkcube: target native or armhf" >&2; exit 1 ;;
esac
# (the Wayland headers after the compiler's own: only wayland-client's are taken from there)
$CC -O2 -std=gnu99 -DVK_USE_PLATFORM_WAYLAND_KHR -DVK_USE_PLATFORM_DISPLAY_KHR \
	-I"$VK_INCLUDE" -I"$GEN" -I"$SRC/cube" -idirafter "$WL_SYSROOT/usr/include" \
	"$SRC/cube/cube.c" "$GEN/wayland-client.c" "$GEN/xdg-shell-code.c" \
	"$GEN/xdg-decoration-code.c" -o "$OUT" -lm -ldl -lpthread
echo "build-vkcube: $OUT"
