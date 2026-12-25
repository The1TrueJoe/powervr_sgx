.. SPDX-License-Identifier: GPL-2.0-only OR MIT

===============================================
drm/powervr_sgx PowerVR SGX545 GPU Driver
===============================================

``powervr_sgx`` is a render-only DRM driver for the PowerVR SGX545. It binds
the GPU where it is a PCI function of its own, as in the Intel CE5300
(``8086:089b``, core revision 1.0.14); on Clover Trail (Atom Z2760,
``8086:08cf``, core revision 1.0.14), where it sits behind the display engine in
the same BAR and interrupts through the display's MSI, with no display driver
of its own; and on Cedarview (GMA3600/3650, core revision 1.0.13), where the
SGX shares a PCI function with the display engine, as the auxiliary device
``gma500_gfx.sgx`` that gma500 publishes. Scanout goes
through a separate KMS driver, and buffers move between the two as dma-bufs.

.. toctree::
   :maxdepth: 2
   :caption: Contents

   uapi

Firmware
========

The SGX545 runs a microkernel on its USSE, loaded with request_firmware() from
``powervr_sgx/``. The microkernel takes commands from a kernel-owned command
buffer, kicks the tile accelerator (TA) and the 3D core, and raises an
interrupt when a job is done. The driver builds the microkernel's data
structures: the host control block, the command buffer, render and transfer
contexts, render target datasets and parameter buffers. Userspace never writes
them.

