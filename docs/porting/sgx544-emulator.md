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
| `src/pds.c` | pds.py's interpreter in C (MOVS to DOUTD/DOUTA/DOUTU, the ALU, TST, BRA, shifts), both data interleaves. An emitted program's data rows come from the emit's control word (b23 up), its DOUTU pair from one row (MOVS b11), and its task is limited unless b0 of DOUTU word 1 is set (sgx544-a31.md "The emit's control word") |
| `src/usse2.c` | The USSE2 subset the microkernel uses, decoded from sgx2.xml's fields, with the hardware's ld h1 (as the plain load), `smlsi` increments on `[moe]` loads and stores, and `ldr` with a register index; `make check-dis` checks the decoder's text against sgx2-disasm over the whole microkernel (identical, 2591 instructions) |
| `src/edm.c` | Which task runs: EVENT_KICK2 and enabled events start the event PDS; emit queues a PDS that starts only after an event task that ran fa440700; without it the EDM is wedged until a reset; limited tasks stall at the 11th memory operation. `tests/sgxemu-edm.c` runs the tablet harness's `edm_task` lines (laid out with `AREA=0x10000 PROBE=0x30000`) on the model, to compare with the tablet's report |
| `src/pds_sgx544.c` | The SGX544's PDS: its DOUTA, DOUTD, DOUTI and DOUTT forms for the TA's, the 3D's and the pixel event's programs |
| `src/sgx544.c`, `src/sgx544_ta.c`, `src/sgx544_3d.c` | The SGX544's kicks: the TA (VDM, state and vertex programs, clipping, viewport, binning) and the 3D (region walk, rasterizer, stencil, depth, visible bits, ZLS, pixel tasks, the end-of-tile store) |
| `src/sgx544_tex.c` | The texture unit: our driver's texture words and layouts (twiddled, linear, strided), the 8-, 16- and 32-bit formats, wrap, nearest, bilinear, mipmaps |
| `src/usse2_float.c` | The USSE2 float classes (fma, falu, fscalar, fdp, the pack and move forms, smp) |
| `src/usse2_lowp.c` | The USSE2 lowp classes (sop2, the sop3 family, sopwm, the dot products, fpma) |
| `src/usse2_jit.c`, `src/usse2_jit_x86.c` | Not a model: the USSE2 code cache and its x86-64 back end, which run the same programs faster ("The code cache and the JIT", below) |
| `src/usse1_jit.c` | Not a model: the USSE1 words' side of the same code cache ("The code cache on the USSE1 cores", below) |
| `src/profile.c` | The devices, below |

### Profiles

| Name | Device | Cores | ID / rev | Clock | Window, base, IRQ | Source; guesses |
|---|---|---|---|---|---|---|
| `a31-mp2` | Allwinner A31, SGX544MP2 | 2, master | 0x01191201 / 0x00010105 | 300 MHz | 64 KiB at 0x01c40000, SPI 97 | sgx544-a31.md (C) |
| `omap4470` | TI OMAP4470, SGX544 1.1.2 | 1, no master, OCP gate | 0x01190000 / 0x00010102 | 307.2 MHz | 64 KiB; base/IRQ not in our docs | sgx544-omap4470.md |
| `exynos5410-mp3` | Samsung Exynos 5410, SGX544MP3 | 3, master | 0x01191301 / 0x00010105 | **guess** 300 MHz | 80 KiB (core 2 at 0x10000); base/IRQ not modeled | C on the GT-I9500 (2026-12-24, our module): the IDs, the window, the master's 0x4004/0x4008, core 2's array at 0x4514 ("Virtual parts" below) |
| `virtual-mp1` to `virtual-mp16` | a virtual SGX544MPn, no SoC | n, master | the A31's with n in b8-11 (0 for 16) / the A31's rev | 300 MHz | (n + 2) x 16 KiB | the two- and three-core values carried on; past three cores every per-core value is an ASSUMPTION ("Virtual parts" below) |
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

#### The SGX545's instructions in the code cache

The words the hardware probes of 2026-12-27 settled (below, "The SGX545's instructions on the SGX544")
have handlers of the cache's own, from `sgxemu_usse_describe()`'s fields, so with the cache
on none of them is fetched and decoded by the interpreter: lock and release, smoa, smbo,
imo and smr, depthf, byte and halfword ld/st, ima8, adif, adifsum, rlp and the visibility
no-ops. fdp2 and fscalar's h21 and h18 forms are float words, kept as
`sgxemu_usse2_float_decode()` forms like the rest of their class. Where a word's run would
stop the task (a lock already held, an ima8 byte past 255, rlp's predicate set, a depthf
[end] with no phase 1 named), the handler leaves that word to the interpreter before
doing anything, so the error and the counters are the interpreter's own. The memory side
of a byte or halfword ld/st and the lock's wait and sharing are usse2.c's own functions
(`sgxemu_usse_sub_access()`, `sgxemu_usse_lock_op()`), called by both.

