# SGX544MP2 (Allwinner A31): the bring-up plan

**Status: a proposal (2026-12-09), not yet reviewed by Joseph.** It plans the open stack on
the SGX544MP2 of the Allwinner A31, from the power-up and identification already written
([sgx544-a31.md](sgx544-a31.md), not yet run on the board) to OpenGL ES 2 under a Wayland
compositor. The test board is a Nextway F9X tablet. Vulkan is a separate, later goal; this
page only notes what would matter for it.

The order follows the SGX530 bring-up ([sgx530.md](sgx530.md),
[first-output.md](../first-output.md), [sgx530-host-tiling.md](sgx530-host-tiling.md)) and
the [porting guides](../README.md). The difference that sets the size of the job: the SGX530
shares the SGX545's instruction set, and the SGX544 doesn't. Every USSE word in the stack,
the microkernel's included, has to be written again for USSE2, and `docs/` has nothing on
USSE2 yet ([isa.md](../isa.md) §2; [UKERNEL-TOOLING.md](../../UKERNEL-TOOLING.md) §1).

Tags as in [sgx544-a31.md](sgx544-a31.md): **K** the A31 DDK's GPL/MIT kernel side
(1.10@2379759, `modules/eurasia_km` of the tree that sheet names; paths below are relative
to it), **L** mainline Linux, **D** derived, **G** a guess, **U** unknown. **R** is this
repository's own code or docs. The SGX545's header is this repository's
`kernel/src/services4/srvkm/hwdefs/sgx545defs.h` (K, written "545defs" below).

## 1. What differs from the SGX545, layer by layer

### 1.1 Features and errata

| Fact | SGX544 (A31) | SGX545 | Source |
|---|---|---|---|
| Shared | 32 address bits, multiple memory contexts, 4 USE pipes, automatic clock gating, monolithic microkernel, multi event kick, no instruction pairing, unlimited phases, EDM vertex PDS address full range | the same | K `services4/srvkm/hwdefs/sgxfeaturedefs.h:109-135`, `:137-162` |
| BIF directory lists | **8** | 16 | K `sgxfeaturedefs.h:116`, `:147` |
| PDS data interleave (2 dwords) | **no**: the 8-word layout the SGX530 uses | yes | K `sgxfeaturedefs.h:150` (545 only) |
| PDS pipes | not set (G: 1) | 2 | K `sgxfeaturedefs.h:153` |
| Volume textures, texture stride extension, host alloc from DPM, external Z, native backward blit, 512 TA render targets, secondary needs USE kick, write-back DCU, wide tiling | **none** | all | K `sgxfeaturedefs.h:137-162` |
| 2D hardware, PTLA | only with `SGX_FEATURE_MP` (set on the A31) | no | K `sgxfeaturedefs.h:124-127` |
| MP | `SGX_FEATURE_MP := 1`, `SGX_FEATURE_MP_CORE_COUNT := 2`, `SUPPORT_SLC := 1`, `SUPPORT_SGX_LOW_LATENCY_SCHEDULING := 1` | none | K `eurasiacon/build/linux2/sunxi_android/Makefile` |
| Errata for rev 115 | `BRN_31780` (µK), `BRN_36513` (µK and services), `BRN_33657` (µK, only with low-latency scheduling and MP) | | K `sgxerrata.h:381-386` |
| What those errata cost the host | a PTLA write-back buffer (31780); eight "clear clip workaround" buffers: VDM and index streams, PDS, USE, parameters, PM page table, TPC, region header (36513) | | K `services4/include/sgxinfo.h:90-92`, `:112-121` |

The two rev 115 errata with host-side buffers name the PTLA and a clear/clip path. Their
mechanism isn't in the K sources (U). Both are microkernel workarounds, so ours needs them
only once it runs the PTLA or hits the clear/clip case (G).

### 1.2 Register map

From a diff of the two headers' register offsets and fields (`sgx544defs.h` against
`545defs`). Offsets are within one core's 16 KiB bank (§1.3).

**Moved:**

| Register | SGX544 | SGX545 | Driver today |
|---|---|---|---|
| `CORE_ID` | 0x0020 (`sgx544defs.h:236`) | 0x001c | `pvrsgx_regs.h:29`, 0x001c |
| `CORE_REVISION` | 0x0024 | 0x0020 | 0x0020 |
| `EVENT_KICK1` | 0x0ab0 (`:716`) | 0x0ae4 | |
| `EVENT_KICK2` | **0x0ac0** (`:721`) | 0x0ae8 | `pvrsgx_regs.h:56`: starts the µK |
| `EVENT_KICK3` | 0x0ad8 (`:754`) | 0x0aec | |
| `PDS_INV3` | 0x0adc (`:759`) | 0x0ad8 | |

**Fields changed:**

| Field | SGX544 | SGX545 | Source |
|---|---|---|---|
| `SOFT_RESET` | BIF b0, VDM b1, DPM b2, TE b3, MTE b4, ISP b5, ISP2 b6, TSP b7, PDS b8, PBE b9, TCU_L2 b10, UCACHEL2 b11, ITR b13, TEX b14, **USE b15**, IDXFIFO b16, **TA b17**, DCU_L2 b18, DCU_L0L1 b19 | BIF b0, DPM b1, TA b2, USE b3, ISP b4, TSP b5 (and more) | `sgx544defs.h:280-335`; R `pvrsgx_regs.h:31-37` |
| `CLKGATECTL` units | ISP, ISP2, TSP, TE, MTE, DPM, VDM, PDS, IDXFIFO, TA, BIF_CORE in b0-21; auto b24; SYSTEM b28 | b0-15 | `sgx544defs.h:46-83` |
| `CLKGATECTL2` units | PBE, TCU_L2, UCACHEL2, USE0, ITR0, TEX0 in b0-11; USE1, ITR1, TEX1, DCU_L2, DCU1/DCU0 L0L1 in b14-27 | b0-23 (with MADD0/1, PDS1) | `sgx544defs.h:87-121`; 545defs `:59-92` |
| `CLKGATESTATUS` | DPM still b5; TA b20, BIF_CORE b24 | DPM b5 | `sgx544defs.h:125-192` |
| `CORE_ID` | config multi b0, base b1, config b2-7, **cores b8-11**, SLC b12-15, id b16-31 | config b0-15, id b16-31 | `sgx544defs.h:236-253`; 545defs `:181-187` |
| `BIF_CTRL` | **no `INVALDC` (b3) or `FLUSH` (b2)**; bypass bits move up one (PBE b12, TSPP b13, ISP b14, USE b15), TA b10, PTLA and master bypasses b16-19 | INVALDC b3 | diff; 545defs `:803` |
| `BIF_CTRL_INVAL` | **new, 0x0c34**: PTE b2, ALL b3. The DDK invalidates the directory cache here when the register exists | | `sgx544defs.h:942-946`; K `devices/sgx/sgxreset.c:385-392` |
| `BIF_MMU_CTRL` | new, 0x0cd0: prefetch b0, address hash b1-2, write burst collate b3, DC TLB b4, burst expansion off b5 | (0x0cd0 is `BIF_TILE0_ADDR_EXT`) | `sgx544defs.h:1063-1076` |
| `BIF_DIR_LIST_BASEn` | address b12-31; lists 0-7 only | b8-31, lists 0-15 | diff |
| `BIF_BANK0` | EDM b0-3, TA b4-7, 3D b12-15, **PTLA b16-19**; no host or 2D index | EDM, TA, host b8-11, 3D, 2D b16-19 | `sgx544defs.h:1005-1015`; 545defs `:1032-1047` |
| `BIF_INT_STAT` fault requestor | b0-13 | b0-15 | diff |
| `USE_CODE_BASE(n)` | address b0-25, data master b26-27 | b0-24, b25-26 | `sgx544defs.h:1259-1262` |
| `EVENT_STATUS2` | TRIG_DL b2, TRIG_3D b3, TRIG_TA b4, TE_RGNHDR_INIT b5, MTE_STATE_FLUSHED b6, DCU_INVAL b7, ISP2_ZLS_CSW b8, MTE_CONTEXT_DRAINED b9, data breakpoints b10-11 | other positions (TRIG_TA b7 ...) | diff |
| `EVENT_STATUS` | as the SGX545 except TCU_INVALCOMPLETE b26 and OTPM_LOADED b21 | MADD inval b26, ISP2 ZLS CSW b21, visibility fail b16 | diff |
| `PDS_EXEC_BASE` (0x0ab8) | **not in the SGX544 header** | 0x0ab8 | 545defs `:746` |

