<!-- SPDX-License-Identifier: MIT -->
<!-- Copyright © 2026 Andrew Haines -->
# An SGX544 emulator (libsgxemu)

A C model of the SGX544 that our own stack (powervr_sgx, the open microkernel, the Mesa
`sgx` driver) can run against without hardware: as a library for PC tests, and as a QEMU
device for a whole ARM guest. Written from our docs and our own code only
([CLEANROOM.md](../CLEANROOM.md)); where the docs lack a fact the model says so. It is
meant for anyone, not only the people with an A31 tablet: contributors and CI should be
able to build it, boot a guest and run the SGX544 tests with nothing but this repository.

## 1. Why, and what it is for

### What we had, and where it stopped

| Piece | What it covers | Where it stops |
|---|---|---|
| `tools/ukernel/sgxsim.py` + `emu.py` | Runs the microkernel's integer/memory/flow code task by task; a register model that raises the done bits each poll waits for; the MP DCU-invalidate model with per-core EVENT_STATUS2 copies | SGX545 instruction decode (through `tools/isa`); no TA, no 3D, no pixels; the register answers are canned (a done bit appears on the write), not produced by work; no interrupt line, no timing, no host driver in the loop |
| `tools/usc/usse_sim.py` | One USSE2 instance of a compiled vertex or pixel program, by value: the float/int classes, predicates, internal registers, ld/st with `wdf` poisoning, discard phases; feeds the `varysum`, `depthin` and `iregs` suites | One vertex or one pixel, fed by hand; no PDS (iterations, DOUTD/DOUTU), no rasterizer, a sample is a hash, no output to memory; Python, slow past a few pixels |
| `tools/usc/fakegpu/fakegpu.c` | The real Mesa driver and compiler over a fake `/dev/dri` node: buffers, VMs, jobs that finish at once | Nothing runs: no pixel, a read-back gives zeros; it never sees what the kernel writes to the GPU |

Every layer had a piece, but nothing joined them: no run went from a GL call through the
kernel's register writes, the microkernel, the PDS and the USSE programs to pixels in
memory.

### What it is for

- **Testing without the hardware.** Only a few people have an SGX544 board, and a board
  runs one job at a time. Shared-code changes (docs/CORES.md) could only keep the SGX544's
  builds and goldens. With the emulator anyone can run the SGX544's kernel paths, its
  microkernel and its drivers' output on a PC.
- **Bugs the layers alone miss.** A varying layout that is right with the wrong values
  cost 13 GLES2 regressions and a bisect on the tablet; only pixels show it. Races between
  the kernel's polls and the microkernel's dispatcher, stale state across jobs and the
  one-core and two-core register banks all need the real kernel module against the real
  microkernel, which a guest gives on every change.
- **Model first, then the JIT.** A hardware finding goes into the interpreter first, where
  it is checked against our docs and the tablet's results, and then into the code cache,
  which `SGXEMU_JIT_CHECK` holds to the interpreter.
- **Other profiles.** A one-core profile with TI's wrapper (OMAP4470) runs the master-less
  paths; SGX545 and SGX530 profiles have their identity and registers already.

### For others: build, run, CI, upstream

- **Outsider build.** Plain C11 and make with no dependency beyond libc for the library
  and its tests; the QEMU device builds against an upstream QEMU release tarball with one
  documented patch. `tools/sgxemu/run-guest.sh` takes a QEMU, a guest kernel built from
  our tree and the microkernel, boots the guest with the device, loads powervr_sgx and
  runs a test set.
- **CI.** Headless, with an exit code per set: the unit tests, dEQP lists against the
  tablet's results, and the guest's NULL-job set (`ci/guest-ci.sh`).
- **Upstreamable.** It lives in `tools/sgxemu/` with its own README, follows
  docs/CORES.md's shared-code rule (it changes no other core's output), NAMING.md's
  constants, MIT for our files and GPL-2.0-or-later for code that goes into QEMU. The
  kernel's emulated IDs are behind `CONFIG_DRM_POWERVR_SGX_EMU` (default `n`) and the
  module option the SGX544 already needs, and change no real SoC path.
- **What it runs.** The microkernel the guest runs is built from `ukernel/` by
  `ukernel/build.py`, and every profile value is one our docs or code state, with guesses
  marked. What may go into it follows docs/CLEANROOM.md.

## 2. Design

### Three front ends, one library

`tools/sgxemu/` (libsgxemu) is the GPU: plain C11, bus-agnostic, no dependency past libc. It
knows nothing about QEMU, PCI or device trees; a front end gives it a `struct sgxemu_host`
(DMA read/write in the GPU's bus addresses, an interrupt line, a log) and calls
`sgxemu_read/write` for the window, `sgxemu_set_time` and `sgxemu_run`. Three front ends,
fastest first:

| Front end | What runs for real | Speed | What it can't test |
|---|---|---|---|
| **In-process libfakegpu** (`tools/usc/fakegpu`, a libsgxemu build of it) | Mesa (GL and Vulkan), the compiler; the job reaches libsgxemu as the kernel would hand it over | Fastest: no kernel, no guest | The kernel module: its MMU tables, waits, interrupt and reset paths |
| **x86-64 guest under KVM** (`-machine q35 -device sgxemu-pci,profile=...`) | The real powervr_sgx module (it builds for x86, the SGX545 is PCI) and a native Mesa; the guest CPU runs at host speed, only the GPU is emulated | Fast | ARM cache maintenance and DMA coherency, the 32-bit armhf ABI, the sun6i/ti-sysc glue (clocks, resets, power domain), the device-tree probe |
| **ARM virt guest** (`-machine virt -device sgxemu,profile=...`, TCG) | The same module built for ARM, its OF probe, an armhf userland | Slowest (the CPU is emulated) | The real SoCs' clock/reset/power glue (none on virt) |

The order of work is library, then the x86-64 PCI device (no device-tree work, KVM speed),
then the ARM virt device, then libfakegpu once a transfer or clear draws.

### The QEMU choice: an in-tree device on QEMU 8.2.2

One device file, `tools/sgxemu/qemu/sgxemu.c` (GPL-2.0-or-later), with two types sharing
one core: `sgxemu` (a platform-bus device, dynamically instantiable on virt) and
`sgxemu-pci` (BAR 0 the window, one INTx line). libsgxemu's sources are compiled into QEMU
beside it. `qemu-8.2.2-sgxemu.patch` adds five small hunks: the meson and Kconfig entries,
virt's allowance of the dynamic sysbus device, and its device-tree node in
`hw/core/sysbus-fdt.c` (the compatible from a QOM property, so that file needs no header).
`tools/sgxemu/qemu/build-qemu.sh SRC BUILD` applies it to an upstream 8.2.2 tarball and
builds `qemu-system-{arm,aarch64,x86_64}`.

Why in-tree: the model has to read guest memory with the bus master's view (PCI DMA,
address spaces) and raise a level interrupt with no added latency; QEMU 8.2 has no
vfio-user server side, and a socket bridge still needs a QEMU stub, an IPC per register
access and a second process to keep in step with the guest's clock. 8.2.2 is the host's
packaged QEMU, so its build dependencies are already there; the patch is small enough to
carry forward. The work runs in a bottom half after each register write and on a
virtual-clock timer (the event timer, and 10 µs slices while busy), so the GPU works in
the background of the guest as on the hardware.