The supported cores are in a table (``pvrsgx_core.c``). Each core design has
an entry with its ID, the registers whose offsets or fields differ between
SGX5xx cores, its features, instruction set, directory lists, address width
and init script. Each part of it has an entry with its revision, clock and
firmware file. The bus tells the driver which core to expect, since even the
core ID register moves between cores: the PCI ID for the CE5300, the gma500
auxiliary device for Cedarview. The driver refuses a core that isn't in the
table before writing any register.
For the SGX545 the file is ``powervr_sgx/sgx545.usse`` (format 1 of the
.usse format; the driver also loads the deprecated name
``powervr_sgx/sgx545_ukernel.bin``). It starts with a header giving the file
format and host interface versions, the instruction set the image is for
(which must be the core's), feature bits, the image's CRC, its entry points
and the immediates the driver fills with buffer addresses.
The driver only loads an image that declares secure mode, in which no client
page directory maps the firmware's memory. After the start it asks the
microkernel for its version and features.

Memory
======

Buffer objects are shmem GEM objects with pages below 4 GiB, since the GPU's
physical addresses are 32 bits wide. CPU mappings are write-combined. Every
open file creates VM contexts. Each one has its own two-level page directory
and is managed with drm_gpuvm. The client heaps sit at fixed device addresses,
reported by ``DEV_QUERY``. Kernel-owned objects live in ranges a client can't
map.

USSE programs run only from code objects. A code object has no CPU mapping and
can't be exported, and the GPU sees it read-only. Its contents arrive through
``UPLOAD_CODE``, which validates them (see `Shader validation`_).

dma-bufs are exported and imported with the shmem helpers. An imported object
maps in any heap a data object maps in. A CPU mapping of an exported dma-buf
needs ``DRM_POWERVR_SGX_BO_ALLOW_CPU_ACCESS``, as a mapping through the DRM
file does.

Shader validation
=================

The GPU's page tables keep a client's memory accesses to its own VM, but a USSE
program can also read the core's own registers (``ldr``), which the page
tables can't stop. On the SGX545, a client's fragment task read the core ID,
a live timer and the page directory base. A client's ``str`` to the page
directory base or to code bases 14 and 15 was dropped. Stores to other
registers from a client task are untested, and the microkernel itself writes
registers with ``str``, so stores are refused as well. So the kernel decides
which USSE code may run for a client.

**Where client code runs from.** A USSE task starts at one of the 16 USE code
bases plus an offset, both taken from a ``DOUTU`` word of a PDS program. PDS
programs and their data are client memory and are not checked, so a client can
name any base and any offset. The offset, like the absolute targets inside
USSE code, reaches at most 2 MiB past the base. The kernel programs bases 0-9
onto the pixel shader heap, 10-13 onto the vertex shader heap, 14 the same as
0, and 15 onto the microkernel's code, which no client page directory maps.
From bases 0-14, everything within reach is a USSE heap or an address range no
client can map. The USSE heaps take only code objects. So a client task runs
code ``UPLOAD_CODE`` checked, or faults.

**What UPLOAD_CODE checks.** Every 8-byte word of an upload, whether or not
the program's branches reach it, against a table generated from the isaspec
description of the instruction set that Mesa's compiler uses
(``pvrsgx_usse_table.h``):

- The word must be exactly one known form. Fields the compilers leave at one
  value are pinned to it.
- Refused outright: register-file access (``ldr``, ``str``); everything that
  sets or uses the link address (``setl``, ``savl``, ``lapc``, a branch with
  ``link``), since together they make a computed jump; the absolute branch
  ``ba``; ``phas`` with a register operand; the mutexes ``lock`` and
  ``release``, which can stall other tasks; the operand-stepping controls
  whose effect on operand numbers is not known (``smbo``, ``smr``, ``smoa``,
  ``imo`` and the register forms of all four with ``smlsi``); dual issue
  (``fdual``), whose second operation's operands aren't checked; and forms
  this core doesn't have or whose meaning is not known.
- ``br``: the target must be inside the object.
- ``phas.i``: a target other than 0 counts from the code base the task's PDS
  program names. Measured: base 0 with offset 0x88380 runs code in window 1,
  and its targets still count from base 0. The check takes the base a compiler
  names, the 512 KiB window of the USSE heap the task's first instruction is
  in, and the target must be inside the object where it is mapped. Such an
  object must lie in one window, so that base is the same for every entry in
  it, be mapped when its code is uploaded, at one place in its window only,
  and can't be mapped at another place afterwards. A PDS program that names
  another base only moves the target within the reach described above.
- ``setfc``: only ``setfc #0, #1``, the format control a program starts
  with, so the check knows the format control of every instruction without
  following the program.
- Each operand: no writes to constants or globals; no reads of the globals
  past ``g45``, which are not documented; internal registers ``i0``-``i3``
  and index registers ``idx1``-``idx2`` only. Bit 6 of an operand number is
  a format flag only under format select (the instruction's ``fmt`` bit) or,
  for the color classes' ``r``, ``o``, ``pa``, ``sa`` and ``i`` operands, C10
  format control; everywhere else it is part of the number.

**What is not checked, and why.** Memory accesses (``ld``, ``st``, texture
samples, the pixel back end's tile writes through ``emit``, PDS DMA) go
through the job's page directory, which maps only the client's own objects
and the parameter buffer, and none of the firmware's. The GPU can't modify a
code object once it is checked. Code objects are mapped read-only, and the MMU
faults USSE stores and pixel back end writes to such pages.

**Known gaps.**

- The parameter buffer is one per device and mapped read-write into every
  client VM, so one client's shader can read or corrupt the scenes other
  clients are binning.
- The following are expected but not yet tested on hardware: that a client
  task's instruction fetch from base 15 faults, and that the read-only PTE
  bit also stops the depth/stencil store and the tile accelerator.
- Indexed operands and repeated instructions can step an operand past the
  128 registers its field names. Whether the hardware keeps such accesses
  inside the task's own registers is not documented. The compilers need
  both.

Jobs
====

One drm_gpu_scheduler feeds the microkernel, and contexts are scheduler
entities. Unlike firmware-scheduled GPUs, where each queue gets a scheduler of
its own, the SGX545's microkernel takes commands from a single kernel command
buffer and doesn't choose between contexts, so drm_sched does: one job on the
GPU at a time (credit limit 1), in priority order. After a reset the queued
jobs simply run; nothing is resubmitted. A render job is a scene of one or two TA kicks and the 3D render that
follows them. A transfer job is a blit. Userspace describes either with one
struct per command and a chain of core-specific extensions, which the kernel
copies and checks field by field, from tables generated per core, before it
writes the microkernel's command. Jobs wait for and signal binary and timeline syncobjs;
sync is explicit only, and a shared buffer's reservation gets no fence from the
driver (userspace moves fences through the dma-buf's sync-file ioctls). The GPU
doesn't snoop the CPU caches, so a job lists the bytes of imports it reads or
writes, and the driver flushes those around it.

Recovery
========

A job that doesn't finish within the scheduler's timeout, or that takes a GPU
page fault, resets the GPU. The SGX545 raises no interrupt for a page fault, so
the driver checks the MMU's fault status while jobs are on the GPU. The
driver halts the cores and takes a devcoredump (registers, the microkernel's
control blocks, the command buffer and the hung job's structures). Then it
fails the jobs that were on the GPU: the guilty one with -ETIME, or -EFAULT
after a fault, and the others with -ECANCELED. It restarts the microkernel and
marks the guilty context. Its later submissions fail, and other contexts carry
on.

Power
=====

With runtime PM, a job on the GPU holds a reference. The device autosuspends
500 ms after the last one. Suspend powers the microkernel off and holds the
cores in reset; resume restarts it. The SGX function has no PCI PM capability,
so it stays in D0. While the core is stopped the driver reads none of its
registers.

Debugging
=========

debugfs, under ``/sys/kernel/debug/dri/<minor>/``, has:

``status``
    firmware state, command buffer offsets, the host control block, the
    kernel objects waiting to be freed, the client unmaps waiting for the
    TLB invalidate and, while the GPU is awake, the core's registers.

``ctlblk``
    the microkernel's TA/3D and host control blocks.

``fwmap``
    the firmware directory: where the driver put each firmware buffer, the
    kernel objects and who made them, and what is mapped, so that a fault
    address there can be named.

On an SGX544 bound with ``sgx544_bringup=1`` (no microkernel, no render
node) the directory has ``status``, and these instead:

``banks``
    reading wakes the GPU, which redoes its whole power-up order if it was
    suspended, and shows the master's registers, the same registers of bank
    0 and of each core's bank side by side, and whether each core's
    directory lists and BIF bank register hold what the reset wrote.

``event_timer``
    write ``<period> [<count>]`` to run the host's event timer, its period
    in core clocks, until the interrupt handler has taken count interrupts
    (default 10, at most 1000) or a second has passed. Reading shows the
    last run.

``edm_task``, ``edm_code``
    one EDM task on core 0, started with no microkernel: write the USSE
    words (``edm_code`` takes them as ``sgx2-asm`` prints them) and the
    event PDS program's parameters, then ``run``. Reading ``edm_task`` shows
    the parameters, the addresses the program needs and the last run's
    report: how the task ended and what it stored in the probe area.

Client usage stats
==================

Each open file's ``fdinfo`` carries the keys of
:ref:`drm-client-usage-stats`:

``drm-engine-render``
    nanoseconds the file's render and transfer jobs spent on the GPU, from
    when the driver sent each to the microkernel to when it saw the job end
    or a reset end it. The GPU runs one job at a time, both kinds on its 3D
    pipeline, so this is the one engine; the microkernel reports no separate
    TA and 3D times to split it by.
``drm-total-memory``, ``drm-shared-memory``, ``drm-resident-memory``
    from drm_show_memory_stats(); an object is resident once it has pages.
    Nothing is purgeable, the uAPI having no madvise, and jobs' fences are
    bookkeeping only, so no memory is reported active.

The core adds ``drm-driver`` and ``drm-client-id``. There is no
``drm-cycles`` or ``drm-maxfreq``: the driver doesn't set the GPU clock.

Module parameters
=================

``job_timeout_ms``
    how long a job may run before the GPU is reset, in milliseconds. The
    default, -1, takes the core's own: 100 on the SGX530, whose jobs are
    transfers of at most 16 tiles, and 2000 elsewhere.

``allow_unisolated``
    run a single-context core (the OMAP3630's SGX530), whose clients can
    reach the firmware and each other's commands. For bring-up only, default
    off.

``sgx544``
    run the experimental SGX544 (Allwinner A31, TI OMAP4470). Without it the
    driver leaves the core alone: no clock, reset or register is touched.
    Its client code is not validated and its clients are not isolated.
    Default off.

``sgx544_bringup``
    the SGX544's start mode: 2, the default, resets it, loads and starts the
    open microkernel and registers the render node; 1 resets it and sets up
    its BIF and interrupt at every power-up with no microkernel, debugfs
    only; 0 identifies it and refuses it. For bringing up a new board.

``sgx544_fw_name``
    a microkernel image to load in place of the default, a path below
    ``/lib/firmware``, so that a test image never overwrites the installed
    one. Default none.

``sgx544_msaa``, ``sgx544_zls``, ``sgx544_vis``
    the SGX544's 4x multisampled renders (default off), depth and stencil
    kept across renders (``DRM_POWERVR_SGX_EXT_SGX544_ZLS``, default on) and
    occlusion-query results (``DRM_POWERVR_SGX_EXT_VIS_RESULTS``, default
    on). Off, the extension isn't offered and a render that names it is
    refused.

``sgx544_overlap``, ``sgx544_ovl_one_list``, ``sgx544_pb_halves``
    TA/3D overlap on the SGX544: 0 off, 1 runs a render's TA and 3D as
    stages apart but one after the other, 2 a render's TA beside the previous
    render's 3D in the same VM, 3 in any VM. 2 and 3 need a parameter buffer
    twice the size, as one free list (``sgx544_ovl_one_list=1``) or as two
    halves that render scenes take by turns (``sgx544_pb_halves=1``). The
    default, -1, picks by the microkernel image: 2 on the one list with an
    image that leaves the 3D's page release and the TA's events to the host
    (feature bits 9 and 10), else 0. On a one-core SGX544 (TI OMAP4470),
    where overlap hasn't run, the default is 0. The halves stay opt-in:
    their scenes share one page count, which now and then hangs a TA beside
    a 3D. The
    other ``sgx544_ovl_*`` parameters are that work's trial switches; each
    keeps the tested behavior at its default.

``ta_wait_ms``
    how long an SGX544 TA finish may take before the job fails and the GPU is
    reset, in milliseconds. Default 2000; 0 also means the default.

``sgx544_debug``
    the SGX544 TA pass's logs, a bit each: b0 the DPM's counters at each
    scene, b1 also at the render's end, b2 the scene's store and load areas,
    b3 each data cache invalidate, b4 each scene store. Default 0, none.

``job_timing``
    on the SGX544, record each job's phases for debugfs
    ``pvrsgx_job_times``: 1 the CPU's clock and bank 0's ``SGX_CR_TIMER``, 2
    also the cores' banks and the performance counters (debugfs
    ``pvrsgx_perf_counters``).
    ``pvrsgx_timer_cal`` reads ``SGX_CR_TIMER`` twice to set its rate
    against the CPU's clock. Default 0, off. Writable at run time.

``sgx544_tskip``, ``sgx544_tskip_cap``, ``sgx544_tskip_cap_skip``, ``sgx544_tskip_cap_pages``, ``sgx544_tskip_mark``
    a measurement: after each SGX544 render's TA, walk the region headers and
    tile streams and report in debugfs ``pvrsgx_tskip`` what a tile skip
    would skip, and capture scenes' TA output for ``pvrsgx_tskip_capture``,
    which ``drm/tests/powervr_sgx_tskip.c`` replays on a PC. Off by default;
    nothing rendered changes.

``power_off_on_unload``
    switch the GPU's clocks off and its reset on when the module unloads, so
    the next load starts from a cold GPU. Default 1; 0 for a core whose power
    must stay on.

The register probes a new core's bring-up uses (``probe_init``,
``probe_xfer_regs``, the SGX544 TA's ``sgx544_ta_*`` experiments and the
others ``CONFIG_DRM_POWERVR_SGX_BRINGUP_PROBES`` lists) are module parameters
only in a kernel built with that option.
