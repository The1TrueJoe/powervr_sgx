/*
 * An emulated PowerVR SGX (hw/misc/sgxemu.c): libsgxemu behind an MMIO
 * window, as a platform-bus device for the ARM virt machine ("sgxemu") or as
 * a PCI function for any PCI machine, x86-64 q35 under KVM included
 * ("sgxemu-pci").
 *
 * Copyright © 2026 Andrew Haines
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_MISC_SGXEMU_H
#define HW_MISC_SGXEMU_H

#include "hw/sysbus.h"
#include "hw/pci/pci_device.h"
#include "qom/object.h"

#define TYPE_SGXEMU "sgxemu"
OBJECT_DECLARE_SIMPLE_TYPE(SgxEmuState, SGXEMU)
#define TYPE_SGXEMU_PCI "sgxemu-pci"
OBJECT_DECLARE_SIMPLE_TYPE(SgxEmuPciState, SGXEMU_PCI)

struct sgxemu;
struct sgxemu_profile;

/* What both front ends share: the model, its window, its clock. */
typedef struct SgxEmuCore {
    MemoryRegion mmio;
    QEMUBH *bh;
    QEMUTimer *timer;
    struct sgxemu *emu;
    const struct sgxemu_profile *profile;
    void (*set_irq)(void *owner, int level);
    int (*dma)(void *owner, uint64_t addr, void *buf, size_t len, bool write);
    void *owner;

    char *profile_name;
    uint64_t bus_offset;
    uint32_t trace;
} SgxEmuCore;

struct SgxEmuState {
    SysBusDevice parent_obj;
    qemu_irq irq;
    SgxEmuCore core;
};

struct SgxEmuPciState {
    PCIDevice parent_obj;
    MemoryRegion bar;
    SgxEmuCore core;
};

#endif