Unchanged (same offset, same named fields): `CLKGATECTL` 0x0000, `CLKGATECTL2` 0x0004,
`CLKGATESTATUS` 0x0008, `CLKGATECTLOVR` 0x000c, `SOFT_RESET` 0x0080, the event
status/enable/clear pairs 0x0110-0x0134, `TIMER` 0x0144, `USE_CODE_BASE` 0x0a0c,
`EVENT_KICKER` 0x0ac4, `EVENT_KICK` 0x0ac8, `EVENT_TIMER` 0x0acc, `PDS_INV0/1`, `PDS_INV_CSC`,
`BIF_CTRL` 0x0c00, `BIF_INT_STAT`, `BIF_FAULT`, `BIF_DIR_LIST_BASE0` 0x0c84, `BIF_BANK_SET`,
`BIF_TA_REQ_BASE`, `BIF_3D_REQ_BASE`, `BIF_ZLS_REQ_BASE` (K, by the diff).

Not in either header, so **U** for the SGX544: the event PDS registers our microkernel start
uses (0x0a58, 0x0a68-0x0a70), `EDM_TASK_REG0/1`, and every TA, 3D, DPM, ISP, TSP, PBE and
PDS state register (R `pvrsgx_hw.h:18-38`). The SGX530 ran with the SGX545's event PDS
offsets (R `pvrsgx_core.c:94-128`, [sgx530.md](sgx530.md) gap 3), so they are the first guess
here (G). `PDS_EXEC_BASE` missing from the header may mean only that the host doesn't write
it on this core (G).

### 1.3 The MP2 register window and multi-core handling

| Fact | Value | Source |
|---|---|---|
| Banks | 16 KiB each: bank 1 is the master ("hydra") at 0x4000, core *i* at (i + 2) × 0x4000, so core 0 at **0x8000** and core 1 at **0xc000**. Four banks fill the A31's 64 KiB window exactly | K `services4/include/sgx_mkif_km.h:52-59`; L the DT's `reg` 0x10000 |
| Bank 0 (0x0000-0x3fff) | the DDK writes the clock gating there (`CLKGATECTL`, `CLKGATECTL2`) and reads `EVENT_STATUS` and `EVENT_HOST_ENABLE` there in its interrupt handler. The BIF setup at `sgxreset.c:100-138` is the single-core path only | K `sgxreset.c:66-80`; `sgxinit.c:1786-1787` |
| What bank 0 is | **C (partly):** the master's copy of the core layout where the master has the register; BIF and clock-gating writes also reach every core, event enables don't; `BIF_BANK0` reads follow core 0. The fact sheet's "What bank 0 is" has the table | C 2026-12-10 |
| Per-core reads | debug dumps read `CORE_ID`, `EVENT_STATUS`, the BIF and clock registers through core *i*'s bank | K `sgxinit.c:1200`, `:1246-1260` |
| Kicks | the µK is started and kicked through **core 0's** bank: `EVENT_KICK2` at 0x8ac0 | K `sgxinit.c:587-597` |
| Cores enabled | `MASTER_CORE` (0x4000) b0-1 holds the number of enabled cores minus 1 | K `sgxpower.c:384-387`; `sgxmpdefs.h:299-300` |
| Reset | through `MASTER_SOFT_RESET` (0x4080): BIF, IPF, DPM, VDM (and MCI on recovery), PTLA, SLC, and a hard reset of each core (b0-3); sleep; `MASTER_BIF_CTRL` = 0; SLC setup; release; per-core clock gating; `BIF_MMU_CTRL` in the master and each core's bank; then the BIF contexts | K `sgxreset.c:678-812`; `sgxmpdefs.h:338-360` |
| Master clock gating | read from registers srvinit names (`ui32MasterClkGateStatusReg`, `...Status2Reg`), not in K | K `sgxinit.c:291-295`; U |
| SLC | `MASTER_SLC_CTRL` 0x4d00, bypass 0x4d04, invalidate/flush 0x4d28-0x4d34 | K `sgxmpdefs.h:88-249` |
| Master units | IPF, DPM, VDM, MCI, PTLA live in the master (from the reset and bypass bit names, D). How the TA and 3D work is split across the two cores is U |

So the A31 has three things the SGX545 driver doesn't know: a master register bank, per-core
banks, and a master reset. The fact sheet's probe reads `CORE_ID` at 0x0020 (bank 0, R
`pvrsgx_of.c:126-131`); the DDK reads it at core 0's 0x8020. Both reads belong in the first
run (stage 1).

### 1.4 The MMU and BIF

- Page tables: 2 levels, 4 KiB pages, 32-bit entries, the same PTE flags (valid, write-only,
  read-only, cache-consistent, EDM-protect) and the same PDE page-size field. Without the
  36-bit MMU the PDE and directory-list addresses are not shifted (K `sgxmmu.h:59-93`). Our
  driver already writes unshifted addresses (R `pvrsgx_mmu.c:135-138`), so `pvrsgx_mmu.c`
  needs nothing (D).
- 8 directory lists: the microkernel's goes on list 7, the DDK's
  `SGX_BIF_DIR_LIST_INDEX_EDM` = lists − 1 (K `sgx_mkif_km.h:357`). R `pvrsgx_device.c:263-313`
  already takes the last list from `num_dir_lists`.
- Directory-cache invalidate: `BIF_CTRL_INVAL` (0x0c34) b3, not `BIF_CTRL` b3. R
  `pvrsgx_device.c:251-255` (`inval_dc()`) writes the SGX545's bit, and the microkernel's
  invalidates do the same (UKERNEL.md §6): both need a per-core register.
- New: `BIF_MMU_CTRL` per core and in the master. The DDK writes it only under errata the A31
  doesn't have (K `sgxreset.c:767-805`), so its reset value stands on rev 115 (D).
- `BIF_BANK0`'s 2D index is the PTLA's on this core.

### 1.5 The instruction set (USSE2)