In a quad's private stretches: release is private, since a stretch never holds a lock word
(lock reaches out: its wait and the quad's sharing depend on the order the four instances
reach it), and releases end the same in any order. adif, adifsum, the visibility no-ops,
depthf with no predicate and no [end], and smoa, smbo and imo are private; ima8 and rlp are
not (each may stop on what its task holds, which the probe can't see). smoa, smbo and imo
end a stretch, so the offsets a stretch starts with hold to its end. A task with offsets
set no longer runs on the interpreter: the quad runs stretches of the words that run
alike under offsets (no register operand they move, or a limm into r, whose handler moves
its destination), and in mode 2 those are their own functions, with limm a call of its
handler; a word the offsets stop goes to the interpreter, which stops the task as before.
Mode 2 writes a release (the lock's bit, quad and tasks cleared) and smoa and smbo (the
four offsets in one store) as host code; the others are calls of their handlers.
`SGXEMU_JIT_CHECK=1` now compares the locks too, `sgxemu-jit-test` runs random forms of
each of these words with random offsets, locks and quads, and `test_hunt_jit_quad` runs
five programs of them in a quad's four tasks on all three modes, 24 random seeds each, and
compares the tasks, locks, memory, counts and errors.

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
is. The USSE1 cores use it too, below.

### The code cache on the USSE1 cores

The SGX530, SGX535 and SGX545 profiles run their words through the same cache, under the
same `SGXEMU_JIT`, `SGXEMU_JIT_CHECK`, `SGXEMU_JIT_STATS` and `make JIT=N`. `usse2_jit.c`
keeps the pages, the epochs, the kept MMU walks, the quad stretches, the checks and the
x86-64 back end for both ISAs; `usse1_jit.c` is the USSE1 words' side of it. The
interpreter (`usse1.c`, `usse1_opnd.c`, `usse1_float.c`, `usse1_smp.c`) stays the reference.

Sampled on the SGX545's dEQP-GLES2 guest run, QEMU spent about a third of its time
in the MMU walk and QEMU's DMA path, much of it fetching USSE1 words: a walk and a read for
each word, every time it ran. Another twelfth went to matching each word against every one of
sgx.xml's patterns (`form_of()`). The cache removes both: a page's words are read once
per epoch, and each word's form is found once and kept, so a word the cache has no handler
for runs as `usse1.c`'s `exec_form()` of its kept form, which is `exec()` without the match.
`exec()` itself is now that match and `exec_form()`, so there is one run of every word.

Some words have handlers of the cache's own: mov, the bitwise class (and, or, xor, shl,
rol, shr, asr), limm, ba, br, lapc, nop, idf, wdf, phas.i, and fmad, fadm and fmsa where
their operands are f32. Their fields come from `sgxemu_usse1_jit_describe()` in `usse1.c`
(and `sgxemu_usse1_float_describe()` in `usse1_float.c` for the float words), which only
read the word, so the decode stays in the interpreter's files. A word is described only where its run cannot stop the task but by
its [end]: each operand is in a bank `usse1_read()` and `usse1_write()` always find (r, o,
pa, sa, i, the indexed banks, and for sources the immediates and constants), no field
the interpreter stops on is set, and the predicate is not pn. The handlers read and write
through `usse1_opnd.c`'s own operand functions, so the MOE's increments and swizzles apply
as they do in the interpreter, and they keep the counters, the time words and the task's
history ring as `exec()` keeps them. Every other word, the other float words, pack, lowp,
test, movc, smp, ld, st and emit among them, runs as the interpreter's.

The SGX545 3D's quads go through `sgxemu_jit_quad()` as the SGX544's do. Which words are
private is measured as for the USSE2, on a scratch device with a USSE1 task; a sample, a
derivative, ld, st, and every special word but the branches, the MOE and format-control
words, limm, nop, idf, wdf and phas.i are excluded first (`sgxemu_usse1_reaches_out()`). A
USSE1 word that ends its task and does nothing else outside it (a mov, limm, bitwise or
phas.i with [end]) is private too, and ends its run as a branch does, so a pixel program's
last words run in their stretch instead of in lock step. A private run on a task run alone
(a vertex, state or microkernel task) also runs as one host function at `SGXEMU_JIT=2`.

At `SGXEMU_JIT=2` the x86-64 back end writes the words with handlers of the cache's own as
host instructions: mov, the bitwise class (by an immediate or by a register), limm, ba, br,
lapc, nop, idf, wdf, phas.i, and fmad, fadm and fmsa on f32 operands. The float words compute
in SSE2 doubles rounded to f32 after each product and sum, as `usse1_float.c`'s `f32_mul()`
and `f32_add()` do, with its flush of denormals to zero on the way in and out; a lane whose
result is a NaN calls `usse1_float.c`'s own computation (`fl0_value()`, shared with
`exec_float()`), since which NaN a sum or product of two NaNs keeps is the compiled code's.
On a host that evaluates floats wider than f32 (x87, `FLT_EVAL_METHOD` 2) fmad stays the
interpreter's. Every other word is a call of its handler.
A USSE1 word's registers depend on the MOE state (smlsi's increments and swizzles), so the
back end resolves them, iteration by iteration, for the state of the task the function is
made for, and the function starts with a guard comparing the task's 12 bytes of MOE state
with that one. Where they differ the function returns having run nothing and the handlers
run; a function its guard turned back 16 times is made again for the state at hand. After
a word that changes the MOE state the rest of the run is calls, and an indexed operand is
read through its handler. Each host word keeps the counters, the time words and the history
ring as `exec()` keeps them. `SGXEMU_JIT_STATS=1` prints how many instructions ran as host
instructions and how many runs a guard turned back.

