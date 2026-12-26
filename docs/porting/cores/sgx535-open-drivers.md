# SGX535: what two open Poulsbo drivers established

A survey of the two most complete open SGX535 projects, made on 2026-12-22 for the CE4100
bring-up. It lists what they established that the [fact sheet](sgx535.md) lacked or had
wrong. Their code was not copied: these are facts in our own words, with where each came
from.

- **An open SGX535 driver driven from the host** (MIT, kernel files GPL-2.0), called
  *the host-driven driver* below. A gma500-based driver that drives the TA and 3D from
  the host, with no microkernel. It runs on a Poulsbo at revision 1.2.1.
- **An open SGX535 driver with its own microkernel** (MIT, kernel files GPL-2.0), called
  *the microkernel driver* below. A DRM driver that replaces gma500 on Poulsbo and Oak
  Trail (both at core 0x01130000, revision 1.2.1), with its own USSE microkernel, a
  gallium driver and an X driver.

Neither has run on a CE4100. Everything here is Poulsbo evidence, and it all stays below
**Board** until our board repeats it.

## Provenance, and how these facts are tagged

Both projects publish provenance records. Each learned the hardware from three sources:
measurements on its own machines, public open source (mainline gma500, the GPL
`psb-kmp`, Mesa), and the study of closed vendor drivers (Intel's EMGD and Poulsbo
userspace, and captures of them running). Both keep vendor code out of their trees.

This page uses the fact sheet's tags plus one more:

| Tag | Meaning here |
|---|---|
| **Open HW** | Measured on SGX535 hardware by one of the two drivers, with its own code |
| **Public** | From open source they cite (`psb-kmp`, gma500), which we checked is GPL |
| **Lead** | A value one of them took from a closed driver and then ran on its hardware. Joseph's standing (2026-12-22), as for img-sgx's transcribed sequences: a Lead may guide what we read and try on the board. It is never a fact here and never goes into driver code until our own board read confirms it, and a plan that uses one says it is a Lead |

No closed binary was read for this page, and no address inside one is given.

## What changes our plan

### BRN_23410 may not need either design

Open HW. The microkernel driver runs the TA on a per-client directory list at revision 1.2.1. Its
`BANK0` sends the TA and the 3D to list 0, the job's directory, and keeps the EDM on list

15. It has no BRN_23410 workaround, and its TA works. What it shares into every client
directory are device areas: the parameter buffer, the DPM tables, the scenes, and a 2D
scratch page. The microkernel's own pages are on list 15 only.