| Fact | Source |
|---|---|
| USSE2 extends USSE with vector operations and co-issue | Imagination's SGX543 announcement ([design-reuse](https://design-reuse.com/news/19837/graphics-ip-core.html)) |
| Encoding: unknown. Nothing in `docs/` | [isa.md](../isa.md) §2 |
| No instruction pairing, unlimited phases: the same feature flags as the SGX545 | K `sgxfeaturedefs.h:112-113` |
| `USE_CODE_BASE` windows 8 MiB apart (23 bits) on 543/544/554, 512 KiB (19 bits) on the rest | K `include4/sgxapi_km.h:100-104`; R `pvrsgx_fw.h:29` (`PVRSGX_USSE_WINDOW_LOG2` 19), `pvrsgx_core.h:89` (per layout) |
| `USE_CODE_BASE` address unit | U. 26 address bits ending at b31 would make it 64 bytes (G; the SGX545's 25 bits are 128-byte units, R `pvrsgx_core.c:48`) |
| Two USE/ITR/TEX clock domains, as on the SGX545 | K `sgx544defs.h:97-112` |

Everything the stack encodes in USSE is affected:
- the microkernel (`ukernel/ukernel.py`): 1253 instruction lines, but only about 20 forms
  (`wdf`, `limm`, `ld.a.d`, `st.a.d`, `idf`, `test.*`, `ba`, `imae`, `or`, `and`, `xor`,
  `shl`, `shr`, `mov`, `setl`, counted from the source). Integer, memory, branch and
  predicate work only, so a USSE2 microkernel needs a small subset of the ISA first (D);
- the kernel's shader validator, a table generated from `sgx.xml` and indexed by
  `family.isa` (R `pvrsgx_usse.c:66-74`, `pvrsgx_core.h:54-57`);
- the offline µK emulator (`tools/ukernel/sgxsim.py`), the assembler `sgx-asm`, the
  hardware test rig (`tools/isa/hwt*`, `sgx_hwt`);
- Mesa's compiler (`mesa/src/sgx/compiler`, 8142 lines in `sgx_compile.c`) and its fixed
  programs.

**PDS:** whether the SGX544's PDS shares the SGX545's encoding is U. It lacks the 2-dword
interleave, as the SGX530 does, and the stack already has that path
(`PVRSGX_FEATURE_PDS_DATA_INTERLEAVE_2DWORDS` unset, R `pvrsgx_core.h:20-21`).

### 1.6 Tiling, ISP, TSP, PBE

Nothing in K: these registers aren't in the host headers for any core. For the SGX544 the
tile size, the TA command and state words, the region header and control-stream format,
the PBE emit, the texture state words and formats are all **U**. The SGX530 found its own
values by observing the stock stack ([sgx530.md](sgx530.md), "Observed on the stock stack")
and by deltas on its own frames. One A31-specific lead: with MP, the TA and 3D likely
distribute across the cores through the master's VDM and DPM (G, from the master's unit
names).

### 1.7 Firmware load and start

- The vendor microkernel isn't in the GPL kernel module; srvinit in user space supplies it
  and the init scripts (K `sgxinit.c:905`, `services4/include/sgxinfo.h:83-135`). Our
  microkernel replaces both, as on the SGX545 (R [SRVINIT.md](../../SRVINIT.md)).
- Start: write the host control block, then `EVENT_KICK2` in core 0's bank (K
  `sgxinit.c:587-597`). The SGX545 path (R `pvrsgx_fw.c`, [kernel.md](../kernel.md) §5)
  applies with the SGX544's `event_kick2` (0x0ac0, through core 0's bank: G whether bank 0's
  0x0ac0 kicks it too).
- The image is per core and per ISA: `powervr_sgx/sgx544_ukernel.bin` from
  `ukernel/cores/sgx544.py` and a USSE2 assembler (§3).

## 2. The staged plan

Each stage has a milestone that can be checked, and doesn't start before the previous one's
is met. Stages that need the tablet are marked **T**; the rest run on the PC. Hardware runs
follow the [microkernel guide's](../microkernel.md) safety rules: named registers only,
kernels from RAM (the F9X boots ours from SD or FEL; NAND is never written), one session on
the board at a time.

### Stage 0: decisions before code (Andrew, then Joseph)

1. **Where USSE2 knowledge may come from.** Nothing can run on the GPU before some USSE2
   words are known: the event PDS starts a USSE task for the microkernel, so even "the
   processor boots our code" needs an end-of-program and a store. The options, all black-box
   unless said otherwise, and each needing approval:
   - **(a) Captures from the stock stack.** The tablet's own Android (DDK 1.10, SGX544 rev 115
     MP2 blobs on its NAND, read only) compiling one-feature shaders under a capture tool
     ([state.md](../state.md) §1, `tools/trace`); or our kernel with a GPL DDK kernel module
     (the A31's, or openpvrsgx's A83T port) and stock user space loaded into RAM, as the
     SGX530 did ([first-output.md](../first-output.md), "Observing the stock stack"). The
     Android user space is bionic, so the second needs libhybris or an Android chroot (G).
   - **(b) An offline vendor compiler** as an oracle (Imagination once shipped offline
     compilers for its Series5XT; whether one can still be had, and its licence, are U).
   - **(c) Static analysis of the stock microkernel or compiler.** [CLEANROOM.md](../../CLEANROOM.md)
     allows it on the spec side only, with every fact confirmed by hardware before code uses
     it. It also forces the session that does it to stay on the spec side.
   - **(d) Third-party write-ups.** A "reverse-engineered datasheet" for the SGX544 exists
     ([pvrsgx-hwdoc](https://pvrsgx-hwdoc.readthedocs.io/en/latest/search.html)); its
     provenance and licence are U. The SGX530 used third-party sources only after Joseph
     cleared them.
   Recommended: (a) for the corpus, (d) as leads once cleared, (c) only if (a) can't produce
   a microkernel-sized subset.
2. **Licences.** The vendor blobs (Android's, TI's) are proprietary: they may run as oracles
   on the board, never enter a repository, a CI artifact or a doc. The TI user-space trees in
   this workspace are empty, so nothing of TI's is here yet.
3. **Roles.** Per [CLEANROOM.md](../../CLEANROOM.md): one spec-side session writes the USSE2
   ISA doc from captures; implementation-side sessions write `sgx2.xml`, the µK port and the
   compiler from that doc only.
4. **Where it lands.** A "New SGX core" issue on the project; the core stays out of the
   driver's table until its microkernel starts ([kernel.md](../kernel.md), "What a new
   core's entry needs").

### Stage 1 (T): identify, for real

The code is written (R `pvrsgx_of.c:83-144`) but has not run.
- Boot it and record: `CORE_ID`/`CORE_REVISION` in bank 0 and in core 0's bank (0x8020,
  0x8024), `MASTER_CORE_ID`/`REVISION`, `MASTER_CORE`; core 1's bank (0xc020) last, since
  reading a core held in reset might hang (G).
- **Milestone:** the same values boot after boot; `CORE_REVISION` 0x00010105; 2 cores in
  `MASTER_CORE_ID` b8-11; the fact sheet's gaps 1-2 marked **C**.
- Then gap 3 (reads with the gate set), only on a board that can be power-cycled.

### Stage 2 (T): a core family, the MP reset and the interrupt

Kernel only; no USSE code runs.
- `pvrsgx_core.c`: an SGX544 `pvrsgx_core_regs` from §1.2 (core ID 0x0020, kick2 0x0ac0,
  `pds_inv3` 0x0adc, clock-gating unit masks, `SOFT_RESET` bits, `USE_CODE_BASE` shifts,
  fault fields), 8 directory lists, `PVRSGX_FEATURE_IMPORT_DMA_SYNC` (non-coherent ARM, as the
  SGX530), the SGX545 heap layout with the window at 23 bits (G), and a new
  `PVRSGX_ISA_USSE2` the validator refuses everything for until its table exists.
- New per-family hooks: an MP reset (`MASTER_SOFT_RESET` sequence of §1.3), register access
  through a chosen bank, the `BIF_CTRL_INVAL` invalidate, and a 64 KiB map
  (`PVRSGX_REGS_MIN` is 16 KiB today, R `pvrsgx_drv.h:20`).
- The order after power-up, all confirmed by register pokes on the board (fact sheet,
  "Core clocks before the first core access" and "Reset, unit clocks and the interrupt"):
  the three master clock writes; the MP reset pulse; `CLKGATECTL`/`CLKGATECTL2` through
  bank 0 (without them nothing runs, the event timer included); then the BIF and event
  setup. Host interrupt enable, status and clear go through bank 0; per-core values
  (directory lists, `BIF_BANK0`) through each core's own bank, or through bank 0 where a
  broadcast is wanted.
- `pvrsgx_of.c`: hand the A31 to `pvrsgx_probe_common()` with its clocks, reset and power
  domain in runtime PM, behind a module parameter until stage 5 (a part that doesn't start
  its microkernel stays out of the table).
- **Milestone:** reset completes; written directory lists and `BIF_BANK0` read back in each
  core's bank; `EVENT_TIMER` set from the host (with `EVENT_HOST_ENABLE` b29 in bank 0)
  raises bank 0's `EVENT_STATUS` b29 and the interrupt reaches the handler (both already
  seen with register pokes, C 2026-12-10) (debugfs `status` IRQ count); runtime PM cycles 20 times with the IDs
  still right after each resume. KUnit `powervr_sgx_core` passes with the new entry.