**Guest side.** `CONFIG_DRM_POWERVR_SGX_EMU` (default `n`) adds the emulated IDs to the
module and nothing else: PCI `1b36:5440` (QEMU's vendor ID, a device number no QEMU device
uses; no hardware has it) as a part entry like the CE5300's, and the
`img,powervr-sgx544-emu` compatible with a probe that has no clocks, resets or power domain.
Out of tree it is passed as `CONFIG_DRM_POWERVR_SGX_EMU=y` on the make command line.

### The library

| File | What it models |
|---|---|
| `src/core.c` | The window: bank 0, the master at 0x4000, core i at (i+2)·16 KiB; bank 0's rules ("What bank 0 is"); the bus hang before the master's clock writes; the master reset pulse; the reset values; EVENT_STATUS/STATUS2, host enable/clear, b31 per bank and the line from bank 0; TI's OCP_DEBUG_CONFIG gate; the GPU timer (clock/16) and the event timer; the done bits sgxsim.py models (PDS/USE invalidates, DCU, MADD/TCU, DPM loads and ops, OTPM, TPC, DPM commit) |
| `src/mmu.c` | The BIF's two-level MMU through each requestor's directory list (BIF_BANK0, 0x0bb4 for the 3D), faults latched in BIF_INT_STAT/BIF_FAULT, the reset's bypass |
| `src/pds.c` | pds.py's interpreter in C (MOVS to DOUTD/DOUTA/DOUTU, the ALU, TST, BRA, shifts), both data interleaves |
| `src/usse2.c` | The USSE2 subset the microkernel uses, decoded from sgx2.xml's fields; `make check-dis` checks the decoder's text against sgx2-disasm over the whole microkernel (identical, 2591 instructions) |
| `src/edm.c` | Which task runs: EVENT_KICK2 and enabled events start the event PDS; emit queues a PDS that starts only after an event task that ran fa440700; without it the EDM is wedged until a reset; limited tasks stall at the 11th memory operation |
| `src/pds_sgx544.c` | The SGX544's PDS: its DOUTA, DOUTD, DOUTI and DOUTT forms for the TA's, the 3D's and the pixel event's programs |
| `src/sgx544.c`, `src/sgx544_ta.c`, `src/sgx544_3d.c` | The SGX544's kicks: the TA (VDM, state and vertex programs, clipping, viewport, binning) and the 3D (region walk, rasterizer, stencil, depth, visible bits, ZLS, pixel tasks, the end-of-tile store) |
| `src/sgx544_tex.c` | The texture unit: our driver's texture words and layouts (twiddled, linear, strided), the 8-, 16- and 32-bit formats, wrap, nearest, bilinear, mipmaps |
| `src/usse2_float.c` | The USSE2 float classes (fma, falu, fscalar, fdp, the pack and move forms, smp) |
| `src/usse2_lowp.c` | The USSE2 lowp classes (sop2, the sop3 family, sopwm, the dot products, fpma) |
| `src/usse2_jit.c`, `src/usse2_jit_x86.c` | Not a model: the USSE2 code cache and its x86-64 back end, which run the same programs faster ("The code cache and the JIT", below) |
| `src/profile.c` | The devices, below |

### Profiles

