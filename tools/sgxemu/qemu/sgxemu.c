/*
 * An emulated PowerVR SGX: libsgxemu behind an MMIO window, an interrupt and
 * the guest's memory.
 *
 *   ARM virt:     -device sgxemu,profile=a31-mp2
 *   any PCI bus:  -device sgxemu-pci,profile=a31-mp2   (q35 with KVM, say)
 *
 * The platform-bus device's window, interrupt and device-tree node come from
 * virt's platform bus (hw/core/sysbus-fdt.c). The PCI function has the window
 * in BAR 0 and one INTx line; its ID is the real PCI function's where the
 * profile names one (ce5300), else not a real device's (see
 * SGXEMU_PCI_DEVICE_ID). The model runs in a bottom half after each write and
 * on its own timer, so the guest sees the GPU work in the background as on
 * the hardware.
 *
 * Copyright © 2026 Andrew Haines
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/sysbus.h"
#include "hw/pci/pci.h"
#include "hw/misc/sgxemu.h"
#include "exec/address-spaces.h"
#include "sysemu/dma.h"

#include "sgxemu/include/sgxemu.h"

/* instructions a bottom half runs before it lets the guest in again */
#define SGXEMU_SLICE_INSNS      20000
/* how long a busy model waits for its next slice, in guest time */
#define SGXEMU_SLICE_NS         10000
/* how long one timer callback goes on running slices while the model stays busy, in host time:
 * the guest's vCPUs wait for the lock that long at most */
#define SGXEMU_WORK_HOST_NS     1000000
#define SGXEMU_DEFAULT_PROFILE  "a31-mp2"
/*
 * The PCI ID: QEMU's own vendor ID with a device number that no QEMU device
 * uses. An emulated GPU only, never real hardware: the driver binds it only
 * when built with CONFIG_DRM_POWERVR_SGX_EMU.
 */
#define SGXEMU_PCI_VENDOR_ID    PCI_VENDOR_ID_REDHAT
#define SGXEMU_PCI_DEVICE_ID    0x5440
#define SGXEMU_PCI_REVISION     0x01

static uint64_t now_ns(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static int core_dma_read(void *opaque, uint64_t addr, void *buf, size_t len)
{
    SgxEmuCore *c = opaque;

    return c->dma(c->owner, addr + c->bus_offset, buf, len, false);
}

static int core_dma_write(void *opaque, uint64_t addr, const void *buf, size_t len)
{
    SgxEmuCore *c = opaque;

    return c->dma(c->owner, addr + c->bus_offset, (void *)buf, len, true);
}

static void core_irq(void *opaque, int level)
{
    SgxEmuCore *c = opaque;

    c->set_irq(c->owner, level);
}

static void core_log(void *opaque, const char *line)
{
    qemu_log_mask(LOG_UNIMP, "sgxemu: %s\n", line);
}

static void core_arm_timer(SgxEmuCore *c)
{
    uint64_t next = sgxemu_next_event_ns(c->emu);

    if (sgxemu_busy(c->emu)) {
        next = MIN(next, now_ns() + SGXEMU_SLICE_NS);
    }
    if (next == UINT64_MAX) {
        timer_del(c->timer);
    } else {
        timer_mod(c->timer, next);
    }
}

static void core_work(void *opaque)
{
    SgxEmuCore *c = opaque;
    int64_t end = qemu_clock_get_ns(QEMU_CLOCK_REALTIME) + SGXEMU_WORK_HOST_NS;

    do {
        sgxemu_set_time(c->emu, now_ns());
    } while (sgxemu_run(c->emu, SGXEMU_SLICE_INSNS) &&
             qemu_clock_get_ns(QEMU_CLOCK_REALTIME) < end);
    core_arm_timer(c);
}

static uint64_t core_mmio_read(void *opaque, hwaddr off, unsigned size)
{
    SgxEmuCore *c = opaque;

    sgxemu_set_time(c->emu, now_ns());
    return sgxemu_read(c->emu, off);
}

static void core_mmio_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    SgxEmuCore *c = opaque;

    sgxemu_set_time(c->emu, now_ns());
    sgxemu_write(c->emu, off, val);
    qemu_bh_schedule(c->bh);
}

