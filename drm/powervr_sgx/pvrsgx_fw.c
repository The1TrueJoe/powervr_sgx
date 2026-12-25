// SPDX-License-Identifier: GPL-2.0-only
/* Copyright © 2026 Joseph Telaak */

/*
 * Loading and starting the microkernel: the buffers, constants, PDS programs
 * and init scripts it needs.
 *
 * The host interface is version 1 of the microkernel's own
 * (DRM_POWERVR_SGX_FW_IF_V1). The microkernel file's header lists its entry
 * points and patch sites.
 */

#include <drm/drm_print.h>

#include <linux/bitfield.h>
#include <linux/crc32.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/ktime.h>
#include <linux/log2.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/seq_buf.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/string.h>

#include <uapi/drm/powervr_sgx_drm.h>

#include "pvrsgx_ccb.h"
#include "pvrsgx_core.h"
#include "pvrsgx_device.h"
#include "pvrsgx_fw.h"
#include "pvrsgx_fwif.h"
#include "pvrsgx_kobj.h"
#include "pvrsgx_mmu.h"
#include "pvrsgx_pds.h"

/* The microkernel file's header. */
#define UKFW_MAGIC0		0x35584753	/* "SGX5" */
#define UKFW_MAGIC1		0x4e524b55	/* "UKRN" */
#define UKFW_HEADER_MIN		0x60
#define UKFW_IF_MAJOR		1
#define UKFW_FEATURES		(PVRSGX_UKFW_CLEANUP_V2 | PVRSGX_UKFW_SECURE | \
				 PVRSGX_UKFW_DONE_SEQ | PVRSGX_UKFW_SINGLE_CONTEXT | \
				 PVRSGX_UKFW_VIS_RESULTS | PVRSGX_UKFW_SGX530_ZLS)
/* Bits 16-31: the microkernel's own build variants, nothing the host must know. */
#define UKFW_FEATURES_PRIVATE	GENMASK(31, 16)
#define UKFW_MAX_IMAGE		(CODE_ARENA_SIZE - PDS_BYTES - 0x10)

struct ukfw_header {
	__le32 magic[2];
	__le32 header_size;
	__le32 interface;
	__le32 features;
	__le32 image_size;
	__le32 image_crc32;
	__le32 n_entries;
	__le32 entries_off;
	__le32 n_patches;
	__le32 patches_off;
	__le32 core_rev;
	__le32 reserved[4];
	char build_id[32];
};

struct ukfw_pair {
	__le32 a, b;
};

enum ukfw_patch_value {
	UKFW_TA3DCTL = 1,
	UKFW_HOSTCTL,
	UKFW_CCBCTL,
	UKFW_CCB,
	UKFW_MISC,
	UKFW_PDTABLE,	/* single-context cores only */
};

/* The POWER command: data word 1. */
#define POWER_OFF			1

/* The microkernel's timer runs at 1 kHz. */
#define UKERNEL_TIMER_HZ	1000

/*
 * Where each buffer lives: its offset in the kernel data or code arena, and
 * its size.
 */
static const struct {
	bool code;
	u32 offset, size;
} layout[PVRSGX_FW_NBUF] = {
	[PVRSGX_FW_CCB] = { false, 0x0000, 0x2000 },
	[PVRSGX_FW_CCBCTL] = { false, 0x2000, 0x8 },
	[PVRSGX_FW_KICKER] = { false, 0x2010, 0x4 },
	[PVRSGX_FW_TA3DCTL] = { false, 0x3000, sizeof(struct pvrsgx_fw_ta3d_ctl) },
	/* Right after the control block, which fills 0x3000-0x30ff. */
	[PVRSGX_FW_HOSTCTL] = { false, 0x3100, 0x44 },
	[PVRSGX_FW_MISC] = { false, 0x3160, 0x54 },
	/* The image at 0, then the PDS programs from its end. */
	[PVRSGX_FW_UKERNEL] = { true, 0x0000, 0 },
	[PVRSGX_FW_PDS0] = { true, 0x000, 0x18 },
	[PVRSGX_FW_PDS1] = { true, 0x020, 0x38 },
	[PVRSGX_FW_PDS2] = { true, 0x060, 0x18 },
	[PVRSGX_FW_PDS3] = { true, 0x090, 0x100 },
	[PVRSGX_FW_PDS4] = { true, 0x190, 0x68 },
};

static_assert(0x3000 + sizeof(struct pvrsgx_fw_ta3d_ctl) <= 0x3100);

#define PDS_BYTES	0x200

#define DATA_ARENA_SIZE	0xe000
#define CODE_ARENA_SIZE	0xe000

/*
 * Real EDM init (docs/porting/cores/sgx530-edm-path.md): start the open
 * microkernel on a single-context core (the SGX530) through the §9 bare-DOUTU
 * launch folded into the real init. The §9 launch writes the task's code base
 * 15 with data-master 3, which makes it the EDM requestor, so EDMPROTECT admits
 * its stores (confirmed on hardware: the control block commits under EDMPROTECT).
 * The microkernel owns its own state; the host owns ui32InitStatus and does not
 * wait on it. Off by default; only a single-context core acts on it, so the
 * SGX545 path is unaffected.
 */
bool pvrsgx_edm_init;
module_param_named(edm_init, pvrsgx_edm_init, bool, 0444);
MODULE_PARM_DESC(edm_init, "Start the open microkernel via the §9 launch folded into real init (single-context cores)");

/* Bring-up probe (SGX530): a value for 0xa74 in place of the init script's (0 = the script's). */
static unsigned int probe_a74;
module_param(probe_a74, uint, 0444);
MODULE_PARM_DESC(probe_a74, "Bring-up (SGX530, SGX535): value written to 0xa74 at init instead of the script's (default 0, off)");
static unsigned int probe_a58, probe_clkgate;
module_param(probe_a58, uint, 0444);
MODULE_PARM_DESC(probe_a58, "Bring-up (SGX530, SGX535): event PDS enable value instead of the core's (default 0, off)");
module_param(probe_clkgate, uint, 0444);
MODULE_PARM_DESC(probe_clkgate, "Bring-up (SGX530, SGX535): CLKGATECTL value at start instead of the core's (default 0, off)");

/* Bring-up probe (SGX530): the EDM launch's event PDS data and info words (0 = the default). */
static unsigned int probe_edm_data, probe_edm_info;
module_param(probe_edm_data, uint, 0444);
MODULE_PARM_DESC(probe_edm_data, "Bring-up (SGX530 edm_init, SGX535): event PDS data word instead of 3 (default 0, off)");
module_param(probe_edm_info, uint, 0444);
MODULE_PARM_DESC(probe_edm_info, "Bring-up (SGX530 edm_init, SGX535): event PDS info word instead of 0x13d01 (default 0, off)");

/*
 * Bring-up traps (SGX535): unmapped addresses for the event program and for the
 * microkernel's code base, so a fault names the requestor that fetched them.
 */