- **Status 2026-12-10: met** with the driver, `sgx544_bringup=1` (C): both cores reset, bank 0
  and both cores read the directory lists and `BIF_BANK0` the reset wrote; 10 of 10 timer
  interrupts (period 0x100000) in 31.7 ms, `EVENT_STATUS` 0xa0000000 at the first, GIC
  129 counting; 20 runtime suspend/resume cycles with the IDs and the BIF right after each,
  and the GPU's clocks, reset and power domain off when suspended.

### Stage 3: the USSE2 ISA, enough for the microkernel (PC; corpus from T)

Spec side first ([isa.md](../isa.md) §2), then the implementation side. The spec side's
first pass is [usse2-isa.md](usse2-isa.md): the stock compiler run on the PC
([tools/usse2](../../../tools/usse2/README.md)), the subset below except the end flag.
- From the stage 0 corpus: the end flag, `limm` (or the closest), integer and/or/shift/add,
  a predicate test and conditional branch, memory load and store with their fences. That
  is the microkernel's subset (§1.5).
- Write it as a USSE2 section of the ISA docs, then `sgx2.xml` (isaspec, sharing the
  generators but no bitsets with `sgx.xml`, as UKERNEL-TOOLING.md §1 left room for), and
  `sgx-asm`/`sgx-disasm` built from it.
