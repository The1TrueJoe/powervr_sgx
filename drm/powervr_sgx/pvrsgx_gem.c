// SPDX-License-Identifier: GPL-2.0-only
/* Copyright © 2026 Joseph Telaak */

#include <drm/drm_gem.h>
#include <drm/drm_prime.h>
#include <drm/drm_print.h>
#include <drm/drm_vma_manager.h>

#include <linux/dma-buf.h>
#include <linux/pagemap.h>
#include <linux/sizes.h>
#include <linux/slab.h>

#include <uapi/drm/powervr_sgx_drm.h>

#include "pvrsgx_drv.h"
#include "pvrsgx_gem.h"

/* The GPU has 32-bit physical addresses and a 4 GiB address space. */
#define PVRSGX_BO_MAX_SIZE	SZ_1G

/* A code object's contents are validated: no other way to reach them. */
static struct dma_buf *pvrsgx_gem_export(struct drm_gem_object *obj, int flags)
{
	if (to_pvrsgx_bo(obj)->flags & DRM_POWERVR_SGX_BO_CODE)
		return ERR_PTR(-EPERM);
	return drm_gem_prime_export(obj, flags);
}

/* Most pages a CPU fault maps at once. */
#define PVRSGX_PREFAULT_MAX	(SZ_1M >> PAGE_SHIFT)

/*
 * The shmem helper's fault maps one page, and its write-notify takes a second
 * fault on the first write to each: about 12 us a page on a CE5300, more than
 * zeroing it. Map pages writable, and like readahead, map more after the
 * faulting one while the faults run on: a fault on the page after the last
 * one mapped doubles the pages, to 1 MB; any other maps one. A writer that
 * goes through a buffer takes a few faults per megabyte, a sparse one no more
 * mapping than before. The pages are pinned while mapped, and marked dirty
 * when they go back (pvrsgx_gem_mmap).
 */
static vm_fault_t pvrsgx_gem_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct drm_gem_object *obj = vma->vm_private_data;
	struct drm_gem_shmem_object *shmem = to_drm_gem_shmem_obj(obj);
	struct pvrsgx_bo *bo = to_pvrsgx_bo(obj);
	pgoff_t first = vmf->pgoff - vma->vm_pgoff, n = obj->size >> PAGE_SHIFT;
	unsigned long addr = vmf->address & PAGE_MASK;
	vm_fault_t ret = VM_FAULT_SIGBUS;
	pgoff_t i, last;

	dma_resv_lock(obj->resv, NULL);
	if (first >= n || drm_WARN_ON_ONCE(obj->dev, !shmem->pages))
		goto out;
	if (first == bo->fault_next && bo->fault_pages)
		bo->fault_pages = min_t(unsigned int, 2 * bo->fault_pages, PVRSGX_PREFAULT_MAX);
	else
		bo->fault_pages = 1;
	last = min3(n, first + bo->fault_pages,
		    first + ((vma->vm_end - addr) >> PAGE_SHIFT));
	ret = vmf_insert_pfn(vma, addr, page_to_pfn(shmem->pages[first]));
	/* The rest only while they map: an error is the faulting page's. */
	for (i = first + 1; i < last && ret == VM_FAULT_NOPAGE; i++) {
		addr += PAGE_SIZE;
		if (vmf_insert_pfn(vma, addr, page_to_pfn(shmem->pages[i])) != VM_FAULT_NOPAGE)
			break;
	}
	bo->fault_next = i;
out:
	dma_resv_unlock(obj->resv);
	return ret;
}

static void pvrsgx_gem_vm_open(struct vm_area_struct *vma)
{
	drm_gem_shmem_vm_ops.open(vma);
}

static void pvrsgx_gem_vm_close(struct vm_area_struct *vma)
{
	drm_gem_shmem_vm_ops.close(vma);
}

/* No pfn_mkwrite: without it, the mapping's pages are writable from the start. */
static const struct vm_operations_struct pvrsgx_gem_vm_ops = {
	.fault = pvrsgx_gem_fault,
	.open = pvrsgx_gem_vm_open,
	.close = pvrsgx_gem_vm_close,
};

/* Every CPU mapping, the dma-buf's included, needs ALLOW_CPU_ACCESS. */
static int pvrsgx_gem_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
	struct drm_gem_shmem_object *shmem = to_drm_gem_shmem_obj(obj);
	int err;

	if (!(to_pvrsgx_bo(obj)->flags & DRM_POWERVR_SGX_BO_ALLOW_CPU_ACCESS))
		return -EINVAL;
	err = drm_gem_shmem_object_mmap(obj, vma);
	if (err || drm_gem_is_imported(obj))
		return err;
	/* Writes through it aren't tracked a page at a time: all are dirty. */
	dma_resv_lock(obj->resv, NULL);
	shmem->pages_mark_dirty_on_put = true;
	dma_resv_unlock(obj->resv);
	return 0;
}