If our board reads 1.2.1 too, the first TA test should be the SGX545's routing as it is
(TA on the client's list). The [fact sheet's](sgx535.md#errata-by-revision) two options
stay in reserve for a TA that faults or reads the wrong directory.

### The 2D core settles gate 2b

Open HW and Public. Both drivers drive the 2D core from the host, with no microkernel and no USSE. The host-driven driver's
fills and copies read back right byte for byte; the microkernel driver uses the 2D for X
acceleration. So gate 2b's translation test uses the 2D:
[sgx535-gate2.md](sgx535-gate2.md#gate-2b-the-first-translation-passed-2026-12-24) has the plan. The facts:

- **The slave port is at window offset 0x4000** (Public: `psb-kmp`'s
  `PSB_SGX_2D_SLAVE_PORT`). Commands are written to it as words, in bursts of at most 0x60.
  A read of the port posts the writes. The register window must be at least 0x8000 to
  reach it. Our `PVRSGX_REGS_MIN` (0x4000) is enough for the core but not for the 2D, so
  the CE4100's BAR 0 size (gap 1) decides whether gate 2b can use it.
- **Flow control and completion** (Open HW): `2D_SOCIF` (0x0e18) b0-7 counts free slots
  and reads 0x80 when the FIFO is empty. `2D_BLIT_STATUS` (0x0e04) has busy at b24 and a
  word count in b0-23. A finished operation raises `EVENT_STATUS` b27, which can
  coalesce.
- **Addresses** (Public, Open HW): `BIF_TWOD_REQ_BASE` (0x0c88) holds the base of a
  256 MiB window. A 2D surface address is a 28-bit byte offset from it.
- **Commands** (Public: `psb-kmp`'s header). Each block's type is the top nibble of its
  first word: clip, pattern, control, source offset, fence, blit, source surface,
  destination surface, flush. A surface word carries the format in b15-18 (ARGB8888 is
  12, XRGB8888 11, RGB565 10) and the stride in b0-14. A fill is a destination surface,
  a blit with ROP3 and color, a position and a size, then a flush. A copy adds the
  source surface and offset.
- **Surface limits** (Open HW): pitch a multiple of 128 bytes up to 16256, width and
  height 1 to 4095, base 8-byte aligned.
- **Requesters** (Open HW, both). The 2D **writes** through `BANK0`'s TA index and
  **reads** through its 2D index. A 2D write to an unmapped page reports `BIF_INT_STAT`
  b2, the TA requestor in EMGD's naming, with b14 for the write. A fill needs only the TA
  route; a copy needs both. A fill fault therefore names the TA, not the 2D.
- **Pitfalls** (Open HW, the host-driven driver). A packet that opened with a fence word faulted at
  exactly the request base, every time. That makes a ready-made deliberate fault. What
  worked: no leading fence, a trailing flush, and `2D_ALPHA` (0x0e1c) set before the job
  (0xff00 is a **Lead**; it reads 0 at boot). The microkernel driver ends each 2D job
  with a 1×1 fill of a scratch page, because the 2D can touch the previous job's last
  page through the next job's TA route.
- **TA and 2D interlock** (Public: `psb-kmp`'s `FIX_TG_16`): no TA kick while the 2D is
  busy, and no 2D while a TA is pending. This matters once our microkernel mixes the
  two.

### Clocks forced on, and the BIF before a reset

Open HW. The microkernel driver writes `CLKGATECTLOVR` 0 and `CLKGATECTL` 0x00111111, every unit
forced on, and never uses automatic gating. Gate 2 now does the same.

While every unit is held in reset (`SOFT_RESET` 0x7f), `BIF_INT_STAT`, `BIF_FAULT` and
`BIF_MEM_REQ_STAT` read 0. Read them before the reset, or with only the BIF out of reset
(0x7e). It is not a hang, but a 0 read there proves nothing.

### BRN_23944

Open HW. The microkernel driver pauses the BIF, clears a pending fault while paused, and leaves
the pause on until the reset completes, as the GPL code and our `pvrsgx_reset()` do. It
passed more than 30 recoveries on 1.2.1; its fault drain never had a fault to drain.
The host-driven driver's plain reset with no pause also worked at load. That is weak evidence the
erratum bites only with a fault pending.

## Gap answers

Numbers are the [fact sheet's gaps](sgx535.md#gaps).

| Gap | What they found | Tag |
|---|---|---|
| 5 | as above: our sequence matches; the erratum likely needs a pending fault | Open HW |
| 6 | **EDM-protect (PTE b4) is honored**: a 2D write to a protected page faulted and left the word unchanged. Only the TA route (the 2D's writes) is proven; the other requesters aren't | Open HW (microkernel driver) |
| 7 | **`USE_CODE_BASE` unit is 128 bytes**: our shift of 7 is right. Data master b25-26: vertex 0, pixel 1, EDM 3. One base covers a 512 KiB window. Fetch across a 4 KiB page works. The program counter is a 12-bit index of 8-byte instructions, so a program and its branch targets fit 32 KiB | Public (`psb-kmp`), Open HW (both) |
| 8 | 0x0a58 is `EVENT_PDS_ENABLE`. 0x0a68 takes the PDS program's byte address, 16-byte aligned. 0x0a6c takes the data size in 16-byte units. 0x0a70 takes an info word (event data master, single-threaded). `EVENT_KICKER` (0x0ac4) takes a 16-byte-aligned address. 0x0a5c to 0x0a64 is a second set, the per-render pixel-event PDS | Open HW (microkernel driver) |
| 9 | Init script part 2 on 1.2.1, in their order: `BIF_MEM_ARB_CONFIG` 0x0ca0 0xc07c; 0x013c, 0x0a7c, 0x0a80 0; `DMS_CTRL` 0x0a74 0x05188200; 0x0a78 0; 0x0aac 0x44; `PDS` 0x0abc 0x4c or 0xc; 0x0804 0xffff; 0x0a00 0x7c000; `DPM_CONTEXT_ID` 0x0630 0; 0x0a58 0. The captured `DMS_CTRL` with four vertex partitions hung the raster after some thousands of jobs, and 32 or more event tasks made the PBE fault | **Lead** (both run it) |
| 10 | `PDS_INV0` completes as 0x22 in 0x0138, `PDS_INV1` as 0x44, `PDS_INV_CSC` as 0x1, each acknowledged through 0x0140 and waited for on its own. Our 0x23 and 0x45 hold when both invalidates go before one wait | **Lead** (both run it) |
| 11 | Disagreement: the microkernel driver takes a DOUTU entry in 16-byte units inside a 32 KiB window; the host-driven driver's encoder patches a 19-bit byte offset. Stays **Board** | Open HW vs **Lead** |
| 13 | TA registers in 0x0200 to 0x027c (start 0x0200); 3D in 0x0400 to 0x04dc (start 0x0428); DPM in 0x0600 to 0x06a8 (`DPM_CONTEXT_ID` 0x0630, two contexts). `EVENT_STATUS`: TA finished b13, software event b14, pixel end b18, 3D memory free b0, 2D complete b27, DPM fault b28, ZLS out of memory b25; a cache-control write of 0x804 completes as b26. Both pulse the ISP reset (`SOFT_RESET` b5) before each render: a ZLS format change needs it (Public: `psb-kmp`) | mixed: register ranges **Lead**, the event bits Open HW |
| 14 | see Mesa below | |
| 15 | Poulsbo's SGX runs at 200 MHz (266 on some US15X parts), configured, not measured. The CE4100's is still **Board**; 200 MHz is the better first guess than our 400 | **Lead** |

## For the microkernel

The microkernel driver's microkernel is an accelerator rather than a scheduler. The host
builds every TA and 3D register program. The microkernel chains the 3D after the TA, merges
the completions, feeds the 2D, and runs host packets of register writes and waits. What
its record says that our image should respect:

- One kick (BRN_22934): everything goes through a ring in a control page. The host bumps
  the word `EVENT_KICKER` names, then writes `EVENT_KICK`, as our microkernel already does.
- `EVENT_HOST_ENABLE` and `EVENT_PDS_ENABLE` are kept disjoint. What happens when an event
  is enabled in both is unknown.
- The core has one hardware mutex; taking it twice stalls the task for good.
- A USE cache invalidate needs the other data masters idle. Its store, read-back and wait
  must sit in one 128-byte instruction-cache line.
- TA-requestor accesses can arrive after the TA-finished event.
- A register poll spinning inside a render program hung the GPU.
- Every host poll is bounded (about 150 ms).
- The DPM tables are mapped into every client directory and reloaded whenever another
  address space's TA starts. It accepts that as an isolation gap; we shouldn't without
  thinking it through.

## For Mesa

| Fact | Tag |
|---|---|
| Volume textures sample natively: the descriptor carries three log2 sizes, and a padded volume matched its reference. Our sheet's "no volume textures" came from the GPL feature list, which describes what that DDK used, not the hardware | Open HW (microkernel driver) |
| Tiles are 16×16 pixels, grouped 2×2 into macrotiles; scenes up to 2048 a side. Check against the SGX545 family's tile size before reusing its TA setup | **Lead** |
| Depth is held as F32 in the ISP. ZLS formats: 0 F32Z, 1 I24ZI8S, 3 F32ZI8S1V | Open HW |
| Twiddled render targets work from 16 pixels. PBE pack modes 0, 3, 4, 5, 7 and 8 are proven; `LINESTRIDE` is 10 bits | Open HW |
| Advertised limits: 2048 for textures and render targets, one render target, point size up to 16, 10 varyings, 16 samplers, 128 constant words; cubes capped at 512 and 3D textures at 128 | their policy, not proven hardware limits |
| Texture storage: power-of-two textures twiddled; non-power-of-two 2D textures as stride surfaces padded to 32 texels; NPOT cubes stored at the next power of two; no minimum-LOD field in the descriptor | **Lead** |
| PDS layouts differ between cores: an SGX544 PDS generator didn't match the SGX535's pixel-event program. The SGX545's layouts need checking, not reuse (we already know the SGX535 lacks `PDS_DATA_INTERLEAVE_2DWORDS`) | Open HW (the host-driven driver) |

The compiler gets ISA facts only through its own clean-room spec process. These projects
implement two dependency counters, local load/store/fence, and the DOUTU, DOUTD and
EMITPDS forms. Those are pointers for that process, not facts for this page.

## For the platform

- The Poulsbo integration doesn't carry over: the SGX sits inside the display function
  there, at BAR 0 + 0x40000, with its interrupt routed through the display's.
- The Atom side might. On the Atom Z5xx the local APIC timer stops in C2 and deeper, and a
  missed HPET broadcast stalled a machine for minutes. The microkernel driver holds a
  10 µs CPU-latency limit while jobs run (our `cpu_latency_us` does the same on
  Cedarview). CPU reads of write-combined memory ran at 23 to 99 MB/s. Snooped PTEs were
  coherent for the 2D core and PDS DMA. All three are **Board** on the CE4100.