- **Milestone:** text → words → text round-trips for every corpus word of the classes the
  microkernel uses (0x09-0x0f, 0x14, 0x15, 0x1a, 0x1d, 0x1e, 0x1f: test, the bitwise
  classes, integer add and multiply, load and store, special) with no unexplained bit; a
  blind encoder (`tools/isa/blind.py`'s shape) scores every such word exact. The float and
  vector classes (0x00-0x08, 0x10-0x12, 0x18, 0x19, 0x1c) are re-encoded and belong to
  stage 9; the end flag and the forms the compiler never emits wait for stage 4.
- **Status 2026-12-10: met** for those classes: `mesa/src/sgx/isa/sgx2.xml` with `sgx2-asm` and
  `sgx2-disasm`; `tools/isa/blind2.py` round-trips all 455 distinct compiler words of those
  classes exact. Guesses the encoder carries until stage 4: end at h18 (`end_guess`, on the
  integer classes too), `ba`, test h12-15, the bitwise immediate.

### Stage 4 (T): the first USSE2 task, and an instrument

- Start an EDM task that stores one known word to a probe page, through the existing
  event-PDS path (the first-output recipe's step 3, run from the EDM instead of a pixel
  task).
- **Milestone:** the word lands (`probe_kpage`), with no BIF fault, three boots running.
- Status 2026-12-11: the store milestone is met. The driver alone (`stage4b`) stored the
  word on three boots, no fault and nothing in flight each time; h18 is the end flag (fact
  sheet, "The first task ran"). The instrument is next.
- Then the instrument: an EDM program that runs one instruction and stores its result. It
  needs no TA, 3D or PBE, so it confirms integer and float forms before any frame works
  (the SGX545's `hwt` read results through pixels; here the store is the readout).

### Stage 5 (T): the open microkernel on USSE2

- `ukernel/cores/sgx544.py` (register map, init table, bounded-wait masks) and an assembler
  backend so `ukernel.py`'s handlers emit USSE2. The handler logic stays shared; if its
  instruction text can't be shared, a per-ISA macro layer is the change (decision for
  Joseph: it touches the SGX545 golden image, which must stay byte-identical).
- Bring-up order as [microkernel.md](../microkernel.md) stages 1-3, on **one core**
  (`MASTER_CORE` = 0 if the hardware takes it, G).
- **Milestone:** `microkernel started`; `powervr_sgx_test submit-null-job` completes; a
  host kick advances the CCB read offset twice.
- The event entry is two tasks on this core: a task the event PDS starts may make only ten
  memory operations, one started by `emit` with control-word bit 24 clear has no limit
  (fact sheet, "Ten memory operations per event task"). The event task makes none (`limm`
  r0, r2, r4, `emit`, `00000000 fa440700`, `nop [end]`; without that word the emitted task
  never starts) and emits the worker, which is the SGX545's event entry
  unchanged ([UKERNEL.md](../../UKERNEL.md) §1, "The SGX544: the event task emits a
  worker"; `EVENT_EMIT` in `ukernel/cores/sgx544.py`). `INIT_SKIP_CB_ZERO` stays: the
  driver zeroes the control block before every start.
- Status 2026-12-11: the image and the driver path exist. The first run didn't start
  (init status 0, no fault): the event task lacked `fa440700`, which it now has. `sgx544_bringup=2`
  loads `powervr_sgx/sgx544_ukernel.bin` and starts it as on the other cores, with the
  SGX544's event PDS values, the event program, the emitted program and the kicks in core
  0's bank, code base 15 in bank 0 and core 0, and the GPU kept awake. The image is built
  with every USSE2 gap guessed (`UK_USSE2_GUESS=all`: `ldr`, `str`, `idf`, `setl`, `savl`
  as the SGX545 encodes them), so it tests those guesses too. Open for the run: whether
  the host doorbell (`EVENT_KICK`) works through core 0's bank (G), whether the worker's
  stores reach the EDM-protected firmware data pages (stage 4 stored to an unprotected
  page), whether the SGX545's `ldr`/`str` words reach the core registers, and whether an
  event pending while a worker runs starts a second one.
- Status 2026-12-11, second run: the microkernel started (init status 1) but took no host
  command: no task ended with `fa440700` apart from the event task, so after the first
  worker the core started no further event task, and `EVENT_KICK` starts nothing on this
  core ([sgx544-a31.md](sgx544-a31.md), "One event task per reset without fa440700"). Now
  every task end has `fa440700`, the CCB doorbell is `EVENT_KICK2` in core 0's bank
  (`host_kick2`), and `ldr`/`str` are the settled words ([usse2-isa.md](usse2-isa.md)), with
  every `ldr` going through the pair r14/r15. `savl`/`setl` are left out (k_ta's call needs
  no link save); the image still guesses `idf` (`UK_USSE2_GUESS=idf`, the SGX545's word,
  53 uses; `idf=drop` builds too).

### Stage 6 (T): first output, 3D only

[first-output.md](../first-output.md) on this core: a transfer with a background object.
- Find the 3D-side invalidate-done mask, the tile width, the DOUTU and PDS data forms
  (8-word layout), `0xa64`.
- **Milestone:** `powervr_sgx_blit -v -c` reads back every pixel right, first by stores from
  the pixel task, then through the PBE; then copies (`powervr_sgx_blit -n 10`).

What is in place for the first runs (2026-12-11), and what each run settles:

- **Driver.** The SGX544 has a command table of its own (`pvrsgx_cmd_core_sgx544`): the
  transfer, as the SGX545's, and no render or TA kick. USSE2 code goes in unchecked (no USSE2
  form table exists), on a core whose family entry says `unisolated`, and only then does
  `DEV_QUERY` offer the transfer. 0xa64 is the SGX545's 1 (**U**).
  Bring-up parameters: `probe_xfer=idx,val,...` replaces transfer command words 0-16 (the
  3D registers `k_transfer` programs: 9 is 0xa5c, 11 is 0xa64, 12 and 13 the tile range) or
  word 101 (+0x194, the partition bits ORed into 0xa74); `probe_pds_event_offset=1` hands
  0xa5c an offset from the PDS pixel heap instead of a device address.
- **Microkernel.** `k_transfer` programs the SGX545's `T3_CMD` registers (**G**: the same
  offsets) without `PDS_EXEC_BASE` (0x0ab8, not in the SGX544 header): 0xa5c takes a device
  address, as `EVENT_PDS_BASE` does here (**G**). `BIF_BANK0`'s EDM index is 7 (the last of
  8 lists, as the driver's reset sets it), not the SGX545's 15. The cache waits are bounded:
  after 65535 polls a wait goes on and leaves its number at control block +0xa0 (the
  `_waitN` label in `build/sgx544_ukernel.json`; `k_transfer`'s 3D invalidate is `_wait5`),
  a count at +0xa4 and the last value polled at +0xa8. Build variants: `UK_INV_DONE_3D=0x..`
  (the done mask: 0x5 since the first transfers), `UK_XFER_PDS_EXEC_BASE=1`, `UK_WAIT_BOUND`,
  `UK_3D_KICK_BANKS` (the 3D kick also at 0x4428/0x8428/0xc428 as `str` indexes; whether an
  index past 0xfff reaches another bank is **U**).
- **After the first transfers** ([sgx544-a31.md](sgx544-a31.md), "First transfers"): the
  background block's PDS words are full device addresses >> 4 with no rows (`sgxtex`
  `bg_pds_full`; `powervr_sgx_blit -r n` puts the rows at bit n for testing), 0xa5c a full
  device address, 0x0ab8 not needed, the 3D done mask 0x5. For the stop after TRIG_3D:
  `probe_mp_regs=1` adds the events, BIF fault, clocks, 0x0b10/0x0b1c, 0x0a74, BIF_BANK0,
  DIR_LIST_BASE1 and the transfer's 3D registers in bank 0, the master's and each core's
  bank to the hang dump and debugfs `status`, `probe_dump=` any offsets in the window;
  `powervr_sgx_blit -s addr` (0: a page of its own, read back) makes the clear task store
  0x600dc0de before its loop.
- **powervr_sgx_blit.** On core id 0x0119: 8-word PDS data (**K**), tiles 16 wide unless
  `-l 5` (**U**), DOUTU offsets in instructions (the EDM's form, a lead here). Only `-c`
  runs: the clear as stores from the pixel task (`sgxtex_usse2_clear_stores`: `st.a.d
  [moe]` over the whole block from every instance, then `wdf`, `fa440700`, `nop [end]`;
  `-N` leaves `fa440700` out). The end-of-tile task, the emit slot and the secondary program
  are `fa440700; nop [end]`, the pixel-event program one `DOUTU` and `HALT` (word 1 from
  `-V`, default 0), the clear task 4 temporaries (`-t`, `-O`, `-1`, `-W` vary its `DOUTU`).
  The PBE path is **U**: sgx2.xml has no USSE2 emit to the PBE, so the copies are refused.
- **For the stop before the pixel task** (2026-12-11), forms to test, none settled, each
  behind its own switch: `powervr_sgx_blit -b name,...` (`pctl`: block word 1 0x0801e000;
  `rows28`: the PDS words' rows at bit 28, 0 and 1, also `-r 28,0,1`; `obj`: the background
  as an object, the SGX530's form; `doutu`: DOUTU word 1 0xa and 0x2; `pri` and `sec`: the
  primary as 12 data words with its code at +0x30, the secondary as 4 with its code at
  +0x10; `rows3`: 3 pixel-event data rows; `tile32`: 32x32 tiles; `all`), `-f`, `-d`, `-m`
  for any word of the primary, the secondary and the block, and for the words the client
  doesn't send `probe_xfer` (now writable, 16 pairs, also words 43 and 44, which no
  microkernel reads yet). `tools/first-output/sgx544_xfer_candidates.sh all|each|name...`
  runs the clear with its probe store for each.
  `-b all` with `probe_xfer=11,0x4000,43,0x200,44,0xc`, `07000185` as the DOUTU instruction
  in both PDS programs, or DOUTU word 0 with low nibble 0xf: no change (C 2026-12-11).
  `UK_XFER_EXTRA=0x41c:43,0x420:44` (an SGX544 image whose `k_transfer` writes command words
  43 and 44 to 0x041c and 0x0420; no doc names a register for those words, **U**) made no
  difference either, with `-b all` or with words 43 and 44 alone (C 2026-12-11), so it is off
  by default (`UK_XFER_EXTRA` empty).
