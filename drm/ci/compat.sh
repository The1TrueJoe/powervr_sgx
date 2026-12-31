#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
#
# The driver targets drm-misc-next. For an older kernel (Linux 6.8 or newer),
# make a copy of its sources build there (never upstream):
#
#   compat.sh <kernel source or headers> <driver dir>
#
# It probes the kernel's headers, not its version, since stable kernels
# backport API changes. Struct initializers get small patches. Calls go
# through drm/compat/pvrsgx_compat.h, which the copy's Makefile then
# force-includes with the probe results; a kernel that needs none of it
# (7.0 or newer) gets no header. docs/KERNELS.md lists every change.
set -eu
K=$1
D=$2
HERE=$(cd "$(dirname "$0")" && pwd)
# drm/compat in a checkout; next to this script in a DKMS tree
C=$HERE/../compat
[ -f "$C/pvrsgx_compat.h" ] || C=$HERE
# Debian's headers package keeps the arch-independent include/ in the
# -common tree, linked as source next to build.
# Cedarview's DKMS tree also has gma500: probed in the same pass
[ ! -d "$D/gma500" ] || sh "$HERE/compat-gma500.sh" "$K" "$D/gma500"
I=$K/include
for i in "$K/source/include" "$(dirname "$K")/source/include"; do
	[ ! -f "$I/drm/drm_drv.h" ] && [ -f "$i/drm/drm_drv.h" ] && I=$i
done

# A header with its whitespace squeezed, so a declaration is one line.
flat() {
	for f in "$@"; do [ ! -f "$I/$f" ] || cat "$I/$f"; done | tr '\n\t' '  ' | tr -s ' '
}
has() {
	p=$1
	shift
	flat "$@" | grep -Eq -- "$p"
}

if ! has 'drm_gpuvm_resv_object_alloc\(' drm/drm_gpuvm.h ||
   ! has 'drm_sched_wqueue_start\(' drm/gpu_scheduler.h; then
	echo "compat: powervr_sgx needs Linux 6.8 or newer (drm_gpuvm's vm_bo helpers, the workqueue scheduler)" >&2
	exit 1
fi

if grep -q DRIVER_GEM_GPUVA "$I/drm/drm_drv.h" &&
   ! grep -q DRIVER_GEM_GPUVA "$D/pvrsgx_drv.c"; then
	echo ">> compat: DRIVER_GEM_GPUVA (kernel before 7.3)"
	patch -d "$D" -p5 --forward --batch < "$HERE/compat-gem-gpuva.patch"
fi

if ! sed -n '/^void dma_fence_init(/,/;/p' "$I/linux/dma-fence.h" | grep -q flags &&
   grep -q 'fence_seqno, 0);' "$D/pvrsgx_job.c"; then
	echo ">> compat: dma_fence_init() without flags (kernel before drm-misc-next 2026-11-19)"
	patch -d "$D" -p5 --forward --batch < "$HERE/compat-fence-flags.patch"
	# the KUnit test's fences, where the tests are built
	if [ -f "$D/tests/pvrsgx_job_test.c" ]; then
		patch -d "$D" -p5 --forward --batch < "$HERE/compat-fence-flags-tests.patch"
	fi
fi

# Before 6.14 DRM_IOCTL_VERSION warns about a driver without a date.
if has ' char \*date;' drm/drm_drv.h && ! grep -q '\.date = ' "$D/pvrsgx_drv.c"; then
	echo ">> compat: drm_driver.date (kernel before 6.14)"
	awk '/^static const struct drm_driver / { in_drm = 1 } /^};$/ { in_drm = 0 }
	     { print } in_drm && /^\t\.name = PVRSGX_DRIVER_NAME,$/ { print "\t.date = \"0\","; n++ }
	     END { if (n == 0) exit 1 }' "$D/pvrsgx_drv.c" > "$D/pvrsgx_drv.c.new"
	mv "$D/pvrsgx_drv.c.new" "$D/pvrsgx_drv.c"
fi

# Before 6.11 a platform driver's void remove() is remove_new().
if has 'int \(\*remove\)\(struct platform_device \*\);' linux/platform_device.h &&
   [ -f "$D/pvrsgx_of.c" ] && grep -q '^	\.remove = pvrsgx_of_remove,$' "$D/pvrsgx_of.c"; then
	echo ">> compat: platform_driver.remove_new (kernel before 6.11)"
	sed 's/^	\.remove = pvrsgx_of_remove,$/	.remove_new = pvrsgx_of_remove,/' "$D/pvrsgx_of.c" > "$D/pvrsgx_of.c.new"
	mv "$D/pvrsgx_of.c.new" "$D/pvrsgx_of.c"
fi