`make test` runs `sgxemu-usse1-jit-test`: random words of fmad's class, mov's, the bitwise
classes and the special class, and words of each form the cache handles, through the cache's handler,
the interpreter and a one-word mode-2 function made for the state it runs from (and run
again with another MOE increment, which its guard must turn back), from random task states
with random MOE increments and swizzles, index registers and internal registers, on the
`ce5300` and `omap3630` profiles.

On the SGX545's dEQP-GLES2 guest run (`ci/guest-deqp.sh`, `PROFILE=ce5300`, every 8th case
from the first: 2146 cases, `SGXEMU_GUEST_TRACE=0`), QEMU took a median of 559 CPU seconds
with the interpreter alone, 247 at `SGXEMU_JIT=1` and 220 at `SGXEMU_JIT=2`, 2.5 times as
fast. About 2.4 billion USSE1 instructions ran. At `SGXEMU_JIT=2`, 65% of them ran as host
instructions (every word with a handler of the cache's own), and all but about 1.3 million
rounds of the quads' work ran in stretches. The guest gives each job 120 s, no job timed out
in any mode, and every mode ended all 2146 cases with the same status. The microkernel's
boot with `powervr_sgx_test`'s NULL jobs, and the SGX535's `powervr_sgx_blit` copies, are too
little work to time (a second or two of CPU in every mode). 59% (SGX545), 61% (SGX530) and
94% (SGX535) of their instructions ran as host instructions, and `SGXEMU_JIT_CHECK=1` found
no difference on any of them or on the dEQP run.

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

`exynos5410-mp3` and the virtual parts run the driver's three-core and any-count paths
("Virtual parts" below). The emulated PCI part runs at the A31's 300 MHz whatever the
profile, so the OMAP4470 profile's 307.2 MHz timer runs 2% off in that guest.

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

### Virtual parts (2026-12-25)

The `virtual-mpN` profiles are SGX544MPs with 1 to 16 cores, the family's range, for
trying the driver, the microkernel and Mesa at core counts no board has. Every per-core
register follows the values settled on the A31's two cores and the Exynos 5410's three
(C 2026-12-24 on the GT-I9500, our module: MASTER_CORE_ID 0x01191301, the window to
80 KiB, 0x4004 a field per core, 0x4008 0x8 at rest, core 2's array at the master's
0x4514); `virtual-mp2` is the A31's layout and `virtual-mp3` the Exynos 5410's. Running
more than three cores needs a kernel and a microkernel built for the count, which this
tree's driver does not have yet; a kernel may also run fewer cores than the part has.
run-guest.sh's `--firmware-also FILE` puts
the other images in the guest. `trace=32` (`SGXEMU_TRACE_RENDERS_FLAG`) logs each render's
kicked cores and the tiles each core drew; `struct sgxemu_stats.core_tiles` counts them.

What the model does for any count, with what is known and what is an ASSUMPTION:

- The window is (n + 2) x 16 KiB, core c's bank at (c + 2) x 16 KiB (C on two and three).
- MASTER_CORE_ID b8-11 holds n; sixteen reads 0 there (ASSUMPTION: the field is four
  bits, and b12 reads 1, so it cannot grow). Every core's CORE_ID reads the same.
- MASTER_CORE (0x4000) b0-3 is the enabled cores - 1 (b0-1 C; b2-3 an ASSUMPTION). A write
  that enables at most the part's cores is taken as the clock write that turns them on,
  and the cores it enables are the ones the TA marks an array for; a write past the
  part's (any value of b0-3 >= n) leaves the clocks off.
- 0x4004 has a 2-bit field per core (C on two and three); a core's own bank hangs the bus
  while its field is 0 (C for core 2 on the MP3 under 0xa), the same for every core
  (ASSUMPTION). Bank 0's broadcast writes reach every core whatever its field
  (ASSUMPTION).
- 0x4008 reads core c's clock state at b(c), 0 for an idle core, with b(n) to b3 reading
  1 above an n-core part's cores: 0xc on two (C), 0x8 on three (C), 0 from four up
  (ASSUMPTION). The model's cores are always idle between renders, as their CLKGATESTATUS
  is.
- 0x4020 takes the same 0x2aa for every count and nothing in the model reads it
  (ASSUMPTION: what its five fields do is U).
- Core c >= 1 walks the region array at the master's 0x4510 + 4 (c - 1) for cores 1 to 3
  (cores 1 and 2 C), then from 0x4520 + 4 (c - 4), past the stride word at 0x451c
  (ASSUMPTION).
- Every kicked core walks its own whole array, so on N cores each tile is drawn N times
  into the same target, as on two and three. How the hardware splits the tiles between
  the cores is U; the model's split is "every core every tile".
- `ldr` with its index in a register reaches every bank of the window, core 2's at word
  0x4000 up (C 2026-12-26 on the GT-I9500 for three cores: index 0x4087 read the mark the CPU
  wrote to core 2's 0x021c, so it does not wrap; past core 2 an ASSUMPTION). The any-count
  microkernel does not use it.
- Only core 0's timer counts, and only core 0's EDM starts tasks, as on two cores.
- The master's soft reset resets every core, as on two (MASTER_SOFT_RESET's core bits for
  more than four cores are U).

On 2026-12-25 our driver, microkernel and Mesa (our working branches, with the any-count
kernel) ran on `virtual-mp1`, `-mp2`, `-mp3`, `-mp4`, `-mp8` and `-mp16`, on `a31-mp2`
and `exynos5410-mp3`, and on `virtual-mp8` at the default cap of three, in the x86 guest:
powervr_sgx_test's NULL jobs, sgx_tri544 at 256 x 256 and 128 x 128, sgx_vk544's five
cases and 44 dEQP-GLES2 cases each gave the same results on every count, the tablet's
(its Vulkan CRCs, and the dEQP statuses of deqp-gles2-expected.csv), with no reset and
no fault. Every kicked core drew every tile. The any-count image ran on two and three
cores too.

### What the model assumes (not in our docs)

- The event program's code starts at word 4 x EVENT_PDS_DATA0 and its data is in 2-dword
  rows (hardware, sgx544-a31.md "Event programs with several data rows"); the model loads
  all its fetched words as data, as an emitted program's are (hardware for those only).
  An event started through the master's enable has in0 b2 (EVENT_STATUS b0), b3 (b18) or
  b4 (b13), and one through core 0's own enable in0 0 (C 2026-12-26 on the GT-I9500 and the A31,
  round 5; b0's flag on the GT-I9500 only, as no b0 event came on the A31);
  ASSUMPTION: events that rise together give their flags ORed in one start, and any other
  master event gives 0. Every start has EVENT_TIMER in in4 (C on both), as written, not
  run down.
- A DOUTD in an emitted program with no DOUTU loads nothing (where its words go is not
  known). A task the suspend word restarts never ends, so an event task's held emits never
  start (not tried on the tablet).
- ASSUMPTION (round 4's stand-ins, not settled on the tablet): before any write to the
  index registers an indexed read gives 0 and an indexed write is dropped (the tablet read
  0 after loading the module, so the power-on value itself is unknown); indexed r, o and pa
  are numbered as indexed sa is, which only sa was tried with; the other group's op 5
  (`fd200000`) goes on at once, as the model's SLC has no flush to wait for; a limited
  suspended task's restart starts its ten memory operations afresh (on the tablet the
  budget no longer stopped it, by what means is unknown).
- The region-header clear (0x0380) is done at once, for the 2 x 2 grid at 1x only (a 4 x 4
  grid's array is left as it was), and needs no BIF_BANK0 setting.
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
  EVENT_STATUS b19 (b1 raising b21 is C, below); the master's SLC command (0x4d34) and
  its command handshake (0x4368, 0x436c, 0x4370) complete at once.
- Every core the TA kick was written to reports TA_FINISHED and marks its own region
  headers; for each inside tile without a host-written stream the TA writes word 1 (from
  0x1000 up, see "Settled on the hardware by our own probes") and ends that stream (on the
  hardware the TA writes the streams' objects too).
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

- **Rounds 1 and 2 of the EDM questions** (C 2026-12-25, A31; sgx544-a31.md from "The
  emit's control word" to "The region-header clear", the tests in sgxemu-test.c's round 2
  section). The model now has: an emitted program's data rows from the emit's control
  word (b23 up) and its code after them; the DOUTU's two words as a pair from one row;
  the ten-operation limit lifted by b0 of DOUTU word 1, not by the control word; the event
  program's code at word 4 x EVENT_PDS_DATA0 with its data in 2-dword rows; in0 telling a
  KICK2 start (0x10000) from a timer start (2, with the timer in in4); DOUTA's selects; a
  DOUTD's words to the started task's primaries; `ldr` with a register index and its
  destination in l21-27; the core register store's four forms; `setl` and `savl` as
  instruction indexes; ld and st with h1 as the plain forms; g21 0x1f in an event task
  and 0x1e in an emitted one; and the region-header clear (0x0380) for the 2 x 2 grid.

- **Round 3 of the EDM questions** (C 2026-12-25, A31; the facts are in
  sgx544-a31.md under "Round 3", the tests in sgxemu-test.c's round 3
  section). The model now has:
  - EVENT_KICK (0x0ac8), core 0's bank or bank 0, as a doorbell: it reads the word at
    EVENT_KICKER through the MMU with the PDS's requestor (an unmapped address faults and
    starts nothing) and starts the event program with in0 = 0 and in2 = 0x40 | the doorbells
    before it << 16. A KICK2 start carries the same count in in2. Core 1's doorbell is
    ignored (logged).
  - A DOUT MOVS's first word by b10-11 and its second (the limit's) by b8-9, for event and
    emitted programs alike; the ten-operation limit for event tasks too.
  - `emit.t2`'s operands as register pairs, its third word as in0 (b0-23) and in2 (b24-31),
    and h7 sending the program's DOUTD to sa.
  - sa writes (limm, or, testmask aside) from an event task dropped; the code cache leaves
    such limm and bitwise writes to the interpreter.
  - The event timer's five starts per reset: the sixth sets the EDM wedged, after which
    0x0b10 reads without b16 and no event starts a task.
  - 0x0b04 reading 1; the dword load's h0 accepted (DRC 1, done at once).
  sgxemu-edm takes the harness's `wr2=` (written after the poke point) and `enable=`, and on
  the round's door, dsel, emit6 and ldh0 lines gives the tablet's words, except
  `ld-h0-drc0`: the model's load is done at once, so a `wdf` on the wrong counter still
  sees it. Round 4 replaced two of these: the five starts and the dropped event-task sa
  writes.

- **Round 4 of the EDM questions** (C 2026-12-26, A31; the facts are in
  sgx544-a31.md under "Round 4", the tests in sgxemu-test.c's round 4
  section and in tests/edm-round4.lines, which `make test` runs through sgxemu-edm against
  tests/edm-round4.expect). The model now has:
  - One budget of ten memory operations for all limited tasks between resets
    (`limited_ops`, SGXEMU_LIMITED_MEM_OPS), instead of ten per task and the timer's five
    starts; the eleventh stalls its task and wedges the EDM, and 0x0b10 b16 reads clear
    once an event has been refused since (`edm_refused`). The timer starts a task every
    period.
  - The suspend word starting its task again at its first instruction (`entry`), the
    registers kept, the shared budget cleared for a limited task, counted in
    `stats.suspends`. A suspended task never ends, so it runs until the run's budget and
    stays live, as on the tablet.
  - sa writes from EDM tasks dropped until a DOUTD has loaded the core's secondaries since
    the reset (`sa_loaded`), for event and emitted tasks alike, in usse2.c, testmask and
    the lowp classes.
  - ld and st with h8 and h9 and their write-back, a repeated load without moe keeping its
    base register and counting as one operation.
  - The index registers (destination bank 6) per core, surviving the soft reset, and
    indexed operands (source bank 4, destination bank 3) with the bank in b5-6 and an
    offset in b0-4 read through index register 1. Before any write an indexed read gives
    0 and an indexed write is dropped (the tablet read 0 after loading the module; the
    model's power-on value is a stand-in). The code cache's probe treats an index-register
    write as the core's, so such words run in lock step.
  - str's predicate from h9-10 (pred2); ldr ignores h9-11.
  - ima32's h20: src1's high half, the product shifted up 16.
  - The other group's op 5 (`fd200000`, `fd200001`) done at once. (Superseded on
    2026-12-27: it is lock #0, below.)
  - 0x4d10 reading 5 at power-on, 0x4d2c setting its b1, 0x4d14 clearing the bits written
    (b1, b2), 0x4d34 reading 0xf0 at power-on.
  sgxemu-edm now keeps one device for all its lines, with `prereset=never` skipping the
  reset pulse between runs, ticks the event timer through `wait_ms=`, and prints each
  run's own counts and error (`sgxemu_clear_error()`). On round 4's lines it gives the
  tablet's words except where listed at the top of tests/edm-round4.lines: the stale
  register an ima32 h17 operand read, older sa contents the tablet held where both dropped
  the writes, the timer register's value and the time-bound counts, and two stores into
  the program's own page that faulted on the tablet (the model maps it writable). Since
  2026-12-27 the o5-* lines are lock #0 and match the tablet; `power=on` marks each batch's
  first line, the module load's power-up.

- **Round 5 of the EDM questions** (C 2026-12-26, on the GT-I9500's SGX544MP3 and then the
  A31, which gave the same words; sgx544-a31.md "Round 5"; the EDM-task ones have cases in
  tests/edm-round5.lines, which `make test` runs against tests/edm-round5.expect):
  - A store without moe steps its base register and its data by the MOE's src0 and src2
    increments, as one with moe does (smlsi src0 0 held the base, 2 stepped it by two
    registers; src2 0 stored the first data register twice); a load without moe still
    holds its base and steps its destination by one whatever smlsi set.
  - The bitwise class runs with h21 (b53) set as without it.
  - The class 0x07 word of `gl_Position = a`, `83000000 38801521`, copies pa0-pa3 to the
    four outputs of its slot (l19-21), o(4 slot) up, reading pa as it stands (slots 0 and
    1 ran; the word is usse2-isa.md's, class 0x07). Any other 0x07 word still stops the
    task.
  - The event program's in0 for the master's events, as above.

- Facts from the A31 (SGX544MP2) that the model lacked until 2026-12-26, each with a test in
  tests/sgxemu-test.c:
  - **The state load's second event** (C 2026-12-15, A31; sgx544-a31.md "Ninth round").
    After the load (0x0694 = 4, 0x0698 = 4, 0x024c = 2) EVENT_STATUS reads 0x00200100.
    A write of 0x024c with b1 set now raises EVENT_STATUS b21, as b0, b2 and b3 raise
    theirs (`test_otpm_load_event`).
  - **The pixel control word's b13 and b14 carry address bit 31** (C 2026-12-11, A31).
    With b13 set the PDS fetches the primary pixel program at (state word b0-26) << 4
    with bit 31 set; with b14 set the same holds for the secondary. The 3D applies both
    in its object path and its background path, which share one shading step
    (sgx544_3d.c `pixel_pds_addr`; `test_pctl_addr_b31`).
  - **The TA writes the region headers' stream offsets** (C 2026-12-15, A31;
    sgx544-a31.md "Ninth round" and "Tenth round"). After the draw kick (state, draw and
    terminate in one kick) word 1 of each used tile's region header holds that tile's
    stream offset from the PB base (0x0c90): 0x1000, 0x1040, 0x1080, 0x10c0 for the
    four tiles of a 2 x 2 scene, in region-array order, a 64-byte block a tile. The model's
    TA now writes word 1 for each inside tile at the scene's terminate, from 0x1000 up in
    array order, and ends each of those streams (`test_ta_stream_offsets`). Its own
    choices:
    - ASSUMPTION: the first stream is always at 0x1000. On the tablet the free list gave
      the PB's pages 0 and 1 (objects, then streams); the model has no DPM allocator.
    - ASSUMPTION: a second core's array (its own 0x021c) takes the blocks after the first
      core's.
    - ASSUMPTION: every inside tile is a used tile (the tablet's four were all inside).
    - model: an inside tile whose word 1 already leads to a stream the host wrote (a
      readable, nonzero first word, as our driver's client-written streams have) is left
      as it is, word 1 included, since the model draws the TA's triangles from its own
      scene and those streams carry the host's objects.

- **depthf writes the pixel's depth** (2026-12-27, probes on the A31;
  usse2-isa.md "Writing pixel depth" and sgx544-a31.md "Several color targets on the
  A31"). `(p1) depthf pa1, sa3, sa4 [end]` (`f0004184 fb340404`, and `fb340004` with no
  predicate) in a discarding program's atst8 slot makes pa1's float the pixel's depth under
  ISP pass type 5 and 4; under pass type 0 no depth is written. It is group 3 op 3 of the
  special class, the SGX545 form. The model decodes and prints it (usse2.c
  `USSE_DEPTHF_*`), runs it in the interpreter, and the code cache runs it with a handler
  of its own that sets the same task fields the 3D reads ("The SGX545's instructions in
  the code cache", below). With no predicate or a true
  one it kills nothing; a false predicate kills the pixel as atst8's does (A31
  2026-12-27: a discard's rows kept the clear's depth and color), and its [end] ends
  phase 0 as atst8's does. sgx544_3d.c writes the depth it gave in place of the
  interpolated one when a pass type 5 or 4 draw's deferred depth update is made
  (`test_depthf_task`, `test_depthf_render` on all three `SGXEMU_JIT` modes). Its own
  choices:
  - model: pass type 5 (the SGX530's depth-feedback pass type) defers its depth and
    stencil updates past the pixel task, as pass type 4 does, so a killed pixel makes
    none. Only depthf, and an atst8 that kept every pixel, were run under it.
  - The depth test of a pass type 5 draw runs after the pixel task, with the depth depthf
    gave (or the interpolated one where none ran), and a failing pixel takes the zfail
    stencil op (2026-12-28, the Vulkan driver's dEQP runs: the 17 depth_stencil_write_conditions cases pass on the
    A31). model: the written value is used as is, with no polygon offset.
  - model: the sa words are not read (only the kill's were used on the hardware); pass
    types 1, 2, 6 and 7 with a depthf write no depthf value.
  - The earlier guess for a false predicate (`SGXEMU_GUESS_DEPTHF_FALSE_PRED`, no
    depth and nothing killed) is gone: the hardware killed the pixel.
- **The SGX545's instructions on the SGX544** (2026-12-27, probes on the A31;
  usse2-isa.md "The SGX545's instructions on the SGX544", the words in Mesa's
  sgx2 usse2.txt). Modeled in the interpreter (usse2.c, usse2_float.c), with unit tests
  (`test_hunt_*` in sgxemu-test.c, the fdp2 and fscalar cases in usse2-float-test.c):
  - Eight GPU-wide locks: the other group's op 5 with l0 clear is `lock #n`, with l0 set
    `release #n`, n in l4-6 (`USSE_LOCK_*`, `K_LOCK`). A lock waits while held, and is not
    recursive: a task's second lock of the same n waits for ever. A lock stays held past
    its task's end and through the soft reset; only a release (by any task) or the
    power-up (`sgxemu_power_on()`) frees it; a free lock's release goes on. The four
    instances of a pixel quad share one lock (each passes it once; `lock_quad`,
    `lock_tasks`, the quad's `serial`). model: a wait that no running task can end is an
    error (the task stops), since the model runs tasks one at a time. This replaces the
    round-4 "SLC wait"; round 4's o5-* lines now match the tablet.
  - fdp2, class 0x01 sub-op 7 (was "fop7", failed): `a.x * b.x + a.y * b.y` into every lane
    the mask enables, with b's negate and abs and l18's b.x broadcast. Run only in the
    forms the hardware ran (pairs of registers, a as a vector, no |a|, two lanes); the
    others fail. model: summed in double and rounded once.
  - Byte and halfword ld/st (`ld.a.b`, `.w`, sizes 2 and 1): with [moe] the offset counts
    units of the size, without it the address is one unit further (as for dwords). Loads
    zero-extend; stores write only their bytes. Repeats, pre/post-increment and a
    register offset with them were not run and stop the task.
  - The two-dword load (`ld.a.q`, size 3; hardware A31 2026-12-27, usse2-isa.md "A load of
    two dwords"): d and d + 1 from base + n bytes with [moe], base + 8 + n without. The
    store of that size, repeats, increments, a register offset and the MOE's offsets were
    not run and stop the task. The compiler loads a pair a word this way, so without it
    every Vulkan uniform read from memory stopped in the model.
  - ima8 (class 0x13, per byte src0 + src1 * src2; a byte past 255 was not run and
    stops), adif (class 0x16, per byte |src1 - src2|) and adifsum (class 0x16 with h6
    set: the four differences summed, plus src0's low half), rlp (class 0x0e: src1 << 1
    with pN in bit 0, repeats step the registers; a set predicate was not run).
  - The MOE's operand offsets (`K_SMOA`, `K_SMBO`, `K_IMO`, `moe_off`): smoa and smbo set
    them, imo adds (cumulative; imo #0 undoes nothing). A [moe] store's data register
    moves by the src2 offset, a [moe] load's destination by the dst offset, and a limm's r
    destination by the dst offset. smr showed no effect and is a no-op (model: marked as
    such). model: every other instruction, a non-[moe] ld/st, repeats and the other
    operands' offsets stop the task while an offset is set (not run on the hardware).
  - fscalar (class 0x06): h21 writes an F16 result into both halves of the first
    destination register (the second kept); h18 ends the program; h20 stops the task.
    GUESS, opt-in: whether an h18 word writes its own result was not seen (nothing after
    it ran). By default it writes nothing; `SGXEMU_GUESS_FSCALAR_END_WRITES=1` writes
    first. h17, h19, h22, l13 and l27 change things not decoded and fail.
  - fdual (class 0x04 with h22 clear, 2026-12-27, usse2-isa.md "Class 0x04: fdual"; the
    A31, the S4 and the Fire gave the same results): a primary op on lanes of i(ai) and
    i(bi) (orders asw, bsw) into r, pop 3 a pair, the others one register; a secondary
    rcp, rsq or mov of rS into the smask lanes of i(sd); route, both negates, i2.x as
    mad's third operand; every source read before either writes, and smask 0 writes
    nothing at all. Lane codes never run, l14-15, l20, h9, h10, h16-21, h25 and a
    destination bank other than r fail. GUESS, opt-in (`SGXEMU_GUESS_FDUAL=1`): secondary
    ops 0-4 (only beside pop 3, whose operand change was seen), S's bank l30-31 as o, pa
    or sa, B's order code 6, pop 0 writing 0, and sneg beside rsq, ops 0-4 or a route;
    `SGXEMU_GUESS_FDUAL_H24=1` skips an h24 word (else it fails);
    `SGXEMU_GUESS_FDUAL_H22=1` makes the h22-set form write 0 to both destinations (else
    it fails). model: computed in double, rounded once; rsq rounds to nearest, where the
    hardware gave 1/sqrt(101) one ulp lower. The code cache runs it from its kept decode,
    and the native code calls that handler, as for every float word.
  - the four-lane F16 ops (class 0x02, 2026-12-28, usse2-isa.md "Class 0x02 on
    hardware", the A31's pixel tasks): the op l12-14 over the four F16 halves
    of a register pair, all eight values run: fmul16 A * B, fadd16 A + B,
    fsubfl16 B - floor(A), fsub16b and fsub16 B - A (the two give the same
    values), fmin16, fmax16, and fdp4_16 the dot product A.B written to every
    lane the mask enables; with B's select a lane (its x y z w, 0.0, 1.0,
    0.5), A's swizzle codes 0, 4, 5 and 12, |A|, |B|, a negate in a multiply,
    and the write mask. GUESS, opt-in (`SGXEMU_GUESS_F16=1`): B's select 6 as
    2.0, and h5 negating A in an add or beside |A|. A's other codes, h11, h17,
    h19-20, h23-26 and bank 3 on A or the destination fail. model: a result
    past the F16 range is +-65504, as class 0x00's F16 form gives, and one
    below the normals is zero; the dot sums the four products in double and
    rounds once; min and max take a NaN as class 0x01's do (the other operand,
    not run in this class); bank 1 (o) on A and the destination, not run here,
    is as in the other pair classes.
  - The pack (class 0x08 with h22 clear) with h18 set ends the program after writing its
    destination (hardware, usse2-isa.md "So h18 ends the program in class 0x10 and in the
    pack"). h18 in vmov and movi is unknown and ignored.
  - Group 5 of the special class and the word `00000000 f8080200` (op0x98) stop the task
    on the hardware: modeled as an error. The visibility group's ops other than atst8
    (1) and depthf (3) are no-ops that do not end phase 0; one with [end] stops (not
    run).
- **Several PBE emits in one end-of-tile task** (2026-12-27, probes on the A31;
  sgx544-a31.md "Several color targets on the A31"). Every emit stores o0, whatever r3
  holds; each emit's r0 gives its own format; r5 b31 is set on every emit but the last.
  Without b31 on an emit another follows, each tile gets only one of them and the GPU
  wedges; with an even number of emits a tile the render never finishes, and an empty
  emit (r4 1, r5 0) at the end pads the count to odd. The model already stored o0 at each
  emit in that emit's format; it now counts a pixel-event task's PBE emits
  (`pbe_emit_check()`, sgx544_3d.c `EOT_R5_CHAIN_FLAG`) and reports both hangs as
  errors (`sgxemu_last_error()`), naming the tile. model: it does not hang; the stores are
  made as asked and the render finishes (`test_pbe_emits_task`, `test_pbe_emit_counts`).
  o1 is not a second color of the pixel on the A31 (a pixel task that wrote o1 read back
  the previous render's color); the model still keeps o0-o3 per pixel, a known
  difference, since what the hardware's o1 is remains open.

### Settled from the tablet's own results, through our driver

- **Iteration from the first vertex** (2026-12-28, the Vulkan driver's dEQP runs on the A31). A set's value at a pixel is the
  first vertex's plus the weighted differences of the other two from it (sgx544_3d.c
  `interp`): a constant color then comes back exactly (bind_buffers_2, where the weighted
  sum was one ulp off), and an infinity at all three vertices gives NaN, which the A31
  stores as 0x7fffffff (16bit_storage.input_output_float_16_to_32.scalar0_vert; the model
  gives that NaN for every NaN the iteration makes).
- **A block without ISP words keeps the two-faced mode** (2026-12-28, the Vulkan driver's dEQP runs on the A31). The driver's
  PDS-only block for a draw with the previous one's ISP state names no ISP group; the A31
  keeps both groups (extended_dynamic_state stencil_state_extra_pipeline_face_front_*, 48 of
  48); the model changes the mode only with a block that carries the first face's ISPA.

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

- EVENT_PDS_DATA1: what it means (DATA0 places the event program's code).
- What fa440700 is, and whether a worker task needs it too.
- Whether `ba` counts from the code window or the program.
- Round 4's open ones: who, if anyone, serves the suspend word's register-write request
  (not the core); what h11 of str's predicate field does (the other group's op 5 is
  answered: a lock, 2026-12-27); what index register 0 is for, the index registers'
  power-on value, and the indexed banks other than sa (the model reads r, o and pa as
  testmask's numbering, untried); the PDS ALU's destination and S2 numbering (no result of
  it was seen at all; the model still writes them); h19 on loads; why a polling task saw a
  CPU write within 110 ms in round 4 and about 1.5 s in round 1; the restart's
  memory-counter lag.
- Round 3's open ones: what EVENT_KICKER's word is for; core 1's doorbell (its own event
  program, not modeled); the emit control's b8-12 and the odd result of control
  0x00800000 with h7; DOUTU's third word and b6-7; a DOUTD-only (h7) program as the last
  emit, which seemed to leave the next run starting nothing; the PDS ALU's S2 field and
  DS1 mapping, and where its writes inside the program's data rows go (the model still
  writes them); the PDS's stale program fetch (a changed event program runs the old one
  until a reset; the model refetches).
- Whether pa (and sa) are kept per task slot (g21).
- The Exynos 5410's GPU clock, base and IRQ; the OMAP4470's base and IRQ (omap4.dtsi has
  them, not our docs).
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
- The projective sample forms. (fop7 is fdp2, 2026-12-27.)
- A PCI ID for the emulated device: `1b36:5440` is a placeholder under QEMU's vendor ID, not
  an allocated one; for upstream QEMU it would need a real allocation or a different scheme.