static void pvrsgx_gem_free(struct drm_gem_object *obj)
{
	struct pvrsgx_bo *bo = to_pvrsgx_bo(obj);

	if (drm_gem_is_imported(obj) && !iosys_map_is_null(&bo->import_map))
		dma_buf_vunmap_unlocked(obj->import_attach->dmabuf, &bo->import_map);
	drm_gem_shmem_object_free(obj);
}

/*
 * For fdinfo's memory stats: resident once it has pages (an import, its
 * exporter's). Nothing is purgeable: the uAPI has no madvise. Active, the core
 * reads from the reservation, where jobs' fences are only bookkeeping.
 */
static enum drm_gem_object_status pvrsgx_gem_status(struct drm_gem_object *obj)
{
	if (drm_gem_is_imported(obj) || READ_ONCE(to_drm_gem_shmem_obj(obj)->pages))
		return DRM_GEM_OBJECT_RESIDENT;
	return 0;
}

static size_t pvrsgx_gem_rss(struct drm_gem_object *obj)
{
	return pvrsgx_gem_status(obj) & DRM_GEM_OBJECT_RESIDENT ? obj->size : 0;
}

static const struct drm_gem_object_funcs pvrsgx_gem_funcs = {
	.free = pvrsgx_gem_free,
	.export = pvrsgx_gem_export,
	.print_info = drm_gem_shmem_object_print_info,
	.pin = drm_gem_shmem_object_pin,
	.unpin = drm_gem_shmem_object_unpin,
	.get_sg_table = drm_gem_shmem_object_get_sg_table,
	.vmap = drm_gem_shmem_object_vmap,
	.vunmap = drm_gem_shmem_object_vunmap,
	.mmap = pvrsgx_gem_mmap,
	.status = pvrsgx_gem_status,
	.rss = pvrsgx_gem_rss,
	.vm_ops = &pvrsgx_gem_vm_ops,
};

struct drm_gem_object *pvrsgx_gem_create_object(struct drm_device *drm, size_t size)
{
	struct pvrsgx_bo *bo = kzalloc_obj(*bo);

	if (!bo)
		return ERR_PTR(-ENOMEM);
	bo->base.base.funcs = &pvrsgx_gem_funcs;
	/* The GPU doesn't snoop the CPU caches. */
	bo->base.map_wc = true;
	return &bo->base.base;
}

int pvrsgx_ioctl_create_bo(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_powervr_sgx_ioctl_create_bo_args *args = data;
	struct drm_gem_shmem_object *shmem;
	struct address_space *m;
	int err;

	if (args->_padding_c || (args->flags & ~PVRSGX_BO_FLAGS_MASK) ||
	    !args->size || !PAGE_ALIGNED(args->size) || args->size > PVRSGX_BO_MAX_SIZE)
		return -EINVAL;
	if ((args->flags & DRM_POWERVR_SGX_BO_CODE) &&
	    (args->flags & DRM_POWERVR_SGX_BO_ALLOW_CPU_ACCESS))
		return -EINVAL;

	shmem = drm_gem_shmem_create(drm, args->size);
	if (IS_ERR(shmem))
		return PTR_ERR(shmem);
	to_pvrsgx_bo(&shmem->base)->flags = args->flags;
	/* Pages the GPU can address; shmem's RETRY_MAYFAIL and NOWARN stay. */
	m = shmem->base.filp->f_mapping;
	mapping_set_gfp_mask(m, (mapping_gfp_mask(m) & ~__GFP_HIGHMEM) | __GFP_DMA32);
	/*
	 * Without x86's write-combined linear map the zeroing's lines stay dirty:
	 * clean them now, before any write through a write-combined mapping.
	 */
	if (!IS_ENABLED(CONFIG_X86)) {
		struct sg_table *sgt = drm_gem_shmem_get_pages_sgt(shmem);

		if (IS_ERR(sgt)) {
			drm_gem_object_put(&shmem->base);
			return PTR_ERR(sgt);
		}
	}

	err = drm_gem_handle_create(file, &shmem->base, &args->handle);
	drm_gem_object_put(&shmem->base);
	return err;
}

int pvrsgx_ioctl_get_bo_mmap_offset(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_powervr_sgx_ioctl_get_bo_mmap_offset_args *args = data;
	struct drm_gem_object *obj;
	int err;

	if (args->_padding_4)
		return -EINVAL;

	obj = drm_gem_object_lookup(file, args->handle);
	if (!obj)
		return -ENOENT;
	if (!(to_pvrsgx_bo(obj)->flags & DRM_POWERVR_SGX_BO_ALLOW_CPU_ACCESS)) {
		err = -EINVAL;
		goto out;
	}
	err = drm_gem_create_mmap_offset(obj);
	if (!err)
		args->offset = drm_vma_node_offset_addr(&obj->vma_node);
out:
	drm_gem_object_put(obj);
	return err;
}

#if IS_ENABLED(CONFIG_DRM_POWERVR_SGX_KUNIT_TEST)
#include "tests/pvrsgx_gem_test.c"
#endif