- **Init writes and fault probes** (2026-12-11), bring-up, all off by default:
  `probe_init=reg,val,...` adds register writes at every start, after the core's script, and
  now works here too (offsets up to 0xfffc). A job page fault also logs `BIF_INT_STAT`, `BIF_FAULT` whole (CID,
  SB), `BIF_BANK0`, `BIF_BANK_SET` and each directory list base, naming the idle, firmware,
  reset and job directories. `probe_list_page=1` (the idle directory, list 0's when no
  `BIF_BANK0` index sends a requestor elsewhere), `=2` (the firmware's) or `=3` maps
  `probe_list_page_pages` pages at `probe_list_page_addr`, filled with `probe_list_page_fill`,
  and logs at unload which words changed; `probe_va0` (the client VMs) now maps on the SGX544
  too (it was SGX530-only before).
- **0x0814 and when it is written** (2026-12-11): 0x0814 = 0xffff written at init (before the
  init kick) left every job unconsumed (consumed 0, no events), while the same write by hand
  after the start let the transfer run into a page fault: requestor b10, through the
  firmware's list (CID 7), at 0x32062000 (C). `probe_init_late=1` holds the init writes
  (`probe_init`) until the first job after each start, just
  before it is sent, to separate the two. The debugfs file `fwmap` lists the firmware
  directory: buffers, kernel objects and the mapped runs. On a fresh load with one transfer
  context the kernel-data objects end at 0x32021fff, so 0x32062000 is no buffer of ours.
- **The data cache** (2026-12-11; [sgx544-a31.md](sgx544-a31.md), "Cache units"): 0x0814 turns
  the DCU on, and 0x32062000 is the kernel CCB command address made from the control block's
  words read in place of the CCB control's, a stale DCU line (G). The driver turns the DCU
  on at every start (0x0800, 0x0804, 0x0818, 0x0814 at their init values) and invalidates it
  once before the init kick, unless the image declares `PVRSGX_UKFW_DCU_INVAL`. The SGX544
  image invalidates the DCU at the start of each event
  task and the DCU, the TCU and 0x0a08 before each transfer's 3D kick (`UK_DCU_INVAL=0`
  builds it without). Whether the DCU holds the microkernel's stores back from memory, so
  that the host would not see them, is **U**.

### Stage 6b (T): a render before the transfer (plan, 2026-12-12)

Why: in every stock run a 3D render kick for the same surface comes just before the transfer
(O, CM 10.2, CM11, TWRP), and the stock's transfer runs on a 3D side that has just rendered.
Ours has never rendered on this core, and every readable register the stock's render leaves
behind, replayed before our transfer, changes nothing ([sgx544-a31.md](sgx544-a31.md), S1-S2).
What's left is internal state a real 3D sets. Two ways to get a real 3D, smallest first.

**A. A host-tiled 3D: region headers, no TA (small).** The SGX530's path
([sgx530-host-tiling.md](sgx530-host-tiling.md)): the transfer command with render type 0
(0x0404 = 0), `ISP_RGN_BASE` (0x0408) at host-written region headers, 0x04bc 0x300, 0x0414
0x000f0100; each tile's control stream holds only its terminator (0xc0000000), so the
background object alone covers the tile, as a clear does. What is in place:
- the microkernel: `k_transfer` already copies words 3, 4, 1 and 5 to 0x0404, 0x0408, 0x04bc
  and 0x0414 (T3_CMD, the stock's map, O); no change;
- the driver: the SGX530 transfer extension sets those words (pvrsgx_transfer.c); the
  SGX544's command table has no extensions yet (pvrsgx_cmd_defs.c, `sgx544_transfer`);
- the blit: `-H -L` writes a region header and a stream for every tile of 64x64, with one
  object (SGX530 PDS forms).
What's missing:
- the extension in the SGX544's table (bring-up, on a core whose family entry says
  `unisolated`, as on the SGX530);
- a blit mode with empty streams (no object, so no object PDS forms for USSE2 needed), and
  the SGX544's region-header layout: 12 bytes per tile as the SGX530's, tile positions in
  which unit (the SGX544's tiles are 32 or 16 wide here, **U**);
- a run that renders the clear this way, then the copy transfer, in one context.
Size: about a day of code (driver ext table entry, blit mode, docs), one or two tablet rounds.
Facts that would settle the layout first (O): the stock render's 0x0404, 0x0408, 0x04bc and
0x0414 mid-render, and three region headers from the start of its region-header buffer.

**B. A TA render (large).** The SGX545's path: a TA kick over a parameter buffer, the DPM
allocating pages, then the 3D over the TA's region headers. In place: the SGX545's microkernel
render path (`do_ta`, `ta_finished`, `do_3d`, the DPM loads; ukernel.py), its render and TA
command defs, Mesa's frame building. Missing on the SGX544: every TA, DPM and VDM register
is the SGX545's guess (`ukernel/cores/sgx544.py`: "TA, 3D, DPM and transfers: U"); the
TA-side invalidate-done mask; the MP master's DPM and VDM (0x4xxx) set-up and how the master
splits TA work across cores; the parameter-buffer form for MP; the render and TA command defs
(both `supported = false`). Each needs stock facts (O) and tablet rounds. Size: weeks; the
SGX530's TA never finished, which is why A exists.

Order: A first. If the transfer after A's clear completes, the render-first hypothesis holds
and B can wait for Mesa; if it doesn't, A has cost a day and B wouldn't be expected to help
either, beyond what A tells about the 3D side (whether a render type 0 completes at all:
b18 on our core for the first time would be news on its own).

A, 2026-12-12: the render type 0 is held before the ISP reads anything, and the DPM range
(0x0600-0x06a4) is all 0 in ours. Next: the DPM set-up a working render has (free lists,
state table, slot; [sgx544-a31.md](sgx544-a31.md), "DPM set-up"), host-written, before the
render, through `probe_xfer_regs`; no microkernel change.

### Stage 7 (T): geometry, by the TA or by host tiling

- TA first, on one core ([microkernel.md](../microkernel.md) stages 4-6). If the TA stalls
  as the SGX530's did, take the host-tiled path ([sgx530-host-tiling.md](sgx530-host-tiling.md),
  `sgx_core.host_tiled`) to keep Mesa moving, and come back to the TA.
- **Milestone:** `powervr_sgx_frame -n 30 -k 1` all right with 0 recoveries (or the
  host-tiled frame tests, if that path is taken).
- **Status (2026-12-15):** a TA pass over 2x2 tiles works, and a TA state update is
  accepted. A VDM draw runs the vertex PDS, which fetches vertices through the index list,
  and the vertex task with the SGX535 vertex emit (`[end f12 f3_20]`) lets the pass
  finish. The TA writes nothing into the PB for it (a kernel dump of the PB, run e2): no
  triangle is binned yet. The render job is untested on
  hardware; its final shape (a scene of draw kicks and a closing kick) is below.
- **Status (2026-12-15, later):** A triangle is binned by the TA and rasterised in its exact
  shape by the 3D over four tiles (round 12; 3D request base = the PB's, background block
  copied into the 3D-params heap). See [sgx544-a31.md](sgx544-a31.md), "TA bring-up (C 2026-12-15)".

#### The SGX544 render job (design, 2026-12-15)

Why: Mesa's winsys takes a device only if it offers `JOB_TYPE_RENDER`, and a render is what
a frame is. The first render job ran one TA kick in the closing form and the 3D
against the background block's 1 MiB base. TA bring-up has since shown how the hardware
runs a scene (sgx544-a31.md, "TA bring-up", rounds 6-10), and that shape replaces it.

**What the hardware does with a scene (O, rounds 6-10).** A scene is one or more **draw
kicks**, then one **closing kick**:
- a draw kick has 0x0218 = 0 in the command (b24 added at the kick: 0x01000000); a
  closing kick runs a terminate-only stream with 0x0218 = 0x00400000 (0x01400000 at the
  kick). Only after a closing kick are the last region's marks set and the 3D finishes;