| Name | Device | Cores | ID / rev | Clock | Window, base, IRQ | Source; guesses |
|---|---|---|---|---|---|---|
| `a31-mp2` | Allwinner A31, SGX544MP2 | 2, master | 0x01191201 / 0x00010105 | 300 MHz | 64 KiB at 0x01c40000, SPI 97 | sgx544-a31.md (C) |
| `omap4470` | TI OMAP4470, SGX544 1.1.2 | 1, no master, OCP gate | 0x01190000 / 0x00010102 | 307.2 MHz | 64 KiB; base/IRQ not in our docs | sgx544-omap4470.md |
| `ce5300` | Intel CE5300, SGX545 1.0.14 | 1 | 0x01150000 / 0x0001000e at 0x1c/0x20 | 400 MHz | 16 KiB, PCI 8086:089b | the kernel's core table; USSE1 and the microkernel run, the TA and 3D don't yet |
| `cedarview` | Intel Cedarview, SGX545 1.0.13 | 1 | 0x01150000 / 0x0001000d | 400 MHz | 16 KiB, behind gma500 | the kernel's core table; identity only |
| `ce4100` | Intel CE4100, SGX535 1.2.1 | 1 | 0x01130000 / 0x00010201 at 0x10/0x14 | 400 MHz (the driver's) | 16 KiB, PCI 8086:2e5b | cores/sgx535.md; the SGX545's TA, 3D and smp model on the SGX530's register layout |
| `omap3630` | TI OMAP3630, SGX530 1.2.5 | 1, OCP gate | 0x01120000 / 0x00010205 at 0x10/0x14 | 200 MHz | 16 KiB; on `sgxemu-pci` QEMU's vendor ID, device 0x5300 | the kernel's core table and ukernel/cores/sgx530; the microkernel runs, the 3D doesn't yet |

### The SGX family: what each other core needs

libsgxemu is meant as an SGX family model; the SGX544 is built and tested first. A core is
a profile plus four switches the code already takes: the family (register layout and its
done bits), the ISA (`isa`: USSE2 for 543/544/554, USSE1 for 530/535/540/545), the PDS data
interleave (2-dword on the SGX545, 8-word otherwise), and whether a master bank exists.
Still to add per core:

| Core | Register map | ISA | PDS | TA | MMU | Bus front end | Facts the maintainer (with the hardware) could confirm |
|---|---|---|---|---|---|---|---|
| SGX545 (CE5300, Cedarview, Clover Trail) | CORE_ID at 0x1c; the done bits sgxsim.py already models are this core's | USSE1: a decoder from `mesa/src/sgx/isa/sgx.xml` behind the same interface as usse2.c; emu.py's semantics are this ISA's | 2-dword | microkernel-driven TA | 16 dir lists, 32-bit | `sgxemu-pci` on q35 with the CE5300's ID (8086:089b), or Clover Trail's 1 MiB BAR with the window at its offset | the window size and what lies past 16 KiB; which EVENT_STATUS bits the TA/3D raise and in what order; the timer's divider; the event-PDS registers' offsets; whether bank 0 is the whole window |
| SGX530 (OMAP3630) | CORE_ID at 0x10 | USSE1 (530 subset) | 8-word | host-tiled (no TA in use) | 1 dir list, 28-bit VA | `sgxemu` on ARM virt with an SGX530 compatible | the done bits of its invalidates; the OCP wrapper's other registers; the MMU's 28-bit layout |
| SGX540/535 | no facts in our docs | USSE1 | ? | ? | ? | either | everything; nothing should be guessed past the identity |

### The code cache and the JIT

The interpreter in `usse2.c`, `usse2_float.c` and `usse2_lowp.c` stays the reference: it
is what the docs are checked against, and it is what runs when the cache is off. The cache
(`usse2_jit.c`) only takes away work that does not change what a program does. Profiled on
dEQP-GLES2 cases, the interpreter spent well over a third of its time fetching each
instruction through the MMU (two page-table reads and the word's own read, every time it
ran) and another tenth decoding it again; the ALU work itself was small. The cache works
in three layers, each switched on by the mode.

At `SGXEMU_JIT=1` a code page is read once per core, requestor and page: its words are
kept with their decode, and a task runs from the copy. The copy is checked again at the
start of every epoch. An epoch starts whenever the host comes in (`sgxemu_run()`, a
register write, a power-on), since the host may have written memory in between, and
whenever the model itself writes a kept code page or a page table a kept page was walked
through; `mmu.c` reports every model write to the cache for that. The same epochs govern
the MMU walks the cache keeps for data reads (textures, the PDS, vertex fetches), so a
translation is never older than the hardware's own TLB would be allowed to be. The
pixel tasks of a quad run in lock step in the interpreter, an instruction each in turn,
because derivatives and samples read the neighbors. Most instructions touch only their
own task, so where every running task's next instructions are all of that kind, the cache
runs a stretch of task 0's, then the same number of task 1's, and so on; the tasks end an
equal number of steps on with the same state. Which words are private is not taken from a
table but measured: each new word is run once on a scratch device with patterned
registers, predicates all true and then all false, and it counts as private only if it
changed nothing outside its task, did not fail or end, and counted one instruction.
Samples, derivatives, memory operations, emits and register transfers are excluded
before that. Finally the cache has its own handlers for the simple integer words (limm,
the bitwise class, nop, wdf, idf, fa44, phas and the branches) and for the U8 color
work of lowp shaders (sop2 and sopwm). Their fields come from
`sgxemu_usse2_lowp_describe()`, which only reads the word, so the decode stays in the
interpreter's files. A sopwm's selects are planned when the word is decoded: each is a
byte of zero, s1 or s2 at a fixed shift, flipped where complemented. The float classes
are split in the interpreter itself: `sgxemu_usse2_float_decode()` reads a word's fields
once into a form, and `sgxemu_usse2_float_run()` runs it from them, the interpreter's
own run (its `_exec` is the two in turn). The cache keeps each float word's form and
calls the run, so there is one float implementation and no float decode per step. Every
other lowp word goes straight to its executor without the integer decode.

At `SGXEMU_JIT=2` each private stretch of a page also becomes one x86-64 function, written
by a small emitter in `usse2_jit_x86.c` into an executable buffer. Only integer
instructions are written out: nop, wdf, idf and fa44 become a counter update, limm a
store, and, or and xor and the immediate shifts a load, an operation and a store,
predicates a test and a jump. Every other word, every float word included, is a call of
its handler, with the task's pc and the instruction counter brought up to date first. No
float is ever computed by code the emitter wrote, so the float results cannot differ by
construction. On a host that is not x86-64 Linux, or where no executable memory can be
mapped, mode 2 falls back to mode 1.

The mode comes from the `SGXEMU_JIT` environment variable (0 off, 1 cache, 2 native), and
`make JIT=N` sets the default when the variable is unset. The default is 2, since the full
dEQP-GLES2 run ended every case as the interpreter did; `SGXEMU_JIT=0` is the way back
to the interpreter alone, for a fidelity question or to rule the cache out. `SGXEMU_JIT_STATS=1` prints at exit what the
cache did, including, by instruction class, how many words the interpreter still ran.

Equality is checked three ways. `SGXEMU_JIT_CHECK=1` makes the cache check itself as it
goes: each own-handler step is run again from a snapshot by the interpreter, and each quad
stretch (and each mode-2 function) is run again in lock step by the interpreter's own fetch
and execute. The tasks, the secondary attributes, the counters and the error text must be
byte-identical, and the run aborts at the first difference. `make test` runs
`sgxemu-jit-test`, which runs random words of every class the cache handles, and every
word of the programs in any directory given (such as an `SGXEMU_DUMP` corpus), through
the own handler, the interpreter and a one-word mode-2 function from eight random states
each and compares the results. And the dEQP lists compare end to end: the same statuses
as the interpreter, and byte-identical `SGXEMU_DUMP` frames. `ci/run-ci.sh` runs its dEQP list with the default
and then the list's first 30 cases with `SGXEMU_JIT=0`, so the reference stays in use.

Two pieces of `sgx544_3d.c` were made cheaper by the same rule, same arithmetic in the
same order. The rasterizer now tests only the pixels inside a triangle's bounding box
(and one more each side), since a pixel center outside the box cannot pass every edge
test. It also works out the perspective weights only for the pixels of a quad with a
covered pixel, the only ones a task reads. A pixel task now starts as a copy of one made
per object (zeroed, with the object's primary attributes), not a clear and a copy each.

Measured numbers are kept in the table below. "Interpreter" is the emulator before the
cache landed, and each mode is the same tree with `SGXEMU_JIT` set. All runs went over
libfakegpu-emu on one PC thread; the time is user CPU time, which is steadier than wall
time on a shared machine.

| Run | CI dEQP-GLES2 list (298 cases) | Speed-up | kmscube, x86-64 KVM guest |
|---|---|---|---|
| Interpreter (before the cache) | 193.9 s | 1.0x | 1.1 FPS |
| `SGXEMU_JIT=0` | 191.7 s | 1.01x | 1.2 FPS |
| `SGXEMU_JIT=1` | 52.5 s | 3.7x | 5.5 FPS |
| `SGXEMU_JIT=2` (the default) | 47.6 s | 4.1x | 7.4 FPS |

The four list runs went side by side on the same machine, and all four ended every case
the same way. kmscube drew 1280x800 through the QEMU device (mode 1 on an earlier build of the cache).
Its shaders are float work, which mode 2 still hands to the interpreter's executors. The full dEQP-GLES2 list
(17,165 cases) took about 4,730 CPU seconds at `SGXEMU_JIT=0` and about 1,900 at
`SGXEMU_JIT=2`, on a loaded machine. The two runs ended all 17,165 cases with the same
status, and both differ from the tablet's own run in the same 19 cases: 14 of them are
QualityWarnings on the tablet that pass here, and 5 pass on the tablet but end here as
four CompatibilityWarnings and a QualityWarning.

Where the time goes now, sampled at `SGXEMU_JIT=2` on the CI list: about a tenth is the
copy that starts each pixel task, and the per-pixel weights and the U8 color handlers
take a tenth or less each. The rest is spread thinly over the sampler, the float
executors and the quad loop. The obvious next steps are float words in the emitted code
(which must keep the interpreter's double arithmetic and its rounding, operation by
operation), smaller pixel task starts, and texture fetches.

Nothing in the cache is SGX544-specific beyond the USSE2 decode it borrows from
`usse2.c`. Another USSE2 core (the SGX543, the SGX554, or another SGX544 part) uses it as it
is. A USSE1 core (SGX530, SGX545) would need its own `sgxemu_usse_describe()` and probe
exclusions for its classes; the page cache, the epochs, the kept walks, the quad
stretches and the x86-64 back end don't depend on the ISA.

### Where it stands

| Milestone | State |
|---|---|
| (a) plan, library, register map, profiles, unit tests | done: `make test`, 106 checks, 433 float-class and 369 lowp-class checks, and the code cache's 1.4 million random words; `make check-dis` identical to sgx2-disasm over the microkernel |
| (b) the microkernel boots and answers NULL jobs | done, in the guests (below): the kernel's own start path, HOSTCTL_INIT_STATUS written by the microkernel in the model |
| (c) a transfer or clear gives the right pixels | done: the 3D kick, the pixel PDS and task, the end-of-tile task and the PBE; our Vulkan driver's clear passes over libfakegpu-emu |
| (d) a QEMU guest loads powervr_sgx and passes the NULL-job tests on MP2 and MP1 | done on x86-64 q35/KVM (sgxemu-pci) and ARM virt (sgxemu), with `a31-mp2` and, with the driver's one-core support, `omap4470`. With this tree's driver and microkernel, `ci/guest-ci.sh` passes all 14 of `powervr_sgx_test`'s default set on `a31-mp2` (600 NULL jobs in about 235 ms) |
| (e) the triangle | done: the TA (VDM, state and vertex programs, clipping, viewport, culling, binning) and the 3D's rasterizer; our Vulkan driver's tri, vary and cull pass over libfakegpu-emu, every pixel |
| (f) a live display | done: kmscube in the x86 guest through the kernel's TA path and the microkernel's render, scanned out on a virtio-gpu card (tools/sgxemu/README.md, "Seeing the frames"); about 1 FPS at 1280 x 800 |
| (g) dEQP-GLES2 against the tablet's results | done on the tablet's own case list: with our GLES driver at the revision of the tablet's full run (2026-12-22), the emulator ended 17,108 of 17,165 cases with the tablet's status, in 30 minutes on 3 processes. With the model fixes since, the 57 differences are 20 (the 58 cases rerun; below, "Where it differs from the tablet"), one of them new: texturecubelod |

The emulated PCI part runs at the A31's 300 MHz whatever the profile, so the OMAP4470
profile's 307.2 MHz timer runs 2% off in that guest.

### Where it differs from the tablet

Measured against the tablet's full run (17,165 cases), counting every status, both
ways. After the first whole run here, the dynamic-index loads (32 cases), the clipped-fan cracks (2), fdsx
(1), cube repeat (3) and the cube corner level (14, below) were fixed and rerun by group.
What is left:

- (Fixed 2026-12-23.) The 14 texture.mipmap.cube.generate cases ended QualityWarning on
  the tablet and Pass here: in a read-back the tablet picked the next level up for one
  corner pixel (emulator probe 11). emulator probe 12's sgx_cubecorner found the rule ("Settled
  on the hardware", the cube level); with it the 14 end QualityWarning here too, and the
  267 cube cases rerun (mipmap.cube, filtering.cube, vertex.cube, size.cube, the cube
  formats and texture_functions) all end as on the tablet.
- rasterization.interpolation: the colors are the tablet's wherever both draw a pixel (the
  same job's images). What differs is coverage: 6 to 19 pixels a case. Each is a pixel
  whose center lies within about 0.003 px of the 1-px parallelogram's long edge, lit one
  row over on the tablet, in either direction. emulator probe 12 settled the precision: the
  hardware's positions are on the model's 1/16 px grid. What is still open is which pixel
  lights when the rounded edge passes exactly through a pixel center (the open questions,
  "Lines"). dEQP's status turns on these pixels: basic.lines gives QualityWarning here and
  passes on the tablet, while line_strip and projected.lines give QualityWarning on both.
- flush_finish.flush, finish, wait and finish_wait end CompatibilityWarning here and Pass
  on the tablet (flush_wait warns on both). These cases time the GPU against the CPU, and
  the model is slower than the hardware, so the difference is expected. It is not a model
  error.

### GLES3 and Vulkan against the tablet

Our GLES driver with ES 3.0 on and our Vulkan driver, neither in this tree yet, ran the
tablet's lists over libfakegpu-emu, built from the source revision the tablet ran
(2026-12-23):

- dEQP-GLES3's integer and struct varyings, flat interpolation and flat shading (26
  cases), one case a run: 26 of 26 as on the tablet, all Pass.
- The Vulkan driver's enum, clear, tri, vary and cull cases: all pass, and the CRC of
  every read-back is the tablet's.
- Eight GLES2 groups of the same tablet session (314 cases) all end as on the tablet, and
  so do the 18 known non-passes since the cube corner level (below).

No model change was needed for these beyond the cube corner level. Their CI lists come
with those drivers.

mesa/tests' sgx_linebench and sgx_xfbcap aren't in CI. Both open a desktop GL context
through libOpenGL or libGL and need GLSL 1.30 (GL 3.0, and transform feedback for xfbcap).
The SGX544's driver gives GL 2.1 and GLSL 1.20 (sgx_gl21_544 version), and neither guest
driver build has a libGL, so they are SGX545 tests. They join CI when an SGX545 profile
does.

### Occlusion queries

libfakegpu-emu offers `DRM_POWERVR_SGX_EXT_VIS_RESULTS` on a render, as the kernel does on
the SGX544. It does by register what the kernel does, from the uapi and pvrsgx_transfer.c's
sgx544_vis_setup:

- Every render has a page of result words, cleared before it starts. Its address is in each
  core's `0x04c0` (`SGX544_CR_VIS_RESULTS_BASE`).
- Once the render is done, the first 8 words are copied to the client's buffer at its offset
  (pvrsgx_render_job_done).

In the model's ISP, a draw whose ISP A word has b14 (`SGX544_ISPA_VIS_TEST_FLAG`) writes 1 to
the word that its ISP B word's b0-11 name. It writes when one of its samples passes the depth
and stencil tests inside the visible bits. This is the tablet's rule (sgx544-a31.md "Spec
answers", Q5): the word is 1, not a count, and nothing writes a 0 over it.

The model counts no sample of a punch-through (discarding) draw. That was measured on the
SGX545, not on this core (sgx_state.c's queries comment). The driver reports a floor for such
draws anyway.

Before this, the driver had no counters on the PC. dEQP-GLES3's state reset then failed
after each case, so every GLES3 run stopped after its first case.

**Results with the counters.**

- A GLES3 case list now runs as one batch.
- dEQP-GLES3.functional.occlusion_query passes 62 of 62, as one batch. The tablet has no run of
  that group yet.

**The `query` case without vissplit.** The case fails without vissplit, and the failure is in
the driver, not the model:

- Past the eighth query in a frame, the driver spills a query to its store from the pixel
  program (vis_reg's -1).
- The SGX544's draws never make that store.
- So the four visible late queries read 0.

The tablet passed `query` on 2026-12-20, before the adaptive split (#571) was merged.

### What the model assumes (not in our docs)

- The PDS code starts at the first 16-byte row from which every word up to the first HALT
  is nonzero (EVENT_PDS_DATA0/1 have no documented meaning). Only DOUTU word 0 is used.
- A write to EVENT_STATUS sets only SW_EVENT (b14), as the microkernel raises it.
- Only core 0's EDM starts tasks, one task at a time; emits from an event task are held
  until it ends.
- `isub16`'s upper half (isubu16's is 0xffff on the hardware), `ima16`'s write width, test
  condition terms of 3: our reading, marked in usse2.c.
- The USSE's data requests fault with the code fetch's requestor bit (b12).
- Any of the reset's bypass bits in BIF_CTRL drops every access (nothing faults).
- CLKGATESTATUS reads idle; the timer runs from power-on.
- Our kernel's TA path, as the model answers it (the kernel gets each of these on the
  hardware; what raises them there is our reading): a DPM clear raises its done bits at
  once, whatever 0x0204 holds; 0x024c b0 also raises EVENT_STATUS2 b5, and b2 raises
  EVENT_STATUS b19; the master's SLC command (0x4d34) and its command handshake
  (0x4368, 0x436c, 0x4370) complete at once.
- Every core the TA kick was written to reports TA_FINISHED and marks its own region
  headers; the TA ends each tile control stream whose first word is 0 (on the hardware
  the TA writes the streams of a TA scene).
- The master's EVENT_PDS_ENABLE (0x4a58) starts the event program for any core's
  events; a TA scene's render raises EVENT_STATUS b0 (pages freed) before its end when
  0x063c is not 0.
- The texture unit (src/sgx544_tex.c). Our driver's words and layouts, which the
  hardware read right, are the spec (sgx_tex544.h). What the model adds is listed here:
  - LINEAR is the usual bilinear filter at texel centers.
  - A mipmap's level is the usual log2 of the coordinate's screen-space scale, taken
    from the 2 x 2 quad for the PDS's samples, with MIP_LINEAR blending two levels.
  - A primitive's pixel tasks run in 2 x 2 quads, one instruction from each task in
    turn, with the quad's uncovered pixels as helpers that write nothing. An smp takes
    its derivatives from the quad's coordinates: rows' and columns' differences, as the
    PDS's samples do. A quad whose tasks have branched apart samples level 0. Its
    explicit lod and bias (a pair-numbered source) are used as given. A vertex task's
    smp has no derivatives and, without a level, reads level 0.
  - A strided texture filters as MAG_LINEAR says, both ways.
  - The texel's reads report as the ISP's requestor.
  - The half-float codes 0x0b, 0x11 and 0x1b (the A31 notes' "Q2", probable) hold one,
    two or four halves a texel, read as the 8-bit formats with the same T3 select are.
  - Projective reads and gradients fail cleanly.
- A DOUTT takes src1's pair, then src2's. The driver's DOUTTs, whose selects are all 0,
  hand over T0 to T3 that way.
- The ISP's per-pixel order is GL's: the visible bit, the stencil test, the depth test,
  each stencil op (sfail, zfail, zpass) as GL defines it under the write mask. The fields
  are our driver's (sgx544_words.h, the SGX545's layout). A pass-type-3 object only sets
  or clears the visible bits under it (ISP C b25-27 = 1 sets, 0 clears), and every bit is
  set when a tile starts.
- ZLS: the kernel's registers (pvrsgx_transfer.c, sgx544_zls_setup) load a tile's depth
  and stencil before its objects and store them after, from planes of 32 x 32 blocks in
  rows, each block's pixels in rows (a float a pixel, then a byte). The real planes'
  order is the core's own; only our driver reads them, so the model's order has to agree
  only with itself.
- The TA's request base is the client's (the background block's 1 MiB base) under
  libfakegpu-emu, as the kernel's parameter buffer is not there. Region entries' stream
  offsets are from that base.
- A PDS program may cross a page. The fetch takes the next page when it is mapped, and
  stops quietly when it is not, because the model cannot tell where a program ends
  before it runs it.
- The lowp U8 multiply a*b/255 rounds to nearest (docs/ISA.md gives no rounding). A lowp
  word's h18 ends its task, as the bitwise class's does. asat is min(s1.a, 1 - s2.a), the
  reading our driver's blend state relies on.
- The polygon offset's factor scales GL's maximum depth slope, max(|dz/dx|, |dz/dy|), a
  pixel. The units' size, 2^(DEPTH_BIAS's signed low byte + 23) float32 steps, is the
  tablet's.
- Cube reads on a REPEAT axis filter across faces (hardware, the tablet's images from
  emulator probe 11, 2026-12-23, our driver): a bilinear tap past the face's edge is the texel
  across that edge, and a tap past a corner is the mean of the three texels that meet
  there. With this, texturecubelod (REPEAT, explicit level) fails here as it does on the
  tablet, and its image is the tablet's to within 23 of 255 (the residue is at the 1 x 1
  level's corners; it was 100). CLAMP and MIRROR axes stay within the face: the cube cases
  with those modes pass on the tablet and fail when they cross faces too.
- A cube read picks GL's face from the major axis, and each face wraps as T0 says. Its
  level is the quad's, from the quad's first pixel (the upper left in memory): that
  pixel's direction picks the face, and it and the pixels right of it and below it are
  each taken onto that face. The differences of their face coordinates are the
  derivatives (sgx544_tex.c cube_quad_derivs). Its evidence is emulator probe 12 (2026-12-23,
  our driver, sgx_cubecorner): each face drawn over 4, 8 and 16 px viewports at offsets 0
  and 1, 72 views of one solid color a level, NEAREST_MIPMAP_NEAREST. The tablet read the
  next level up at exactly 18 pixels. Those are the upper-left (GL) pixel of each view at
  offset (1, 1), the one pixel alone in its quad whose quad's first pixel is a helper past
  the face's corner, on another face. The rule gives those 18 and no others, and the
  probe's output on the emulator is now the tablet's, line for line. Fine derivatives with
  that face, or each pixel on its own face, do not fit (0 and 1,200 pixels off). Whether
  2D reads take their level from the quad's first pixel as well is not measured. With
  affine coordinates the two forms agree. The faces' spacing is our driver's
  (sgx_tex544.h, probable on the 544). An smp's cube direction is a run of three
  registers from the named pair, or of two registers of halves.
- A pixel sample's state words are its 2 x 2's, from the first covered pixel in memory
  order (usse2_float.c `smp_state`; a helper keeps its own, and a pixel keeps its own where
  the first one has gone elsewhere, a branch). Evidence: the tablet's images of dEQP-GLES3
  `2d_array.combinations.nearest_mipmap_linear_linear_mirror_repeat` and
  `linear_mipmap_linear_linear_repeat_mirror` (our driver, whose BAND reads then had each
  pixel's own layer's state): the one pixel of a 2 x 2 on the lower layer, the first in
  memory, showed the next pixel's layer. With this rule the emulator's images of their eight
  sections are the tablet's at every pixel but on the triangle seam (where the layer's edge
  falls on the seam and either layer passes) and 6 at a wrap's edge, and its invalid-pixel
  counts are the tablet's (88, 3, 120; 81, 116). That the state comes from the first covered
  pixel rather than the first pixel is from the seam's 2 x 2s, whose first pixel alone is
  covered and keeps its own layer.
- A discarding program: `phas.i` names phase 1, `(p1) atst8 [end]` kills the pixels whose
  predicate is false and sends the rest on to phase 1, every register kept. The atst8's
  depth and alpha words are not read. A punch-through draw (ISPA pass type 4) makes its
  depth and stencil pass updates only for the pixels its program kept.
- gl_FragCoord's position set gives z and 1/w after x and y: the window z the depth test
  takes and 1/w, both linear across the window (docs/PDS.md's source 0; not measured).
  The depth plane is evaluated exactly and rounded to a float once.
- A load's skipinv (h23) is accepted and changes nothing, as for the other classes.
- A clipped edge's new vertex is taken from its inside end, so both triangles on the edge
  get the same point (the hardware leaves no cracks there).
- A float test (test.fsub/fadd) counts bank r in pairs and compares lane 0 (hardware);
  h12-15 = 8 is the one-lane form. ima32 is src0 x (src1 & 0xffff) +/- src2 (hardware); its
  hi, cin and negp fields are not run.
- ETC1 decodes as the format defines, after our driver's byte order is undone (each half's
  bytes reversed, red and blue base colors traded), so channel 0 is blue, as with BGRA 8888.

### Settled on the hardware by our own probes

These were run on the A31 tablet (SGX544MP2) with our module, our microkernel and our blit
(`powervr_sgx_blit --copy` with its probe options, which are not in this tree yet). They
are numbered here as emulator probes 1 to 16; the GL ones are the programs in
`tools/sgxemu/probes`.

- **One end-of-render pixel event per render, not one per core** (emulator probe 5,
  2026-12-23). A 64 x 64 copy on two cores ran its end-of-tile task twice and its
  end-of-render task once, in the order A A B, every round. The model runs the
  end-of-render event once, after every core's tiles, on the last core's last tile. Which
  core the hardware runs it on is not known.
- **The events that start the end-of-tile task read data word 0, and no event reads
  word 4** (emulator probe 1, cases ep1b and ep1c, 2026-12-23). This matches the model.
- **Stores from a pixel-event task are still in the system-level cache when the job
  completes** (probes 1, 2, 4 and 5). The driver writes that cache back before each kick,
  not after a job. A test that reads such stores has to read them after the next kick
  (`powervr_sgx_blit --pe3-keep -n 2`). The model has no cache, so it shows them at once.
- **A DOUTA has two selects of its own: the value's in b10-11 and the control word's in
  b8-9** (emulator probes 7 and 8, 2026-12-23). Both use the usual select values:
  0 is src1.lo, 1 src1.hi, 2 src2.lo and 3 src2.hi. They are not the DOUT swizzle fields
  that the other DOUTs read.
  - src1 row r of the pixel-event program is memory dwords 4r and 4r+1, as the model has it.
  - The control word's b8-15 name the pa register. A control word with any of b16 up set
    (0x30000, or an in0 of 0x0002xxxx) wrote no pa register. Where it went, if anywhere,
    is not known, and the model drops it.
  - One rule fits all nine of the two jobs' cases. Under it, (b11, b10) = (0, 1) and
    (b9, b8) = (1, 0) read src1's high word into pa0, and (b9, b8) = (0, 0) uses src1's
    low word as the control word.
  - The driver's working forms, with value src1.lo and control src1.hi, read the same
    under the old model and the new one.
- **An end-of-tile event's in0 is the tile's position and two flags; its in1 is 0**
  (emulator probes 8 and 9, 2026-12-23, copies of 32 x 32, 64 x 64 and 128 x 128).
  - b0-7 and b8-15 hold the tile's position in 16-pixel units, so a 32-pixel tile's
    position is even. The 128 x 128 copy read 0, 2, 4 and 6 in both bytes.
  - Its events came in rising order with b8-15 the slower. So b8-15 is y if the tiles run
    in rows (probable).
  - b16 was set on the render's last tile only: 0x00030000 for 32 x 32, 0x00030202 for
    64 x 64 and 0x00030606 for 128 x 128. ep9c repeated probe 8's list exactly.
  - b17 was set on every end-of-tile event.
  - in1 read 0 on every 128 x 128 event (ep9b).
  - The model gives in0 this form. For a region render it sets b16 on each core's last
    region, which is a guess.
  - The end-of-render event's inputs have not been read, and the model gives it 0.
  - The probe's log is not a count of events. Two cores bump its counter at once, so
    entries are lost or doubled: a 64 x 64 copy logged 2 of its 4 tiles a round. The
    positions are still right.
  - The 128 x 128 copies themselves stored only 8192 of 16384 pixels. So did the plain
    `--copy --probe-target=128` with the blit's own program (emulator probe 10). The cause is
    in the test tool: `--copy`'s end-of-tile task always gets r2 = 0x1f
    (`COPY_TASKS_KEYS` in drm/tests/powervr_sgx_blit.c). r2 is the PBE's half pitch less
    one, so that is a 64-pixel pitch. On a 128-pixel target, rows y and y + 1 land 64
    pixels apart, and half the target is never written. The fix is r2 = target / 2 - 1,
    and it belongs in a small commit of its own to the shared blit. The in0 values do not
    depend on it.

- **fdsx and fdsy are coarse: one value for the whole quad, from its upper-left pixel**
  (emulator probe 16, 2026-12-23, sgx_deriv, our driver with ES 3.0 on). On a 32 x 32 pbuffer the tablet gave dFdx(x y) the y of one row of each quad for
  all four of its pixels, and dFdy(x y) the x of one column. For dFdx(x x) and dFdy(y y)
  it gave the difference across the even-aligned pair, with a positive sign in GL's
  axes. Of the 1024 pixels, 512 had the fine value in the first two passes, because
  half of them sit in the row or column that is used, and all 1024 had it in the last
  two. In memory the row used is the quad's upper one and the column its left one, the
  same pixel the cube level comes from: fdsx is the upper right pixel's source less the
  upper left's, and fdsy the lower left's less the upper left's. The model did this per
  row and per column (fine) until 2026-12-23. It is now coarse (usse2_float.c), and
  sgx_deriv's output on the emulator is the tablet's, line for line. No case of the tablet's full run had
  shown the difference: the 259 texture.mipmap, texture.completeness, texture.vertex and
  shaders.texture_functions cases rerun end as on the tablet, as before. Two things are
  not measured. One is whether an smp's own level for a 2D texture is coarse too; the
  model still takes it per row and column. The other is how the pair aligns on a target
  that is not y-flipped, because the probe's even rows are even in both axes.

### Settled from the tablet's own results, through our driver

- **The facing sense on the SGX544** (2026-12-23, no new tablet run). g16 bit 0 is set for
  a primitive wound counter-clockwise in memory (rows down), and an ISP word pair's second
  group is for those primitives too. ISA.md and STATE.md read both the other way, but from
  an SGX545 capture with a y-flipped window. The 544's sense follows from three things the
  tablet has shown. First, the TA's cull: sgx544-a31.md's cull read-back on the tablet found
  MTE b0-1 = 2 drops the triangles counter-clockwise in memory and 1 the clockwise ones,
  and gallium's `front_ccw` counts in the same memory sense (the same section's cull
  mapping, which passes all 18 rasterization.culling cases on the tablet). Second, our
  driver's gl_FrontFacing on USSE2 is g16 bit 0 itself, inverted when `front_ccw` is clear
  (sgx2_compile.c `s2_emit_front_face`, the `face_invert` specialization), and
  shaders.builtin_variable.frontfacing passes on the tablet (its full dEQP-GLES2 run). That holds only if bit 0
  is set for counter-clockwise in memory. Third, the driver's two-sided stencil puts the
  clockwise-in-memory face in the first group whatever the front face is
  (sgx_draw.c `build_stencil`), and all 638 fragment_ops.depth_stencil and stencil cases
  pass on the tablet (the same run), so the second group is for counter-clockwise ones. The model
  computes the winding from the window positions with y down (sgx544_ta.c), culls, reads
  g16 and picks the group in these senses, and ends all those cases as the tablet does.
  Whether the SGX545 differs or its capture's y is turned over is left to an SGX545
  profile.