static unsigned int probe_epds_base, probe_ukbase, probe_kicker_addr;
module_param(probe_epds_base, uint, 0444);
MODULE_PARM_DESC(probe_epds_base, "Bring-up (SGX535): event PDS base value instead of the event program's (default 0, off)");
module_param(probe_ukbase, uint, 0444);
MODULE_PARM_DESC(probe_ukbase, "Bring-up (SGX535): microkernel USE code base address instead of the kernel code heap's (default 0, off)");
module_param(probe_kicker_addr, uint, 0444);
MODULE_PARM_DESC(probe_kicker_addr, "Bring-up (SGX535): EVENT_KICKER address instead of the kicker word's (default 0, off)");

bool pvrsgx_probe_noprotect;
module_param_named(probe_noprotect, pvrsgx_probe_noprotect, bool, 0444);
MODULE_PARM_DESC(probe_noprotect, "Bring-up (SGX535): map the microkernel's data without EDM protection (default false)");

static bool probe_535(struct pvrsgx_device *sdev, unsigned int v)
{
	return IS_ENABLED(CONFIG_DRM_POWERVR_SGX_SGX535) && v && sdev->family->core == 535;
}

/* Bring-up probe (SGX530): extra init writes, reg,value pairs, after the core's script. */
static unsigned int probe_init[32];
static int probe_init_n;
module_param_array(probe_init, uint, &probe_init_n, 0444);
MODULE_PARM_DESC(probe_init, "Bring-up (SGX530, SGX535): reg,value pairs written after the init script (default none)");

/* The init-script probes: the SGX530's, and the SGX535's in bring-up. */
static bool probe_init_core(struct pvrsgx_device *sdev, unsigned int v)
{
	return v && (sdev->family->core == 530 ||
		     (IS_ENABLED(CONFIG_DRM_POWERVR_SGX_SGX535) && sdev->family->core == 535));
}

static u32 *fw_words(struct pvrsgx_device *sdev, enum pvrsgx_fw_buf b)
{
	return sdev->fw.cpu[b];
}

/* The TA3D control block as the microkernel left it (in-flight slot, PB state). */
void pvrsgx_fw_dump(struct seq_buf *sb, struct pvrsgx_device *sdev, unsigned int b,
		    const char *name)
{
	const u32 *w = fw_words(sdev, b);

	seq_buf_printf(sb, "%s @ 0x%08x:", name, sdev->fw.addr[b]);
	for (u32 i = 0; i < layout[b].size / 4; i++)
		seq_buf_printf(sb, "%s%08x", i % 8 ? " " : "\n  ", READ_ONCE(w[i]));
	seq_buf_puts(sb, "\n");
}

u32 pvrsgx_fw_hostctl(struct pvrsgx_device *sdev, unsigned int word)
{
	return READ_ONCE(fw_words(sdev, PVRSGX_FW_HOSTCTL)[word]);
}

void pvrsgx_fw_hostctl_set(struct pvrsgx_device *sdev, unsigned int word, u32 v)
{
	WRITE_ONCE(fw_words(sdev, PVRSGX_FW_HOSTCTL)[word], v);
}

/*
 * Fill one of the microkernel's limm placeholders (word 0 0x?dbeef, the value
 * bits of word 1 clear): bits 0-20 to word 0, 21-25 to word 1 bits 4-8, 26-31
 * to word 1 bits 12-17.
 */
static int fw_limm(struct pvrsgx_device *sdev, u32 off, u32 v)
{
	u32 *i = (u32 *)((u8 *)sdev->fw.cpu[PVRSGX_FW_UKERNEL] + off);
	bool ok = (i[0] & 0x1fffff) == 0xdbeef && !(i[1] & 0x0003f1f0);

	if (off > sdev->fw.image_size - 8 || !ok) {
		drm_err(&sdev->base, "%s: no patch placeholder at +0x%x\n", sdev->fw.name, off);
		return -EINVAL;
	}
	i[0] = (i[0] & 0xffe00000) | (v & 0x1fffff);
	i[1] = (i[1] & 0xfffc0e0f) | ((v >> 17) & 0x1f0) | ((v >> 26) << 12);
	return 0;
}

/*
 * The microkernel's control block, rebuilt at every start: after a reset it
 * must not find the previous run's render in flight.
 */
static void ta3dctl_fill(struct pvrsgx_device *sdev)
{
	struct pvrsgx_fw_ta3d_ctl *t = sdev->fw.cpu[PVRSGX_FW_TA3DCTL];
	struct pvrsgx_fw *f = &sdev->fw;

	memset(t, 0, sizeof(*t));
	t->self = f->addr[PVRSGX_FW_TA3DCTL];
	t->host_ctl = f->addr[PVRSGX_FW_HOSTCTL];
	t->ccb_ctl = f->addr[PVRSGX_FW_CCBCTL];
	t->ccb = f->addr[PVRSGX_FW_CCB];
	t->kernel_pd = pvrsgx_mmu_pd_addr(sdev->kernel_mmu);
	/* A fresh microkernel counts finished jobs from 0, and no earlier no-op. */
	WRITE_ONCE(sdev->done_seq, 0);
	WRITE_ONCE(sdev->noops_seen, READ_ONCE(sdev->noops_sent));
}

/*
 * The open microkernel's entry programs and patches, from its file header.
 * A PDS program it doesn't list enters where program 0 does: its event entry
 * dispatches every event itself.
 */
static int fw_build_open(struct pvrsgx_device *sdev)
{
	static const enum pvrsgx_fw_buf value_buf[] = {
		[UKFW_TA3DCTL] = PVRSGX_FW_TA3DCTL,
		[UKFW_HOSTCTL] = PVRSGX_FW_HOSTCTL,
		[UKFW_CCBCTL] = PVRSGX_FW_CCBCTL,
		[UKFW_CCB] = PVRSGX_FW_CCB,
		[UKFW_MISC] = PVRSGX_FW_MISC,
	};
	struct pvrsgx_fw *f = &sdev->fw;
	u32 entry[5];
	int err = 0;

	/* The header check guarantees program 0 is listed. */
	for (u32 i = 0; i < f->n_entries; i++)
		if (!f->entries[i][0])
			memset32(entry, f->entries[i][1], ARRAY_SIZE(entry));
	for (u32 i = 0; i < f->n_entries; i++)
		entry[f->entries[i][0]] = f->entries[i][1];
	for (u32 p = 0; p < ARRAY_SIZE(entry); p++)
		pvrsgx_pds_entry(sdev, PVRSGX_FW_PDS0 + p, entry[p]);

	for (u32 i = 0; i < f->n_patches && !err; i++) {
		u32 v = f->patches[i][1];

		if (v == UKFW_PDTABLE && !f->pdtable.pages) {
			drm_err(&sdev->base, "%s: a PD table patch on a multi-context core\n",
				f->name);
			return -EINVAL;
		}
		err = fw_limm(sdev, f->patches[i][0],
			      v == UKFW_PDTABLE ? f->pdtable.dev_addr : f->addr[value_buf[v]]);
	}
	if (err)
		return err;
	return 0;
}

