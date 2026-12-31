/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright © 2026 Joseph Telaak
 *
 * mainline gma500 (7.3) on an older kernel (Linux 6.8 or newer), for the
 * DKMS build of Cedarview's gma500_gfx. drm/ci/compat-gma500.sh writes
 * gma500_compat_probe.h from the kernel's headers and edits the few
 * declarations a header can't reach; each shim here is guarded by a probe,
 * never a version test (docs/KERNELS.md).
 */
#ifndef GMA500_COMPAT_H
#define GMA500_COMPAT_H

#include <linux/mm.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#include "gma500_compat_probe.h"

/* 7.0: allocate by type, GFP_KERNEL unless given */
#ifndef GMA500_HAVE_KZALLOC_OBJ
#define gma500_compat_kzalloc_obj(p, gfp, ...) ({ \
	typeof(p) *__obj = kzalloc(sizeof(p), gfp); \
	__obj; \
})
#define kzalloc_obj(p, ...) gma500_compat_kzalloc_obj(p, ##__VA_ARGS__, GFP_KERNEL)
#define gma500_compat_kmalloc_obj(p, gfp, ...) ({ \
	typeof(p) *__obj = kmalloc(sizeof(p), gfp); \
	__obj; \
})
#define kmalloc_obj(p, ...) gma500_compat_kmalloc_obj(p, ##__VA_ARGS__, GFP_KERNEL)
#define gma500_compat_kzalloc_objs(p, n, gfp, ...) ({ \
	typeof(p) *__obj = kcalloc(n, sizeof(p), gfp); \
	__obj; \
})
#define kzalloc_objs(p, n, ...) gma500_compat_kzalloc_objs(p, n, ##__VA_ARGS__, GFP_KERNEL)
#define gma500_compat_kmalloc_objs(p, n, gfp, ...) ({ \
	typeof(p) *__obj = kmalloc_array(n, sizeof(p), gfp); \
	__obj; \
})
#define kmalloc_objs(p, n, ...) gma500_compat_kmalloc_objs(p, n, ##__VA_ARGS__, GFP_KERNEL)
#endif

/* 6.18: the unbound system workqueue's new name */
#ifndef GMA500_HAVE_SYSTEM_DFL_WQ
#define system_dfl_wq system_unbound_wq
#endif

/* 6.9: strscpy() into an array, sized by the compiler */
#ifndef GMA500_HAVE_STRSCPY_2ARG
#define gma500_compat_strscpy(dst, src, size, ...) ((strscpy)(dst, src, size))
#define strscpy(dst, src, ...) (gma500_compat_strscpy(dst, src, ##__VA_ARGS__, sizeof(dst)))
#endif

/* 7.0: the page offset within a mapping */
#ifndef GMA500_HAVE_LINEAR_PAGE_DELTA
#define linear_page_delta(vma, addr) (((addr) - (vma)->vm_start) >> PAGE_SHIFT)
#endif

#endif