### Open questions (facts our docs lack)

- EVENT_PDS_DATA0/1 and the PDS data-size field: what tells the PDS where code starts.
- What fa440700 is, and whether a worker task needs it too.
- Whether `ba` counts from the code window or the program; `setl`/`savl` encodings.
- The OMAP4470's base and IRQ (omap4.dtsi has them, not our docs).
- Lines: which pixel lights where a line's long edge, rounded to 1/16 px, passes exactly
  through a pixel center. The interpolation is settled (the tablet's colors are the
  model's), and so is the precision. On the tablet, emulator probe 12's sgx_lineedge
  (2026-12-23, our driver) placed a line's edge -3..+3/256 px, -8..+8/64 px and
  -8..+8/16 px from a pixel center, x- and y-major, both directions, at six slopes: 984
  readings. The 1/256 px offsets change nothing unless they move an end across a 1/32 px
  rounding boundary, so the positions are on the model's 1/16 px grid. Every threshold
  the tablet shows sits where an end's 1/16 rounding changes (for the slope 0.9 lines, at
  ±2.9/256 px, where an end's fraction .23 + DELTA crosses .21875). It differs from the
  model only at exact ties, where the rounded edge passes through the center. There the
  tablet's choice depends on the line's direction as well as its slope: x-major lines
  drawn low end first at slope +0.4 light the pixel past the edge, at slope -0.4 the one
  before it, and drawn the other way round the opposite. At slope ±0.9 the choice
  follows the direction alone. The model (canonical top-left on each triangle) gets 912 of
  the 984 readings. No tie rule over an edge's raw orientation and winding does better
  than 944, and a per-column DDA from the first vertex reaches 956, so neither is the
  rule. Every column of the probe's frame differs in 240 of 15,744 columns, all of them
  ties. emulator probe 13 (2026-12-23, sgx_linegrid) then drew lines with nothing rounded:
  every end on the grid, from pixel center to pixel center, at every slope k/16, both
  majors, both directions, the edge -1/16, 0 or +1/16 px off a center. The tablet lit every
  column as the model does except at exact ties: 4 of about 3,700 inner columns (the
  lines drawn high end first at k = -10 and -2, column 8) and 81 of 744 end columns (where a
  pixel center is a corner of the parallelogram, mostly the low end's corner on the
  lower edge with DELTA 0). Where only one edge passes through a center, the model's
  top-left rule holds in all but those 8 pixels. But the same local geometry (the same
  edges, in the same order, the same classes of direction) went one way in some lines and
  the other way in others, so the tablet's tie is not a function of the edges'
  orientation, and no rule over them fits. That points at edge arithmetic of finite
  precision relative to some origin, so that an exact tie is decided by a residue.
  emulator probe 14 (2026-12-23, sgx_linepos) tested that and ruled it out. It drew six of
  the shapes (x-major at k = -10, -2, -6, +7 and +4, y-major at k = -5), each in both
  directions, 21 times, at whole-pixel offsets 0..6 across and 0, 7 and 14 down within
  32 x 32 cells spread over the frame. On the tablet all 21 copies of every shape lit
  the same pixels, and each matched emulator probe 13's line of the same shape, so the tie
  does not depend on where the line is drawn, within a cell or across tiles. It depends
  on the line's direction. Drawn high end first, an x-major line leaves its low-end column
  unlit where the model lights the corner pixel, and at k = -10 and -2 column 8 takes the
  pixel past the edge. Drawn low end first, the x-major k = +7 line lights the corner
  pixel one below the model's at its low end, and the y-major k = -5 line lights its low
  end's column, which the model leaves dark. A search over a slope taken from the
  reciprocal of the major length, rounded to 8..16 fraction bits, with the line set up
  from either vertex, fitted emulator probe 13 worse than the exact model (at best 42 inner
  and 79 end columns wrong, against 4 and 81). The tie therefore comes from the line's own
  setup, and the remaining unknown is whether that setup depends on the line's length.
  emulator probe 15 (2026-12-23, sgx_linelen) drew seven slopes k/16 (k = -10, -6, -2, 1,
  3, 5 and 7) at major lengths 8, 11, 12 and 16 px, both majors, both directions, every
  end on a pixel center and the lower long edge through the low end's center: 112 lines,
  122 pixels where the tablet and the model differ. x- and y-major behave alike in GL's
  axes. The tablet's lines read as three rules, two of them the model's:
  - A pixel center on a long edge away from the ends: the pixel on the lower edge is lit
    and the one on the upper edge is not, as in the model. The exception depends on the
    length. Drawn high end first at length 11, the k = -10 and -2 lines light the upper
    pixel in column 8, three columns from their first vertex, and the same lines at
    lengths 8, 12 and 16 do not (emulator probe 13 found the same column at length 11). So
    the line's setup does some arithmetic that is not exact for 1/11. Neither a slope from
    a rounded reciprocal of the length, nor edge coefficients normalized by one, with
    6..24 fraction bits and every rounding direction, gives exactly those flips.
  - A pixel center on an end edge, inside the long edges: in at the end on the left or top
    in memory, out at the other, as in the model.
  - The parallelogram's corners: the tablet lights exactly one of the four, at the first
    vertex. Drawn low end first, that is the lower corner (in GL's minor axis). Drawn high
    end first, it is the upper corner for a rising line and the lower one for a falling
    line. 110 of the 112 lines follow this; the 2 that don't are k = +5 at length 11,
    x- and y-major, which light the upper corner. The model lights the corner that is
    top-left in memory, whichever way the line was drawn.
  The emulator's quad (two triangles, the top-left rule) reproduces the model's 112 lines
  exactly in a dev-time simulation. None of its variants matches the tablet: other tie
  rules, either diagonal, winding left as it was emitted, or the vertices nudged by a
  tiny amount along or across the line (the best leaves 88 of the 122 pixels). The rule
  is open, and the line probes stop here. A model of it would most likely keep the
  parallelogram and decide corners by the first vertex as above. The column-8 flips need
  the setup arithmetic, which these probes have not found. The model is unchanged
  meanwhile: it differs from the tablet only at exact
  ties, which real content seldom hits (dEQP's basic.lines is the one case it changes,
  QualityWarning on the emulator against Pass on the tablet).
- The projective sample forms, and fop7.
- A PCI ID for the emulated device: `1b36:5440` is a placeholder under QEMU's vendor ID, not
  an allocated one; for upstream QEMU it would need a real allocation or a different scheme.