/* Upload and patch the microkernel and assemble its entry programs. */
static int fw_build(struct pvrsgx_device *sdev, const u8 *image)
{
	struct pvrsgx_fw *f = &sdev->fw;

	memcpy(f->cpu[PVRSGX_FW_UKERNEL], image, f->image_size);

	return fw_build_open(sdev);
}

/* Copy n pairs at off of the file, or NULL if they run past its end. */
static u32 (*ukfw_table(const u8 *data, size_t size, u32 off, u32 n))[2]
{
	const struct ukfw_pair *src = (const void *)(data + off);
	u32 (*t)[2];

	if (!n || n > 64 || off > size || n * sizeof(*src) > size - off || !IS_ALIGNED(off, 4))
		return NULL;
	t = kmalloc_array(n, sizeof(*t), GFP_KERNEL);
	if (!t)
		return NULL;
	for (u32 i = 0; i < n; i++) {
		t[i][0] = le32_to_cpu(src[i].a);
		t[i][1] = le32_to_cpu(src[i].b);
	}
	return t;
}

/*
 * The microkernel file: check the header and take
 * its image and tables into f. -ENOENT if data is not one; on -EINVAL, *why
 * says what is wrong. f's tables and image are the caller's to free either way.
 */
static int ukfw_parse(const u8 *data, size_t size, struct pvrsgx_fw *f, const char **why)
{
	const struct ukfw_header *h = (const void *)data;
	u32 hsize, isize, iface;
	bool entry0 = false;

	if (size < UKFW_HEADER_MIN || le32_to_cpu(h->magic[0]) != UKFW_MAGIC0 ||
	    le32_to_cpu(h->magic[1]) != UKFW_MAGIC1)
		return -ENOENT;
	hsize = le32_to_cpu(h->header_size);
	isize = le32_to_cpu(h->image_size);
	iface = le32_to_cpu(h->interface);
	f->features = le32_to_cpu(h->features);
	*why = "bad sizes";
	if (hsize < UKFW_HEADER_MIN || !IS_ALIGNED(hsize, 8) || hsize > size ||
	    !isize || !IS_ALIGNED(isize, 8) || isize > size - hsize || isize > UKFW_MAX_IMAGE)
		return -EINVAL;
	*why = "interface or features not supported";
	if (iface >> 16 != UKFW_IF_MAJOR ||
	    (f->features & ~(UKFW_FEATURES | UKFW_FEATURES_PRIVATE)))
		return -EINVAL;
	*why = "image CRC mismatch";
	if (crc32_le(~0, data + hsize, isize) != ~le32_to_cpu(h->image_crc32))
		return -EINVAL;

	*why = "bad entry or patch table";
	f->n_entries = le32_to_cpu(h->n_entries);
	f->n_patches = le32_to_cpu(h->n_patches);
	f->entries = ukfw_table(data, size, le32_to_cpu(h->entries_off), f->n_entries);
	if (f->n_patches)
		f->patches = ukfw_table(data, size, le32_to_cpu(h->patches_off), f->n_patches);
	if (!f->entries || (f->n_patches && !f->patches))
		return -EINVAL;
	for (u32 i = 0; i < f->n_entries; i++) {
		if (f->entries[i][0] > 4 || f->entries[i][1] >= isize ||
		    !IS_ALIGNED(f->entries[i][1], 8))
			return -EINVAL;
		entry0 |= !f->entries[i][0];
	}
	for (u32 i = 0; i < f->n_patches; i++) {
		if (f->patches[i][0] > isize - 8 || !IS_ALIGNED(f->patches[i][0], 8) ||
		    f->patches[i][1] < UKFW_TA3DCTL || f->patches[i][1] > UKFW_PDTABLE)
			return -EINVAL;
	}
	if (!entry0)
		return -EINVAL;

	f->image_size = isize;
	f->image = kmemdup(data + hsize, isize, GFP_KERNEL);
	return f->image ? 0 : -ENOMEM;
}

static int ukfw_load(struct pvrsgx_device *sdev, const struct firmware *fw)
{
	const struct ukfw_header *h = (const void *)fw->data;
	struct pvrsgx_fw *f = &sdev->fw;
	const char *why = "";
	u32 iface;
	int err;

	err = ukfw_parse(fw->data, fw->size, f, &why);
	if (err == -EINVAL)
		drm_err(&sdev->base, "%s: %s\n", f->name, why);
	if (err)
		return err;
	/*
	 * Secure mode keeps the firmware out of every client directory, which a
	 * single-context core can't do: there the image must not claim it.
	 */
	if (pvrsgx_core_single_context(sdev->family)) {
		if ((f->features & (PVRSGX_UKFW_SECURE | PVRSGX_UKFW_SINGLE_CONTEXT)) !=
		    PVRSGX_UKFW_SINGLE_CONTEXT) {
			drm_err(&sdev->base, "%s: not an image for a single-context core\n",
				f->name);
			return -EINVAL;
		}
	} else if (f->features & PVRSGX_UKFW_SINGLE_CONTEXT) {
		drm_err(&sdev->base, "%s: an image for a single-context core\n", f->name);
		return -EINVAL;
	} else if (!(f->features & PVRSGX_UKFW_SECURE)) {
		drm_err(&sdev->base, "%s: not a secure-mode image; clients would reach the firmware\n",
			f->name);
		return -EINVAL;
	}
	iface = le32_to_cpu(h->interface);
	if (h->core_rev && le32_to_cpu(h->core_rev) != sdev->core_rev)
		drm_warn(&sdev->base, "%s: validated on core revision 0x%x, this is 0x%x\n",
			 f->name, le32_to_cpu(h->core_rev), sdev->core_rev);
	drm_info(&sdev->base, "%s: open microkernel %.32s, interface %u.%u, features 0x%x\n",
		 f->name, h->build_id, iface >> 16, iface & 0xffff, f->features);
	return 0;
}

/*
 * Single-context cores: the microkernel loads list 0 from this table, by the
 * slot a HW context names, so no directory address it loads is GPU-writable.
 * Read-only on the GPU, between the code arena and the kernel code objects.
 * Every slot no VM holds names the firmware's directory.
 */
#define PDTABLE_OFFSET	0xf000
#define PDTABLE_SLOTS	(SGX_MMU_PAGE_SIZE / sizeof(u32))

/* The PD table sits past the code arena, inside the kernel code heap's first 64 KiB. */
static_assert(PDTABLE_OFFSET >= CODE_ARENA_SIZE);
static_assert(SZ_64K - SGX_MMU_PAGE_SIZE >= PDTABLE_OFFSET);