# The calls: one probe per change in pvrsgx_compat.h, true on drm-misc-next.
P=$D/pvrsgx_compat_probe.h.new
need=
probe() {
	name=$1
	shift
	if has "$@"; then
		echo "#define PVRSGX_HAVE_$name 1" >> "$P"
	else
		echo ">> compat: no $name"
		need=1
	fi
}
: > "$P"
probe FIELD_GET 'define field_get\(' linux/bitfield.h
probe KZALLOC_OBJ 'define kzalloc_obj\(' linux/slab.h
probe SYSTEM_DFL_WQ 'system_dfl_wq;' linux/workqueue.h
probe STRSCPY_2ARG 'sized_strscpy' linux/string.h
probe PCIM_IOMAP_REGION 'void __iomem \*pcim_iomap_region\(' linux/pci.h
probe IMPORT_NS_STRING 'define MODULE_IMPORT_NS\(ns\) MODULE_INFO\(import_ns, ns\)' linux/module.h
probe PM_GET_IF_ACTIVE_DEV 'int pm_runtime_get_if_active\(struct device \*dev\);' linux/pm_runtime.h
probe DBG_RATELIMITED 'define drm_dbg_ratelimited\(' drm/drm_print.h
probe GEM_IS_IMPORTED 'bool drm_gem_is_imported\(' drm/drm_gem.h
probe GEM_VMAP 'int drm_gem_vmap\(struct drm_gem_object \*obj' drm/drm_gem.h
probe SHMEM_VMAP_LOCKED 'int drm_gem_shmem_vmap_locked\(' drm/drm_gem_shmem_helper.h
probe SHMEM_REFCOUNT 'refcount_t pages_use_count;' drm/drm_gem_shmem_helper.h
probe DEV_SET_DMA_DEV 'void drm_dev_set_dma_dev\(' drm/drm_drv.h drm/drm_device.h
probe WEDGED_EVENT 'int drm_dev_wedged_event\(' drm/drm_drv.h
probe WEDGED_EVENT_INFO 'int drm_dev_wedged_event\([^;]*info\);' drm/drm_drv.h
probe GPUVM_BO_OBTAIN_LOCKED 'drm_gpuvm_bo_obtain_locked\(' drm/drm_gpuvm.h
probe GPUVM_MAP_REQ 'struct drm_gpuvm_map_req \{' drm/drm_gpuvm.h
probe SCHED_JOB_CLIENT_ID 'int drm_sched_job_init\([^;]*u64 drm_client_id\);' drm/gpu_scheduler.h
probe SCHED_START_ERRNO 'void drm_sched_start\(struct drm_gpu_scheduler \*sched, int errno\);' drm/gpu_scheduler.h
probe SCHED_INIT_ARGS 'int drm_sched_init\(struct drm_gpu_scheduler \*sched, const struct drm_sched_init_args \*args\);' drm/gpu_scheduler.h
probe SCHED_STAT_NO_HANG 'DRM_GPU_SCHED_STAT_NO_HANG' drm/gpu_scheduler.h
# Declared before modules could call it, so the exports say. A tree not built
# yet has no list; built in, the driver needs no export.
if [ -f "$K/Module.symvers" ] && ! grep -qw device_is_bound "$K/Module.symvers"; then
	echo ">> compat: no DEVICE_IS_BOUND"
	need=1
else
	echo "#define PVRSGX_HAVE_DEVICE_IS_BOUND 1" >> "$P"
fi
# which old drm_sched_start(): 6.12's takes no flag
if has 'void drm_sched_start\(struct drm_gpu_scheduler \*sched, bool full_recovery\);' drm/gpu_scheduler.h; then
	echo "#define PVRSGX_HAVE_SCHED_START_RECOVERY 1" >> "$P"
fi

if [ -z "$need" ]; then
	rm -f "$P"
	exit 0
fi
if grep -q pvrsgx_compat.h "$D/Makefile"; then
	mv "$P" "$D/pvrsgx_compat_probe.h"
	exit 0
fi
echo ">> compat: pvrsgx_compat.h"
{
	echo "/* SPDX-License-Identifier: GPL-2.0-only */"
	echo "/* drm/ci/compat.sh's probe of $(cat "$K/include/config/kernel.release" 2>/dev/null || basename "$(cd "$K" && pwd)") */"
	cat "$P"
} > "$D/pvrsgx_compat_probe.h"
rm -f "$P"
# a DKMS tree has them already
[ "$(cd "$C" && pwd -P)" = "$(cd "$D" && pwd -P)" ] || cp "$C/pvrsgx_compat.h" "$C/pvrsgx_compat.c" "$D/"
# the header first in the kbuild part; the object after the := object list
awk '/^obj-\$\(CONFIG_DRM_POWERVR_SGX\) / { print "powervr_sgx-y += pvrsgx_compat.o"; o = 1 }
	{ print }
	/^ifneq \(\$\(KERNELRELEASE\),\)$/ && !h { print "ccflags-y += -include $(src)/pvrsgx_compat.h"; h = 1 }
	END { if (!h || !o) exit 1 }' "$D/Makefile" > "$D/Makefile.new"
mv "$D/Makefile.new" "$D/Makefile"
