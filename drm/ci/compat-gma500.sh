#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
#
# Probe a kernel's headers for what the carried gma500 (mainline 7.3's) needs
# and write ../gma500_compat_probe.h, which drm/compat/gma500_compat.h reads:
#
#   compat-gma500.sh <kernel source or headers> <gma500 dir>
set -eu
K=$1
D=$2
I=$K/include
for i in "$K/source/include" "$(dirname "$K")/source/include"; do
	[ ! -f "$I/drm/drm_drv.h" ] && [ -f "$i/drm/drm_drv.h" ] && I=$i
done
P=$D/../gma500_compat_probe.h
echo "/* drm/ci/compat-gma500.sh's probe of $K */" > "$P"
flat() {
	for f in "$@"; do [ ! -f "$I/$f" ] || cat "$I/$f"; done | tr '\n\t' '  ' | tr -s ' '
}
probe() {
	name=$1
	pat=$2
	shift 2
	if flat "$@" | grep -Eq -- "$pat"; then
		echo "#define GMA500_HAVE_$name 1" >> "$P"
	fi
}

# Calls a header can bridge (drm/compat/gma500_compat.h reads these)
probe KZALLOC_OBJ 'define kzalloc_obj\(' linux/slab.h
probe SYSTEM_DFL_WQ 'system_dfl_wq;' linux/workqueue.h
probe STRSCPY_2ARG 'sized_strscpy' linux/string.h
probe LINEAR_PAGE_DELTA 'linear_page_delta\(' linux/pagemap.h

# What it can't: declarations and definitions in gma500's own files, edited in the copy.
# The fbdev console: 7.0's client API (drm_client_buffer_create()) is the only one the
# carried fbdev.c speaks. Without it the copy has no fbdev emulation (KMS and the GPU
# work; the text console doesn't).
if ! flat drm/drm_client.h | grep -Eq 'drm_client_buffer_create\('; then
	sed -i '/CONFIG_DRM_FBDEV_EMULATION) *+= *fbdev.o/d' "$D/Makefile"
	sed -i 's/\.fbdev_probe = [A-Za-z_]*/.name = DRIVER_NAME/' "$D/psb_drv.h"
	sed -i 's/^\tdrm_client_setup(dev, NULL);$//' "$D/psb_drv.c"
	echo "#define GMA500_NO_FBDEV 1" >> "$P"
fi
[ -f "$I/drm/clients/drm_client_setup.h" ] || sed -i '/<drm\/clients\/drm_client_setup.h>/d' "$D/psb_drv.c"
# connector mode_valid() took a non-const mode before 6.15
if ! flat drm/drm_modeset_helper_vtables.h | grep -Eq 'mode_valid\)\(struct drm_connector \*connector, const struct drm_display_mode \*mode\)'; then
	perl -0pi -e 's/(struct drm_connector \*\w+,\s*)const (struct drm_display_mode \*\w+\))/$1$2/g' "$D"/*.[ch]
fi
# fb_create() took no format info before 6.17
if ! flat drm/drm_mode_config.h | grep -Eq 'fb_create\)\(struct drm_device \*dev, struct drm_file \*file_priv, const struct drm_format_info \*info'; then
	perl -0pi -e 's/(psb_user_framebuffer_create\(struct drm_device \*dev, struct drm_file \*filp,)\s*const struct drm_format_info \*info,/$1/; s/(const struct drm_mode_fb_cmd2 \*cmd\)\n\{\n)/$1\tconst struct drm_format_info *info = drm_get_format_info(dev, cmd);\n\n/; s/drm_gem_fb_create\(dev, filp, info, cmd\)/drm_gem_fb_create(dev, filp, cmd)/' "$D/framebuffer.c"
fi
[ -f "$K/arch/x86/include/asm/cpuid/api.h" ] || [ -f "$I/../arch/x86/include/asm/cpuid/api.h" ] || [ -f "$I/asm/cpuid/api.h" ] ||
	sed -i 's|<asm/cpuid/api.h>|<asm/processor.h>|' "$D/mmu.c"
# FOP_UNSIGNED_OFFSET (6.12): before it the DRM core sets FMODE_UNSIGNED_OFFSET itself
flat linux/fs.h | grep -q 'fop_flags' || sed -i '/\.fop_flags = FOP_UNSIGNED_OFFSET,/d' "$D/psb_drv.c"