static int pdtable_init(struct pvrsgx_device *sdev)
{
	struct pvrsgx_fw *f = &sdev->fw;
	int err;

	if (!pvrsgx_core_single_context(sdev->family))
		return 0;
	err = pvrsgx_kmem_alloc(sdev, &f->pdtable,
				pvrsgx_heaps(sdev)->kernel_code.base + PDTABLE_OFFSET,
				SGX_MMU_PAGE_SIZE, SGX_MMU_PTE_READONLY, 0);
	if (err)
		return err;
	memset32(f->pdtable.cpu, pvrsgx_mmu_pd_addr(sdev->kernel_mmu), PDTABLE_SLOTS);
	return 0;
}

/* A slot naming directory pd, for a new VM; its HW contexts carry the slot. */
int pvrsgx_fw_pd_slot_get(struct pvrsgx_device *sdev, u32 pd)
{
	int slot = ida_alloc_range(&sdev->fw.pd_slots, 1, PDTABLE_SLOTS - 1, GFP_KERNEL);

	if (slot < 0)
		return slot;
	WRITE_ONCE(((u32 *)sdev->fw.pdtable.cpu)[slot], pd);
	/* In memory before any command names the slot. */
	wmb();
	/* And not a stale line in the GPU's data cache, should the table be read through it. */
	mutex_lock(&sdev->ccb_lock);
	sdev->fw.cache_control |= PVRSGX_CC_INVAL_DATA;
	mutex_unlock(&sdev->ccb_lock);
	return slot;
}

/* The VM is gone: its slot names the firmware's directory again. */
void pvrsgx_fw_pd_slot_put(struct pvrsgx_device *sdev, int slot)
{
	WRITE_ONCE(((u32 *)sdev->fw.pdtable.cpu)[slot], pvrsgx_mmu_pd_addr(sdev->kernel_mmu));
	/* The slot names the firmware's directory before another VM can take it. */
	wmb();
	ida_free(&sdev->fw.pd_slots, slot);
}

/*
 * Bring-up probe (SGX530, default off): map one page at this firmware-heap
 * address, word i holding PROBE_KPAGE_WORD(i), an address in the unmapped hole
 * below the kernel code heap; the hang dump prints the words that changed. A
 * read of the page then shows up as a fault at the word's value.
 */
static unsigned int probe_kpage;
module_param(probe_kpage, uint, 0444);
MODULE_PARM_DESC(probe_kpage, "Bring-up (SGX530, SGX535): firmware-heap address to map a patterned page at (default 0, off)");
/* With bit 0 of probe_kpage set: every word of the page is this value instead. */
static unsigned int probe_kpage_fill;
module_param(probe_kpage_fill, uint, 0444);
MODULE_PARM_DESC(probe_kpage_fill, "Bring-up (SGX530, SGX535): with probe_kpage bit 0 set, the value of every word of its page (default 0)");

static int probe_kpage_init(struct pvrsgx_device *sdev)
{
	struct pvrsgx_kmem *km = &sdev->fw.probe_kpage;
	int err;

	if (!probe_init_core(sdev, probe_kpage))
		return 0;
	err = pvrsgx_kmem_alloc(sdev, km, probe_kpage & ~(SGX_MMU_PAGE_SIZE - 1),
				SGX_MMU_PAGE_SIZE, 0, 0);
	if (err)
		return err;
	for (u32 i = 0; i < SGX_MMU_PAGE_SIZE / 4; i++)
		((u32 *)km->cpu)[i] = probe_kpage & 1 ? probe_kpage_fill : PROBE_KPAGE_WORD(i);
	sdev->fw.probe_kpage_fill = probe_kpage & 1;
	sdev->fw.probe_kpage_val = probe_kpage_fill;
	drm_warn(&sdev->base, "probe: page at 0x%08x, %s 0x%08x\n", km->dev_addr,
		 probe_kpage & 1 ? "every word" : "word 0", ((u32 *)km->cpu)[0]);
	return 0;
}

/* The arenas and the built image, once the file is loaded. */
static int fw_arenas(struct pvrsgx_device *sdev)
{
	const struct pvrsgx_heap_layout *h = pvrsgx_heaps(sdev);
	struct pvrsgx_fw *f = &sdev->fw;
	u32 pds_base;
	int err;

	f->interface = DRM_POWERVR_SGX_FW_IF_V1;

	/*
	 * The PTE flags: data read-write and EDM-protected where the core allows
	 * it, code read-only.
	 */
	err = pvrsgx_kmem_alloc(sdev, &f->data, h->kernel_data.base, DATA_ARENA_SIZE,
				SGX_MMU_PTE_CACHECONSISTENT |
				(pvrsgx_data_edmprotect(sdev->family) ?
				 SGX_MMU_PTE_EDMPROTECT : 0), 0);
	if (err)
		return err;
	err = pvrsgx_kmem_alloc(sdev, &f->code, h->kernel_code.base, CODE_ARENA_SIZE,
				SGX_MMU_PTE_READONLY, 0);
	if (err)
		return err;
	err = pdtable_init(sdev);
	err = err ?: probe_kpage_init(sdev);
	if (err)
		return err;

	pds_base = ALIGN(f->image_size, 0x10);
	for (int b = 0; b < PVRSGX_FW_NBUF; b++) {
		struct pvrsgx_kmem *km = layout[b].code ? &f->code : &f->data;
		u32 off = layout[b].offset;

		if (b >= PVRSGX_FW_PDS0 && b <= PVRSGX_FW_PDS4)
			off += pds_base;
		f->addr[b] = km->dev_addr + off;
		f->cpu[b] = (u8 *)km->cpu + off;
	}
	return fw_build(sdev, f->image);
}

int pvrsgx_fw_init(struct pvrsgx_device *sdev)
{
	struct pvrsgx_fw *f = &sdev->fw;
	const struct firmware *fw;
	int err;

	ida_init(&f->pd_slots);
	f->name = sdev->core->fw_name;
	err = request_firmware(&fw, f->name, sdev->base.dev);
	if (err) {
		drm_err(&sdev->base, "no microkernel: %s (%d)\n", f->name, err);
		return err;
	}
	err = ukfw_load(sdev, fw);
	if (err == -ENOENT)
		drm_err(&sdev->base, "%s: not a microkernel file\n", f->name);
	release_firmware(fw);
	if (err)
		return err;
	return fw_arenas(sdev);
}

void pvrsgx_fw_fini(struct pvrsgx_device *sdev)
{
	kfree(sdev->fw.entries);
	kfree(sdev->fw.patches);
	sdev->fw.entries = NULL;
	sdev->fw.patches = NULL;
	kfree(sdev->fw.image);
	sdev->fw.image = NULL;
	pvrsgx_kmem_free(sdev, &sdev->fw.probe_kpage);
	pvrsgx_kmem_free(sdev, &sdev->fw.pdtable);
	pvrsgx_kmem_free(sdev, &sdev->fw.code);
	pvrsgx_kmem_free(sdev, &sdev->fw.data);
	ida_destroy(&sdev->fw.pd_slots);
}