static const MemoryRegionOps core_ops = {
    .read = core_mmio_read,
    .write = core_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static bool core_realize(SgxEmuCore *c, Object *owner_obj, bool mmio_bus, Error **errp)
{
    const char *name = c->profile_name ? c->profile_name : SGXEMU_DEFAULT_PROFILE;
    struct sgxemu_host host = {
        .opaque = c, .dma_read = core_dma_read, .dma_write = core_dma_write,
        .irq = core_irq, .log = core_log,
        .no_wrapper = !mmio_bus,    /* a PCI function: no SoC wrapper around it */
    };

    c->profile = sgxemu_profile_find(name);
    if (!c->profile) {
        error_setg(errp, "sgxemu: no profile '%s'", name);
        return false;
    }
    if (mmio_bus && !sgxemu_profile_dt_compatible(c->profile)) {
        error_setg(errp, "sgxemu: profile '%s' has no device-tree compatible", name);
        return false;
    }
    c->emu = sgxemu_create(c->profile, &host);
    if (!c->emu) {
        error_setg(errp, "sgxemu: out of memory");
        return false;
    }
    sgxemu_set_trace(c->emu, c->trace);
    memory_region_init_io(&c->mmio, owner_obj, &core_ops, c, "sgxemu",
                          sgxemu_profile_window_bytes(c->profile));
    c->bh = qemu_bh_new(core_work, c);
    c->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, core_work, c);
    return true;
}

static void core_unrealize(SgxEmuCore *c)
{
    timer_free(c->timer);
    qemu_bh_delete(c->bh);
    sgxemu_destroy(c->emu);
}

static void core_reset(SgxEmuCore *c)
{
    sgxemu_set_time(c->emu, now_ns());
    sgxemu_power_on(c->emu);
    core_arm_timer(c);
}

#define SGXEMU_CORE_PROPERTIES(state)                                   \
    DEFINE_PROP_STRING("profile", state, core.profile_name),           \
    DEFINE_PROP_UINT64("bus-offset", state, core.bus_offset, 0),       \
    DEFINE_PROP_UINT32("trace", state, core.trace, 0)

/* ---- the platform-bus device (ARM virt) -------------------------------- */

static void sysbus_set_irq(void *owner, int level)
{
    qemu_set_irq(((SgxEmuState *)owner)->irq, level);
}

static int sysbus_dma(void *owner, uint64_t addr, void *buf, size_t len, bool write)
{
    MemTxResult r = write ?
        address_space_write(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED, buf, len) :
        address_space_read(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED, buf, len);

    return r == MEMTX_OK ? 0 : -1;
}

static void sgxemu_realize(DeviceState *dev, Error **errp)
{
    SgxEmuState *s = SGXEMU(dev);

    s->core.owner = s;
    s->core.set_irq = sysbus_set_irq;
    s->core.dma = sysbus_dma;
    if (!core_realize(&s->core, OBJECT(s), true, errp)) {
        return;
    }
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->core.mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq);
}

static void sgxemu_unrealize(DeviceState *dev)
{
    core_unrealize(&SGXEMU(dev)->core);
}

static void sgxemu_reset(DeviceState *dev)
{
    core_reset(&SGXEMU(dev)->core);
}

/* The node's compatible, for the platform bus's device tree (hw/core/sysbus-fdt.c). */
static char *sgxemu_get_dt_compatible(Object *obj, Error **errp)
{
    SgxEmuState *s = SGXEMU(obj);

    return g_strdup(s->core.profile ? sgxemu_profile_dt_compatible(s->core.profile) : "");
}

static Property sgxemu_properties[] = {
    SGXEMU_CORE_PROPERTIES(SgxEmuState),
    DEFINE_PROP_END_OF_LIST(),
};