- the first kick of a scene does the DPM clear, after the tiling set: the invalidates and
  the SLC step, the slot, 0x0380 = 1, 0x0694 = 0x0698 = 2, 0x024c = 1, its two events, the
  master's handshake and 0x0750, each core's 0x0274;
- a non-closing kick is followed by a DPM **store**, and the next kick is preceded by a
  **load**;
- then the hand-over, and the 3D with its request base the PB base (0x0cac = 0x0c90);
- the 3D's request base must be the PB's base, since the region headers' stream words are
  offsets from it, and the background block must then lie within that base's reach: a
  copy in the 3D-parameters heap does (round 12, confirmed: a binned triangle rendered in
  its exact shape over four tiles);
- the tail-pointer page is written in some runs and not in others; nothing here depends on
  its contents;
- each core has its own region-header and tail arrays, and its own store areas (0x0634's
  0x80 bytes, 0x0230/0x0234's 0x100), in its bank (0x8000, 0xc000); the master's scene
  buffer (0x4804) is one.

**The uAPI.** What the client sends:
- a **render context** (`CTX_TYPE_RENDER`) and an **RT dataset** of one sample; the dataset's
  size is the target's, and its 32-pixel tiles from (0, 0) are the tile range;
- the **render command**, `drm_powervr_sgx_cmd_render`, as before: the pixel-event program,
  the background programs (checked as any render's), the background depth; depth, stencil
  and depth bias stay `-EOPNOTSUPP` on this core;
- **`DRM_POWERVR_SGX_EXT_SGX544_RENDER`** (id 8), required: `flags` (reserved, 0); the new
  **`region_headers_core_stride`** (bytes from one core's region-header array to the next
  core's, in the same buffer; 0 = one array; nonzero is `-EINVAL` until the second core's
  TA runs, stage 8), which took the struct's padding, so the size stays 40 bytes;
  `bg_block_addr`; `region_headers_addr` (core 0's array);
- **`ta_kicks`, the scene in order:** zero or more draw kicks, then the closing kick. Each
  kick's `vdm_base` is a VDM stream (aligned to 16, 4 KiB mapped). A draw kick's stream runs
  the state updates and draws and ends with its terminate frame; the closing kick's stream
  is a terminate frame alone, whose PDS data carries the region bound
  `(tiles_x - 1) << 16 | (tiles_y - 1)`. One kick is a closing kick alone (a scene with
  nothing drawn). **No kick** is a 3D-only render over host-written region headers and
  streams, exactly as before (run c1-3d). At most `max_ta_kicks` = **4** (3 draws and the
  close), which `DEV_QUERY` now reports for this core.

What the client's streams must follow is userspace's business, not the kernel's: on this
core PDS data rows are 2 dwords per bank (round 12: a MOVS's src2 row for DS1 0x32 is
0x19), which the vertex PDS programs a draw kick runs must respect.

The closing kick stays the client's. Its terminate is a PDS program and a USSE task in the
client's vertex heaps; for the kernel to build it, it would need code of its own mapped
into every VM's PDS and USSE vertex heaps. `flags` keeps room for a later "the kernel
closes" bit, if that is ever worth it.

**The background block in the PB's window.** The 3D addresses the background block from its
request base (the transfer command's `bg_object`: 24 bits of 16-byte units, 256 MiB). With
the request base at the PB base (the 3D-parameters heap, 0x10000000), the client's block in
the general heap is out of reach (0x3e000000 is 0x2e000000 above it). So with a TA kick the
kernel **copies the client's block at submit** into a kernel object of the job's in the
3D-parameters heap, mapped into the job's VM, and the 3D gets `req_base_3d` = the PB base
and `bg_object` = that copy's offset from it. The copy is the TA bring-up's
(`sgx544_ta_bg_in_pb`, `ta_bg_copy()` in `pvrsgx_ta.c`, sgx544-a31.md "Twelfth round"): made
under the VM's lock from the GEM object that maps `bg_block_addr`, the block's whole first
0x100 bytes in one mapping or `-EINVAL`. A render job with a kick always takes it; a
transfer only with the parameter. Without a TA kick the 3D keeps the client's block and
its 1 MiB base: that is the proven 3D-only render.

**The kernel sequence.** At submit, `pvrsgx_transfer.c` builds the scene's **plan**: its kicks
(each with its 0x0238 stream and its 0x0218 word, b24 plus b22 on the closing kick), and its
steps in order:

1. **begin**: the free list's load in the hardware's form (0x0614 = the PDS threshold,
   master 0x480c, 0x0664 = 1), the slot and the state page, the TA's request base (the PB
   base), the tiling set at core 0's region headers, the kernel's tail pointers and the
   first kick's stream, and the zeros (0x0a04, 0x0aa0, 0x0388, 0x0a74's field, 0x0c74 b9);
2. **first clear**: the invalidates (0x0810, 0x0808, 0x0ad0/0x0ae0, 0x0a08) and the SLC
   step, the master's 0x435c/0x4368, 0x0380, the slot, the clear (0x0694 = 0x0698 = 2,
   0x024c = 1), its two events, the master's polls and 0x4370, 0x0750, each core's 0x0274;
3. for each kick: a **load** before every kick but the first; the **kick** (0x0238 for every
   kick but the first, which begin set; 0x0218; 0x0200; the wait for TA_FINISHED); a
   **store** after every kick but the closing one;
4. **hand-over**: the 3D's free list from the TA's counters, and its event;

then the 3D's own registers (`pvrsgx_transfer_sgx544_setup()`) and the microkernel's
transfer command with render type 0 over the region headers, `req_base_3d` = the PB base.

`pvrsgx_transfer.c` also runs the plan: `pvrsgx_sgx544_ta_run()` calls one function per step,
in order, and stops at the first that fails, so no hand-over ever follows a wait that never
arrived. The step functions are the TA's register sequences, which stay in `pvrsgx_ta.c`
(a patch, `build/renderjob/`, since the TA work owns that file); KUnit checks the plan and
the runner with a recording table of steps. MASTER_CORE is one core for the pass, as before.

The step functions' register order is the proven one: `sgx544_ta_first_seq` = 255 with
`sgx544_ta_kick_set` b6 and `sgx544_ta_kick2_off`, the runs m1-o255 (the clear's events,
the store and load events and the master's answers all arrive, and the job completes). The
render job does not read those parameters: its sequence is that one, as code. They stay
for the transfer path, which the blit drives, until the blit stops needing them.
`sgx544_ta_3d_base` and `sgx544_ta_bg_in_pb` are moot for a render (its 3D base is always
the PB's, its block always copied). Two changes from the bring-up's runs: the master's
scene buffer (0x4804) is named before the master's clear, not left as the last job had it;
and the tail pointers are the kernel's own (at least 0x200 bytes, `kick_set` b1's size),
where the proven runs had them in the blit's page (`kick_set` b5).

**Per-core arrays.** The kernel owns one area of the job's, in the TA-data heap: the
master's scene buffer (0x4804, 0x100 bytes, one), and per core its DPM store area (0x0634,
0x80) and its control store/load area (0x0230/0x0234, 0x100), apart from the tail pointers
(the bring-up put them in the tail page and moved the tails out with `kick_set` b5). Region
headers come per core from the client at `region_headers_core_stride`. A stride of 0 is one
array, with the TA on core 0 alone; a stride gives every core its own array and runs the TA
on both (stage 8, round 27).

**What does not change.** Transfers with ext 6 and ext 7 run as before (`ta_pass()` and its
bring-up parameters): the blit uses them. The render job still runs as a transfer inside
the kernel (the transfer ring, its completion, reset and dump), as the driver of the time has it.

**What the tablet must test** (module with the `pvrsgx_ta.c` patch applied):
- a render job with one draw kick and a closing kick, over the 64x64 target: the clear's
  events, the store, the load, both TA_FINISHED, the hand-over, the job completing, and the
  log's register order against m1-o255's;
- the 3D on the PB base with a host-written array (no TA's stream) still draws the
  background (the kernel's copy of the block, read from the new base);
- a closing kick alone (no draw), with the first-kick clear before it;
- three kicks (two draws, the close): store and load between draws;
- the 3D-only render (no kick) unchanged.

Open: the tiling set's 0x0210 is still the 2 x 2 tiles' 0x1001, so a larger target needs
it from the tile range; and nothing is binned yet (round 11), so the PB base's effect on a
binned stream is untested.

### Stage 8 (T): the second core

**Status (C 2026-12-15, round 27): a render job with per-core region arrays runs on both
cores and completes at 256 x 256** (the triangle across all four macrotiles, 29161 pixels, 43
tiles). What the two-core path has, all in the default build:
- **uAPI:** `region_headers_core_stride` taken (a multiple of 16, at least one array, at most
  0x40000); every core's array must be mapped. 0 keeps one array and the TA on core 0.
- **TA (`pvrsgx_ta.c`):** `MASTER_CORE` left at both cores. Each core's 0x021c (its array),
  0x0220 (its own tail pointers, the tail object grown per core), 0x0230/0x0234 (its control
  area) and 0x0634 (its DPM area) go in its bank, after the bank-0 write. A bank-0 write does
  not reach core 1's 0x0634 (run p3: a TA fault at 0xb0 until it was written per core).
- **3D (`pvrsgx_transfer.c`):** 0x0408 core 0's array, master 0x4510 core 1's, master 0x451c
  the stride (unbanked 0x051c reads it back), each core's 0x050c a per-frame buffer after the
  tails, which the command's `frame_3d` word (+0xb4) gives the microkernel's render form for
  its 0x050c write.
- **Init (`pvrsgx_fw.c`):** the event program through bank 0 first, so core 1 has it; master
  0x4a58 = 0x0804300f.
- **Microkernel:** the render form's b18 handler waits for every core's ISP to go idle
  (0x8008 | 0xc008, b0); the end commit masks master 0x4a58 b0.

Open:
- Parked (round 28): the full DPM set (`RDPM` 3: 0x063c = 2 committed, 0x0658 = 1) draws
  every tile and raises b18, but no b0 ever comes, so the render doesn't complete. A commit
  at b18 (0x06a4 = 1) doesn't raise one either. The hardware's one-macrotile renders have
  0x0658 = 0, and render jobs run the move-only set, which completes (the default since
  round 28).
- The blit's per-core arrays start as copies of core 0's. What the hardware's arrays hold
  before the TA hasn't been compared.
- Mesa still sends one array.
- **Milestone:** stage 7's frames on two cores, both cores' clocks active, frame time
  measurably lower than on one. If MP stays blocked, ship MP1: it is a working GPU.

### Stage 9: Mesa (compiler on PC, results on T)

- `sgx_core.c` entry (`SGX_USSE2`), then a USSE2 backend for the compiler: instruction
  selection, register allocation and scheduling of its own ([mesa.md](../mesa.md), "The
  compiler"), sharing the NIR lowering and the gallium driver.
- Milestones in [mesa.md](../mesa.md)'s order: `sgx_frame_test` job and fence; the first
  clear in memory; one flat triangle; textures; `functional.shaders.*`; blending, depth and
  stencil; then a dEQP-GLES2 mustpass run with no recoveries and a triaged failure list.
  piglit's GLES2 subset after that.

### Stage 10 (T): display and Wayland

- Pair the render node with mainline's sun4i-drm through kmsro (patch 0004's render-only
  path) and GBM; scanout stays linear.
- **Milestones:** `kmscube`; `eglinfo` naming the SGX544; `weston-simple-egl` under Weston's
  GL renderer; then the compositor of choice (wlroots, Weston) on GLES2 with clients moved
  and resized, and no recoveries in an hour.

### Stage 11: robustness and power

[kernel.md](../kernel.md) §8-10: `powervr_sgx_hang -n 5`, runtime PM through the R_PRCM
domain, several clients, PB out-of-memory partial renders ([microkernel.md](../microkernel.md)
stage 9), the rev 115 errata once their paths are reached.

## 3. What can be tested without the tablet

| Without the tablet (PC) | Needs the tablet |
|---|---|
| Cross-building the kernel driver for ARM (Linux 7.4) and checkpatch | Every register read, the IDs, the reset |
| KUnit: `powervr_sgx_core` with the new family, the `pvrsgx_usse` validator, `pvrsgx_mmu` (all run under `kunit.py` on UML or QEMU) | Whether bank 0 broadcasts; master register behavior |
| The ISA: `sgx2.xml` round trip, `sgx-asm`/`sgx-disasm`, the blind encoder, the validator's generated table and its host fuzzer (`drm/tests/usse_fuzz`) | Every encoding's meaning (only hardware establishes it) |
| The microkernel: `ukernel/build.sh`, the SGX545 golden staying byte-identical, a USSE2 image building reproducibly | The µK booting, kicks, TA, 3D, timing |
| Mesa: cross-build for armhf (`mesa/cross`), `meson test --suite sgx`, compiler gtests with USSE2 words decoded | dEQP, piglit, kmscube, Weston |
| Decoding captures and diffing them, once taken | Taking captures from the stock stack |

The offline µK emulator (`tools/ukernel/sgxsim.py`) decodes USSE1. Extending it to USSE2
is worthwhile only once stage 3's subset is known; until then stage 4's store test on the
board is quicker.

## 4. Vulkan, later

Only what would matter, none of it planned:
- The kernel side is already Vulkan-shaped: `drm_gpuvm`, `drm_sched`, syncobj with timelines
  (AGENTS.md §3.2). A USSE2 backend shared with GL would serve a Vulkan driver too.
- The SGX544 is a GLES2 part. Whether it meets Vulkan 1.0's required limits (2D images to
  4096, 16 samplers per stage, robust buffer access) and has a compute path is U, and likely
  not (G). A Vulkan driver here would probably be non-conformant, as on other GLES2-class
  GPUs.
- GLES 3.0 (AGENTS.md M7) work on the SGX545 shows what this family's hardware can't do;
  read it before scoping Vulkan.

## 5. Open questions, in the order they block

1. Which USSE2 source stage 0 approves (blocks stage 3 onward).
2. What bank 0 is on an MP core: mostly answered (fact sheet, "What bank 0 is"); why core
   1's event timer doesn't run is open.
3. Whether `MASTER_CORE` can hold the GPU at one core (stage 5).
4. The event PDS and `EDM_TASK_REG` offsets on the SGX544 (stage 4).
5. The `USE_CODE_BASE` unit (stage 4).
6. The tile size and the TA/3D split across cores (stages 6-8).
7. Whether a per-ISA macro layer in `ukernel.py` keeps the SGX545 image byte-identical
   (stage 5; Joseph's call).