/* USE_CODE_BASE's data master for the pixel windows and for the microkernel's. */
#define USE_CODE_BASE_DM_PIXEL		1
#define USE_CODE_BASE_DM_UKERNEL	3

static u32 use_code_base(struct pvrsgx_device *sdev, u32 n)
{
	return sdev->cr->use_code_base0 + 4 * n;
}

/* A code base's value: the address in the core's unit, and the data master. */
static u32 use_code_base_val(struct pvrsgx_device *sdev, u64 addr, u32 dm)
{
	const struct pvrsgx_core_regs *cr = sdev->cr;

	return (u32)(addr >> cr->use_code_base_addr_shift) | dm << cr->use_code_base_dm_shift;
}

/*
 * The event program's address as the event PDS base register takes it. A core
 * without EDM_VERTEX_PDSADDR_FULL_RANGE holds 26 bits there, the 64 MiB above
 * PDS_EXEC_BASE that PDS code may lie in: taken as an offset from that base,
 * which is an assumption.
 */
static u32 event_pds_addr(struct pvrsgx_device *sdev)
{
	u32 a = sdev->fw.addr[PVRSGX_FW_PDS0] & ~0xfu;

	if (!(sdev->family->features & PVRSGX_FEATURE_EDM_VERTEX_PDSADDR_FULL_RANGE))
		a -= pvrsgx_heaps(sdev)->pds_pixel.base;
	return a;
}

/* The event PDS base the init script writes. */
static u32 event_pds_base_val(struct pvrsgx_device *sdev)
{
	if (IS_ENABLED(CONFIG_DRM_POWERVR_SGX_SGX535) && sdev->family->core == 535 &&
	    probe_epds_base)
		return probe_epds_base;
	return event_pds_addr(sdev);
}

/* Where the event PDS registers are a guess, the address must read back before any kick. */
static int check_event_pds(struct pvrsgx_device *sdev)
{
	u32 want = event_pds_base_val(sdev), got;

	if (!sdev->family->event_pds_guessed)
		return 0;
	got = sgx_rd(sdev, sdev->cr->event_pds_base);
	if (got != want) {
		drm_err(&sdev->base,
			"event PDS base 0x%04x reads 0x%08x, not 0x%08x; not starting the microkernel\n",
			sdev->cr->event_pds_base, got, want);
		return -EIO;
	}
	return 0;
}

/* Init script part 2: the core's script, then the bases. */
static int init_script_part2(struct pvrsgx_device *sdev)
{
	const struct pvrsgx_core_family *fam = sdev->family;
	const struct pvrsgx_heap_layout *h = pvrsgx_heaps(sdev);
	const struct pvrsgx_core_regs *cr = sdev->cr;
	struct pvrsgx_fw *f = &sdev->fw;
	int err;

	for (u32 i = 0; i < fam->num_init_regs; i++) {
		u32 val = fam->init_regs[i].val;

		if (probe_init_core(sdev, probe_a74) && fam->init_regs[i].reg == 0xa74) {
			drm_warn(&sdev->base, "probe: 0xa74 = 0x%08x\n", probe_a74);
			val = probe_a74;
		}
		sgx_wr(sdev, fam->init_regs[i].reg, val);
	}
	for (int i = 0; probe_init_core(sdev, probe_init_n) && i + 1 < probe_init_n; i += 2) {
		if (probe_init[i] >= 0x4000 || probe_init[i] & 3)
			continue;
		drm_warn(&sdev->base, "probe: init 0x%04x = 0x%08x\n",
			 probe_init[i], probe_init[i + 1]);
		sgx_wr(sdev, probe_init[i], probe_init[i + 1]);
	}
	/*
	 * Code bases 0-9 the pixel shader heap, 10-13 the vertex shader heap, 15
	 * ours. A client's PDS program can name any of them, so 14 is a second
	 * name for 0 rather than whatever it held.
	 */
	for (u32 i = 0; i < 10; i++)
		sgx_wr(sdev, use_code_base(sdev, PVRSGX_USSE_PIXEL_BASE_INDEX + i),
		       use_code_base_val(sdev, h->usse_pixel.base + (i << h->usse_window_log2),
					 USE_CODE_BASE_DM_PIXEL));
	sgx_wr(sdev, use_code_base(sdev, PVRSGX_USSE_SPARE_BASE_INDEX),
	       use_code_base_val(sdev, h->usse_pixel.base, USE_CODE_BASE_DM_PIXEL));
	for (u32 i = 0; i < 4; i++)
		sgx_wr(sdev, use_code_base(sdev, PVRSGX_USSE_VERTEX_BASE_INDEX + i),
		       use_code_base_val(sdev, h->usse_vertex.base + (i << h->usse_window_log2),
					 0));
	sgx_wr(sdev, use_code_base(sdev, PVRSGX_USSE_UKERNEL_BASE_INDEX),
	       use_code_base_val(sdev, IS_ENABLED(CONFIG_DRM_POWERVR_SGX_SGX535) &&
				 fam->core == 535 && probe_ukbase ? probe_ukbase :
				 h->kernel_code.base, USE_CODE_BASE_DM_UKERNEL));
	sgx_wr(sdev, cr->pds_exec_base, h->pds_pixel.base);
	sgx_wr_opt(sdev, cr->cr_b30, 0x100);	/* unnamed; its start value */
	sgx_wr(sdev, SGX_CR_EVENT_KICKER, probe_535(sdev, probe_kicker_addr) ?
	       probe_kicker_addr : f->addr[PVRSGX_FW_KICKER]);
	sgx_wr(sdev, cr->event_pds_base, event_pds_base_val(sdev));
	if (pvrsgx_core_edm_launch(sdev->family)) {
		/* §9 event-control words for the EDM launch (edm-path.md §2). */
		sgx_wr(sdev, cr->event_pds_data0,
		       probe_init_core(sdev, probe_edm_data) ? probe_edm_data : 3);
		sgx_wr(sdev, cr->event_pds_data1,
		       probe_init_core(sdev, probe_edm_info) ? probe_edm_info : 0x00013d01);
	} else {
		sgx_wr(sdev, cr->event_pds_data0, 1);
		sgx_wr(sdev, cr->event_pds_data1, 6);
	}
	/* Before the events are enabled, so a wrong guess starts nothing. */
	err = check_event_pds(sdev);
	if (err)
		return err;
	sgx_wr(sdev, cr->event_pds_enable,
	       probe_init_core(sdev, probe_a58) ? probe_a58 : cr->event_pds_enable_all);
	return 0;
}

static void deinit_script(struct pvrsgx_device *sdev)
{
	const struct pvrsgx_core_regs *cr = sdev->cr;

	sgx_wr(sdev, cr->event_pds_enable, 0);
	sgx_wr(sdev, cr->event_pds_base, 0);
	sgx_wr(sdev, cr->event_pds_data0, 0);
	sgx_wr(sdev, cr->event_pds_data1, 0);
	sgx_wr(sdev, use_code_base(sdev, PVRSGX_USSE_UKERNEL_BASE_INDEX), 0);
	sgx_wr(sdev, SGX_CR_EVENT_HOST_ENABLE, 0);
	sgx_wr(sdev, SGX_CR_EVENT_HOST_ENABLE2, 0);
	sgx_wr(sdev, SGX_CR_CLKGATECTL, 0);
	sgx_wr_opt(sdev, cr->clkgatectl2, 0);
}