static void sgxemu_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    object_class_property_add_str(klass, "dt-compatible", sgxemu_get_dt_compatible, NULL);
    dc->realize = sgxemu_realize;
    dc->unrealize = sgxemu_unrealize;
    dc->reset = sgxemu_reset;
    dc->user_creatable = true;
    dc->desc = "PowerVR SGX (libsgxemu), platform bus";
    device_class_set_props(dc, sgxemu_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo sgxemu_info = {
    .name = TYPE_SGXEMU,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(SgxEmuState),
    .class_init = sgxemu_class_init,
};

/* ---- the PCI function (x86-64 q35, or any PCI machine) ----------------- */

static void pci_set_irq_level(void *owner, int level)
{
    pci_set_irq(PCI_DEVICE(owner), level);
}

static int pci_dma(void *owner, uint64_t addr, void *buf, size_t len, bool write)
{
    PCIDevice *pdev = PCI_DEVICE(owner);
    MemTxResult r = write ? pci_dma_write(pdev, addr, buf, len) :
                            pci_dma_read(pdev, addr, buf, len);

    return r == MEMTX_OK ? 0 : -1;
}

static void sgxemu_pci_realize(PCIDevice *pdev, Error **errp)
{
    SgxEmuPciState *s = SGXEMU_PCI(pdev);
    uint16_t vendor, device;

    s->core.owner = s;
    s->core.set_irq = pci_set_irq_level;
    s->core.dma = pci_dma;
    if (!core_realize(&s->core, OBJECT(s), false, errp)) {
        return;
    }
    pci_config_set_interrupt_pin(pdev->config, 1);
    if (sgxemu_profile_pci_id(s->core.profile, &vendor, &device)) {
        /* the real function's ID: the driver binds it as that part, with no emulation build */
        pci_config_set_vendor_id(pdev->config, vendor);
        pci_config_set_device_id(pdev->config, device);
    } else if (sgxemu_profile_emu_pci_device(s->core.profile)) {
        /* the emulated core's own ID under QEMU's vendor ID (0x5300: the SGX530) */
        pci_config_set_device_id(pdev->config, sgxemu_profile_emu_pci_device(s->core.profile));
    }
    /* a BAR is a power of two: a window that is not one sits in the next size up */
    memory_region_init(&s->bar, OBJECT(s), "sgxemu-bar",
                       pow2ceil(memory_region_size(&s->core.mmio)));
    memory_region_add_subregion(&s->bar, 0, &s->core.mmio);
    pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar);
}

static void sgxemu_pci_exit(PCIDevice *pdev)
{
    core_unrealize(&SGXEMU_PCI(pdev)->core);
}

static void sgxemu_pci_reset(DeviceState *dev)
{
    core_reset(&SGXEMU_PCI(dev)->core);
}

static Property sgxemu_pci_properties[] = {
    SGXEMU_CORE_PROPERTIES(SgxEmuPciState),
    DEFINE_PROP_END_OF_LIST(),
};

static void sgxemu_pci_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = sgxemu_pci_realize;
    k->exit = sgxemu_pci_exit;
    k->vendor_id = SGXEMU_PCI_VENDOR_ID;
    k->device_id = SGXEMU_PCI_DEVICE_ID;
    k->revision = SGXEMU_PCI_REVISION;
    k->class_id = PCI_CLASS_DISPLAY_OTHER;
    dc->reset = sgxemu_pci_reset;
    dc->desc = "PowerVR SGX (libsgxemu), PCI";
    device_class_set_props(dc, sgxemu_pci_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo sgxemu_pci_info = {
    .name = TYPE_SGXEMU_PCI,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(SgxEmuPciState),
    .class_init = sgxemu_pci_class_init,
    .interfaces = (InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

static void sgxemu_register_types(void)
{
    type_register_static(&sgxemu_info);
    type_register_static(&sgxemu_pci_info);
}

type_init(sgxemu_register_types)