/*
 * Every unit and the BIF into reset, the units first. The BIF then takes back
 * the reads they had in flight before it goes into reset too: a BIF reset with
 * reads outstanding can leave the next start's first fetch faulting.
 */
static void reset_drained(struct pvrsgx_device *sdev)
{
	const struct pvrsgx_core_regs *cr = sdev->cr;
	u32 m = SGX_CR_BIF_MEM_REQ_STAT_READS;
	u32 reads = 0, left = 0;

#if IS_ENABLED(CONFIG_DRM_POWERVR_SGX_SGX535)
	if (cr->bif_mem_req_stat_reads)
		m = cr->bif_mem_req_stat_reads;
#endif

	sgx_wr(sdev, SGX_CR_SOFT_RESET, cr->soft_reset_cores);
	sgx_rd(sdev, SGX_CR_SOFT_RESET);
	if (cr->bif_mem_req_stat) {
		reads = sgx_rd(sdev, cr->bif_mem_req_stat) & m;
		if (reads && read_poll_timeout(sgx_rd, left, !(left & m), 20, 10000, false,
					       sdev, cr->bif_mem_req_stat))
			drm_warn(&sdev->base, "BIF reset with %u reads in flight\n", left & m);
		left &= m;
	}
	drm_dbg_driver(&sdev->base, "reset: %u reads in flight, %u at the BIF reset\n",
		       reads, left);
	sgx_wr(sdev, SGX_CR_SOFT_RESET, cr->soft_reset_bif | cr->soft_reset_cores);
	sgx_rd(sdev, SGX_CR_SOFT_RESET);
}

/*
 * Start: clocks, init script part 1, reset, part 2, then the first event kick,
 * and the microkernel's init entry sets INIT_COMPLETE.
 */
#if IS_ENABLED(CONFIG_DRM_POWERVR_SGX_SGX535)
/*
 * Bring-up (sgx535.md, gate 3): a failed SGX535 start. The event PDS
 * registers, eight samples of the reads in flight (one stuck read, or a loop
 * that reads), and the control blocks, which show whether the microkernel ran.
 */
static void bringup_start_failed(struct pvrsgx_device *sdev)
{
	char *buf = kmalloc(SZ_4K, GFP_KERNEL), *p = buf, *line;
	struct pvrsgx_fw *f = &sdev->fw;
	u32 req[8];
	struct seq_buf sb;

	drm_info(&sdev->base,
		 "event program 0x%08x kicker 0x%08x; 0x0a58-0x0a70: %08x %08x %08x %08x %08x %08x %08x; BANK0 0x%08x\n",
		 event_pds_addr(sdev), sdev->fw.addr[PVRSGX_FW_KICKER],
		 sgx_rd(sdev, 0x0a58), sgx_rd(sdev, 0x0a5c), sgx_rd(sdev, 0x0a60),
		 sgx_rd(sdev, 0x0a64), sgx_rd(sdev, 0x0a68), sgx_rd(sdev, 0x0a6c),
		 sgx_rd(sdev, 0x0a70), sgx_rd(sdev, sdev->cr->bif_bank0));
	for (unsigned int i = 0; i < ARRAY_SIZE(req); i++) {
		req[i] = sgx_rd(sdev, SGX_CR_BIF_MEM_REQ_STAT);
		usleep_range(100, 200);
	}
	drm_info(&sdev->base, "MEM_REQ_STAT samples: %x %x %x %x %x %x %x %x; EVENT_TIMER 0x%08x\n",
		 req[0], req[1], req[2], req[3], req[4], req[5], req[6], req[7],
		 sgx_rd(sdev, SGX_CR_EVENT_TIMER));
	if (!buf)
		return;
	seq_buf_init(&sb, buf, SZ_4K);
	pvrsgx_fw_dump(&sb, sdev, PVRSGX_FW_TA3DCTL, "ta3dctl");
	pvrsgx_fw_dump(&sb, sdev, PVRSGX_FW_HOSTCTL, "hostctl");
	/* Stores that landed off their mark: the nonzero words below the control block. */
	seq_buf_printf(&sb, "nonzero below 0x%08x:", sdev->fw.addr[PVRSGX_FW_TA3DCTL]);
	for (u32 i = 0, *w = fw_words(sdev, PVRSGX_FW_CCB), n = 0; i < 0x3000 / 4 && n < 32; i++)
		if (READ_ONCE(w[i]))
			seq_buf_printf(&sb, "%s+%04x=%08x", n++ % 6 ? " " : "\n  ", i * 4,
				       READ_ONCE(w[i]));
	seq_buf_puts(&sb, "\n");
	if (f->probe_kpage.pages) {
		const u32 *w = f->probe_kpage.cpu;

		seq_buf_printf(&sb, "probe page @ 0x%08x, changed:", f->probe_kpage.dev_addr);
		for (u32 i = 0, n = 0; i < SGX_MMU_PAGE_SIZE / 4 && n < 48; i++)
			if (w[i] != (f->probe_kpage_fill ? f->probe_kpage_val :
				     PROBE_KPAGE_WORD(i)))
				seq_buf_printf(&sb, "%s+%03x=%08x", n++ % 6 ? " " : "\n  ",
					       i * 4, w[i]);
		seq_buf_puts(&sb, "\n");
	}
	while ((line = strsep(&p, "\n")))
		if (*line)
			drm_info(&sdev->base, "  %s\n", line);
	kfree(buf);
}
#endif

/*
 * EVENT_KICK, the kicker word and what it announces already in memory. A core
 * that reads that word through its data cache (PVRSGX_QUIRK_KICKER_DC_INVAL)
 * has the cache invalidated first, bounded at 1 ms and timed. What it
 * announces may already be in the GPU's hands, so it kicks either way:
 * -ETIMEDOUT says the kick may not be taken.
 */
int pvrsgx_fw_kick(struct pvrsgx_device *sdev)
{
	typeof(sdev->kick_inval) *k = &sdev->kick_inval;
	u64 t0, ns;
	int err = 0;
	u32 s, us;

	if (sdev->family->quirks & PVRSGX_QUIRK_KICKER_DC_INVAL) {
		t0 = ktime_get_ns();
		sgx_wr(sdev, SGX535_CR_DC_CTRL, SGX535_DC_CTRL_INIT | SGX535_DC_CTRL_INVAL);
		err = read_poll_timeout_atomic(sgx_rd, s, s & SGX_CR_EVENT_STATUS_DC_INVAL_DONE,
					       1, 1000, false, sdev, SGX_CR_EVENT_STATUS);
		ns = ktime_get_ns() - t0;
		sgx_wr(sdev, SGX_CR_EVENT_HOST_CLEAR, SGX_CR_EVENT_STATUS_DC_INVAL_DONE);
		if (err) {
			k->timeouts++;
		} else {
			k->min_ns = k->n ? min(k->min_ns, ns) : ns;
			k->max_ns = max(k->max_ns, ns);
			k->sum_ns += ns;
			k->n++;
			us = div_u64(ns, NSEC_PER_USEC);
			k->hist[min_t(u32, us ? ilog2(us) + 1 : 0, ARRAY_SIZE(k->hist) - 1)]++;
		}
	}
	sgx_wr(sdev, SGX_CR_EVENT_KICK, SGX_CR_EVENT_KICK_NOW);
	return err;
}

int pvrsgx_fw_start(struct pvrsgx_device *sdev)
{
	const struct pvrsgx_core_regs *cr = sdev->cr;
	u32 *hc = fw_words(sdev, PVRSGX_FW_HOSTCTL);
	bool first = !sdev->fw_started, was_powered = READ_ONCE(sdev->powered);
	int err;

	WRITE_ONCE(sdev->powered, true);

	/*
	 * A restart starts from a fresh image and empty arenas: the microkernel
	 * changes both as it runs, and a module reload (which recovers) is
	 * exactly this.
	 */
	if (!first) {
		sdev->fw_gen++;
		/*
		 * After a hang the clocks are on and the cores may be busy. After a
		 * clean stop (runtime suspend) they are gated and quiet already, and
		 * a register read there can hang the SoC.
		 */
		if (was_powered) {
			/* What an unload and reload (which recovers) does in between. */
			deinit_script(sdev);
			reset_drained(sdev);
			/* Behind gma500 bus mastering is the display's too: leave it. */
			if (sdev->pdev)
				pci_clear_master(sdev->pdev);
			fsleep(10000);
			if (sdev->pdev)
				pci_set_master(sdev->pdev);
		}
		memset(sdev->fw.data.cpu, 0, sdev->fw.data.size);
		memset(sdev->fw.code.cpu, 0, sdev->fw.code.size);
		err = fw_build(sdev, sdev->fw.image);
		if (err)
			return err;
		/*
		 * Nothing the old run pointed at matters any more. Freeing can take
		 * locks a fence waiter holds, so the reap work does it, not a reset.
		 */
		WRITE_ONCE(sdev->restarts, sdev->restarts + 1);
		queue_work(sdev->free_wq, &sdev->reap_work);
	}
	memset(hc, 0, layout[PVRSGX_FW_HOSTCTL].size);
	hc[HOSTCTL_UK_TIMER_CLOCK] = pvrsgx_clock_hz(sdev) / UKERNEL_TIMER_HZ;
	hc[HOSTCTL_FLAGS] = HOSTCTL_HOST_BGBLOCK;
	/* The power status starts clear at every start. */
	hc[HOSTCTL_POWER_STATUS] = 0;
	pvrsgx_ccb_reset(sdev);
	ta3dctl_fill(sdev);
	/* The first command invalidates the directory cache, keeping what a reap queued. */
	mutex_lock(&sdev->ccb_lock);
	sdev->fw.cache_control |= PVRSGX_CC_INVAL_BIF_PD;
	mutex_unlock(&sdev->ccb_lock);

	/* Every unit's clock gated automatically, but the DPM's: it stays on. */
	sgx_wr(sdev, SGX_CR_CLKGATECTL, probe_init_core(sdev, probe_clkgate) ? probe_clkgate :
	       (SGX_CLKG_ALL(cr->clkgatectl_units, SGX_CLKG_AUTO) & ~cr->clkgatectl_dpm) |
	       field_prep(cr->clkgatectl_dpm, SGX_CLKG_ON));
	sgx_wr_opt(sdev, cr->clkgatectl2, SGX_CLKG_ALL(cr->clkgatectl2_units, SGX_CLKG_AUTO));
	sgx_wr(sdev, cr->event_pds_enable, 0);
	sgx_wr(sdev, SGX_CR_EVENT_TIMER, 0);

	pvrsgx_reset(sdev, true);

	/*
	 * The init kick's count: the SGX535 doesn't take a kick with count 0, the
	 * count a reset leaves (PVRSGX_QUIRK_KICKER_SKIP_ZERO).
	 */
	*(u32 *)sdev->fw.cpu[PVRSGX_FW_KICKER] =
		IS_ENABLED(CONFIG_DRM_POWERVR_SGX_SGX535) && sdev->family->core == 535 ? 1 : 0;
	err = init_script_part2(sdev);
	if (err)
		return err;

	hc[HOSTCTL_INIT_STATUS] = 0;
	/* The image and the host control block are in memory before the kick. */
	wmb();
	/* The init kick; a core with one kick register (BRN_22934) takes it there. */
	if (cr->event_kick2)
		sgx_wr(sdev, cr->event_kick2, cr->event_kick2_now);
	else if (pvrsgx_fw_kick(sdev))
		drm_warn(&sdev->base, "init kick: data cache invalidate not done\n");

	if (pvrsgx_edm_init && pvrsgx_core_single_context(sdev->family)) {
		/*
		 * EDM real init (edm-path.md §2/§6): the init task runs under the §9
		 * launch, does its init, and ends. The one event entry dispatches on
		 * ui32InitStatus (0 = run init, non-zero = handlers); the microkernel
		 * normally sets it, but the host owns it here, so give the init task
		 * time to run, then the host writes INIT_COMPLETE and does NOT wait
		 * (the wait could never complete under the open model).
		 */
		msleep(20);
		if (sgx_rd(sdev, SGX_CR_BIF_INT_STAT) & cr->bif_int_stat_fault_req) {
			drm_err(&sdev->base,
				"microkernel did not start (EDM launch faulted: BIF int 0x%x fault 0x%x, event status 0x%x)\n",
				sgx_rd(sdev, SGX_CR_BIF_INT_STAT), sgx_rd(sdev, SGX_CR_BIF_FAULT),
				sgx_rd(sdev, SGX_CR_EVENT_STATUS));
			return -EIO;
		}
		WRITE_ONCE(hc[HOSTCTL_INIT_STATUS], HOSTCTL_INIT_COMPLETE);
		/* The flag is in memory before the next event dispatches on it. */
		wmb();
		drm_info(&sdev->base,
			 "EDM init: event status 0x%08x, BIF int 0x%x, timer 0x%08x\n",
			 sgx_rd(sdev, SGX_CR_EVENT_STATUS), sgx_rd(sdev, SGX_CR_BIF_INT_STAT),
			 sgx_rd(sdev, SGX_CR_EVENT_TIMER));
	} else {
		err = pvrsgx_poll(sdev, &hc[HOSTCTL_INIT_STATUS], HOSTCTL_INIT_COMPLETE,
				  HOSTCTL_INIT_COMPLETE, 500000);
		if (err) {
			u32 fault = sgx_rd(sdev, SGX_CR_BIF_FAULT), pde = 0, pte = 0;

			/* The firmware's own mapping of the faulting page, if it faulted. */
			pvrsgx_mmu_lookup(sdev->kernel_mmu, fault & cr->bif_fault_addr, &pde, &pte);
			drm_err(&sdev->base,
				"microkernel did not start (init status 0x%x, event status 0x%x; BIF int 0x%x fault 0x%x req 0x%x; PDE 0x%x PTE 0x%x)\n",
				hc[HOSTCTL_INIT_STATUS], sgx_rd(sdev, SGX_CR_EVENT_STATUS),
				sgx_rd(sdev, SGX_CR_BIF_INT_STAT), fault,
				sgx_rd(sdev, SGX_CR_BIF_MEM_REQ_STAT), pde, pte);
#if IS_ENABLED(CONFIG_DRM_POWERVR_SGX_SGX535)
			if (sdev->family->core == 535)
				bringup_start_failed(sdev);
#endif
			return err;
		}
	}
	WRITE_ONCE(sdev->uk_lockups, 0);
	WRITE_ONCE(sdev->fw_running, true);
	sdev->fw_started = true;
	if (first || sdev->reset_count != sdev->reset_logged) {
		drm_info(&sdev->base, "microkernel started%s\n", first ? "" : " again");
		sdev->reset_logged = sdev->reset_count;
	}
	return 0;
}

/*
 * Every unit and the BIF held in reset, without the microkernel: no GPU memory
 * access after this returns. For a hang, before the jobs' memory can go, and
 * when the device is lost.
 */
void pvrsgx_fw_halt(struct pvrsgx_device *sdev)
{
	reset_drained(sdev);
	if (sdev->pdev)
		pci_clear_master(sdev->pdev);
}

/* How many full starts a restart tries before the device is lost. */
#define RESTART_TRIES	3

/*
 * Start the microkernel again, after a hang or a runtime suspend. A start
 * that fails can be followed by one that works: halt and try again.
 */
int pvrsgx_fw_restart(struct pvrsgx_device *sdev)
{
	for (int i = 1;; i++) {
		int err = pvrsgx_fw_start(sdev);

		if (!err || i == RESTART_TRIES)
			return err;
		drm_warn(&sdev->base, "microkernel did not start (try %d of %d); trying again\n",
			 i, RESTART_TRIES);
		pvrsgx_fw_halt(sdev);
		/* The next start's reset clears the BIF's fault state. */
		WRITE_ONCE(sdev->faulted, false);
	}
}

/* Ask the microkernel to power off, then hold the cores in reset. */
void pvrsgx_fw_stop(struct pvrsgx_device *sdev)
{
	const struct pvrsgx_core_regs *cr = sdev->cr;
	u32 *hc = fw_words(sdev, PVRSGX_FW_HOSTCTL);
	u32 data[6] = { 0, POWER_OFF };

#if IS_ENABLED(CONFIG_DRM_POWERVR_SGX_SGX535)
	if (sdev->fw_running && sdev->family && sdev->family->core == 535) {
		/*
		 * Bring-up stop, host-side with every clock on: the microkernel's
		 * power-off gates them before deinit_script() writes a USE
		 * register, and a USE register access while gated hung a CE4100.
		 * The order every gate 3 unload ran.
		 */
		sgx_wr(sdev, SGX_CR_CLKGATECTL, SGX_CLKG_ALL(cr->clkgatectl_units, SGX_CLKG_ON));
		sgx_rd(sdev, SGX_CR_CLKGATECTL);
		WRITE_ONCE(sdev->fw_running, false);
		WRITE_ONCE(sdev->powered, false);
		pvrsgx_irq_sync(sdev);
		deinit_script(sdev);
		sgx_wr(sdev, SGX_CR_SOFT_RESET, cr->soft_reset_bif | cr->soft_reset_cores);
		sgx_rd(sdev, SGX_CR_SOFT_RESET);
		return;
	}
#endif
	if (sdev->fw_running) {
		if (pvrsgx_edm_init && pvrsgx_core_single_context(sdev->family)) {
			/*
			 * EDM bring-up stop. The DDK power-off (KCMD_POWER + the
			 * POWER_STATUS poll) completes on the 530 — the microkernel is the
			 * EDM requestor, so k_power's store commits — but it then gates the
			 * clocks, and deinit_script's register writes on the gated OMAP3
			 * ti-sysc target-module bus-error (the same idle-SGX fault that
			 * blocks a cold probe), wedging the unload. So stop host-side with
			 * the clocks still up: drop power, drain the IRQ, run deinit_script,
			 * then soft-reset. (A clean power-off that re-enables the clocks
			 * before deinit_script can replace this once validated.)
			 */
			WRITE_ONCE(sdev->powered, false);
			pvrsgx_irq_sync(sdev);
			deinit_script(sdev);
			WRITE_ONCE(sdev->fw_running, false);
			sgx_wr(sdev, SGX_CR_SOFT_RESET, cr->soft_reset_bif | cr->soft_reset_cores);
			sgx_rd(sdev, SGX_CR_SOFT_RESET);
			return;
		}
		if (pvrsgx_ccb_send(sdev, PVRSGX_KCMD_POWER, data, NULL) ||
		    pvrsgx_poll(sdev, &hc[HOSTCTL_POWER_STATUS], HOSTCTL_POWMAN_POWEROFF_COMPLETE,
				HOSTCTL_POWMAN_POWEROFF_COMPLETE, 500000))
			drm_warn(&sdev->base, "microkernel did not power off\n");
		/* Wait for the clocks to gate; the DPM's stays on. */
		for (int i = 0; i < 500; i++) {
			if (!(sgx_rd(sdev, cr->clkgatestatus) & ~cr->clkgatestatus_dpm))
				break;
			usleep_range(100, 200);
		}
		WRITE_ONCE(sdev->powered, false);
		pvrsgx_irq_sync(sdev);
		deinit_script(sdev);
		WRITE_ONCE(sdev->fw_running, false);
		sgx_wr(sdev, SGX_CR_SOFT_RESET, cr->soft_reset_bif | cr->soft_reset_cores);
		sgx_rd(sdev, SGX_CR_SOFT_RESET);
	} else if (READ_ONCE(sdev->powered)) {
		/* A failed start: the clocks are on, the microkernel isn't. */
		WRITE_ONCE(sdev->powered, false);
		pvrsgx_irq_sync(sdev);
		deinit_script(sdev);
		sgx_wr(sdev, SGX_CR_SOFT_RESET, cr->soft_reset_bif | cr->soft_reset_cores);
		sgx_rd(sdev, SGX_CR_SOFT_RESET);
	}
}

#if IS_ENABLED(CONFIG_DRM_POWERVR_SGX_KUNIT_TEST)
#include "tests/pvrsgx_fw_test.c"
#include "tests/pvrsgx_equiv_test.c"
#endif
