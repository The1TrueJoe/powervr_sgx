# SGX530: which temporaries the microkernel uses, and how they are reserved (clean-room spec)

This page answers three questions about the stock stack on the SGX530 (#380):
1. Which temporary registers does the stock microkernel use? Does it avoid the high ones?
2. How does the stock declare or reserve the microkernel's temporaries against the pixel and
   vertex tasks that share the USE?
3. Does the stock write anything before pixel tasks start that bounds or moves their
   temporaries or output registers?

The question comes from a fault on our side. On an OMAP3630 board our microkernel faults
about five times as often when its working registers are r24-r31 as when they stay in
r0-r17. The fault is a transfer job hanging at an address that is a pixel color with its
alpha cut off, so something is overwriting microkernel temporaries.

It builds on `sgx530-edm-partitions-cleanroom.md`, which covers the `DOUTU` temporary count,
the EDM's output-buffer field, the partition counts and the `DM_SLOT` registers. Those facts
are summarized here, not repeated in full.

It is a clean-room spec. The facts come from TI's SGX530 user space, its init library and the
microkernel inside it (DDK 1.14, the SGX530 rev 1.2.5 build). They are written in our own
words as behavior. No vendor code, tables or offsets are reproduced.

| Tag | Meaning |
|---|---|
| **decomp** | Read from the vendor user space, init library or microkernel. Not yet run by us. |
| **public header** | The Dual MIT/GPLv2 register headers and kernel module of the PowerVR DDK. |
| **hardware, open driver** | Confirmed by our own driver running on the hardware. |
| **open source** | Read from our own driver's source, not run for this question. |

Each fact also says how sure it is: **high** (read directly, in several places that agree),
**medium** (read once, or inferred from a strong pattern), or **low** (inferred only).

## Summary

1. **In normal operation the stock microkernel's temporaries are r0-r23.**
   - It never names r24-r29.
   - r30 and r31 appear in only two routines. One is a logging routine that runs only when
     the host turns logging on. The other frees a DPM context, which happens outside the
     per-frame path.
   - It does not keep below r24 because of a lower declared count: every microkernel task
     declares 32 temporaries. Nothing shows whether r0-r23 is deliberate avoidance or just
     how the code's registers were assigned.
2. **The only place the stock declares a task's temporaries is the `DOUTU` that starts it.**
   - Microkernel tasks declare 32.
   - Client pixel and pixel-event tasks declare their own counts in the same field.
   - No register sets a temporary base, a per-pipe temporary limit or a split of the unified
     store.
   - Whether the hardware allocates temporaries from the top or the bottom of the store is
     not shown by anything in the stock.
3. **Before pixel tasks start, the stock sets only:**
   - the pixel-partition count, which is 6 for transfers;
   - the pixel-event PDS words;
   - (for a transfer) the transfer's register list.

   The task-count limits in `DMS_CTRL` are written once at init and never changed afterward:
   32 pixel, 32 vertex and 63 EDM tasks. Nothing per kick moves or bounds a pixel task's
   temporaries or output registers.

## 1. The temporaries the stock microkernel uses

### Register numbers (decomp, high)

All four microkernel segments were scanned for every temporary-register operand: the main
segment, TA, SPM and 3D.

| Temporaries | Use |
|---|---|
| r0-r10 | Heavy, in every segment. These are the general working registers. |
| r11-r13 | Light. r12 and r13 appear almost only in the 3D segment. |
| r14, r15 | Moderate. r15 is one of the two registers each event entry zeroes first. |
| r16-r22 | Heavy. Subroutine arguments and scratch: callers load r16 and up before a call. r22 is the other register zeroed at event entry. |
| r23 | Heavy. Holds the return address around every subroutine call. |
| **r24-r29** | **Never used.** |
| r30, r31 | Two routines only (below). |

That is about 11,000 temporary operands in r0-r23 and about 120 in r30 and r31. The register
numbers are sure (high). The roles of r16-r23 are read from how calls are made (medium).

### Where r30 and r31 appear (decomp)

- **A logging routine** uses both. A copy of it is in each segment. Sure: high that it uses
  them; medium on what it is for.
  - It loads a buffer pointer from the microkernel's secondary attributes into r31, and a
    ring index into r30.
  - It writes a fixed-size record of the event and of several register values into a
    memory ring, then advances the index.
  - Event entries call it only when a flag is set. The flag comes from a host command.
    Whether the stock host sets that flag by default is not established.
- **The routine that frees a DPM context** uses r31 only, as two flags that survive its
  subroutine calls. It is in the main, TA and SPM segments. Sure: high.
  - This is the routine that ends with the TPC clear (see
    `sgx5-ta-partial-render-cleanroom.md`).
  - It runs when a render context's parameter memory is released, not on every render or
    transfer. Sure: medium.

Neither routine is on the render, transfer or TA kick path. So in a running frame the stock
touches no temporary above r23. Sure: medium, because the logging flag's default is not
established.

### How much it declares (decomp, high; already in the EDM/partitions page)

- Every `DOUTU` that starts microkernel code declares **32** temporaries.
  - On the SGX530 the count's low five bits are in word 1 bits 27-31, and the rest is in
    word 2 from bit 0.
  - Microkernel tasks carry word 1 = `0x04000000` and word 2 = 1.
- The count is in single registers. The stock's end-of-render task uses only r0 and declares
  1, and its end-of-tile task declares 5. The GLES user space packs a shader's count into the
  field with no rounding.
- Word 0 bits 22-31 are 0 on every stock SGX530 `DOUTU`. The stock never puts a temporary
  count there.

So the stock declares r0-r31 and normally uses r0-r23. It never runs a microkernel task with
fewer than 32 declared. The decomp therefore cannot show what happens when a task uses
registers beyond its declaration.

## 2. How the microkernel's temporaries are declared against pixel and vertex tasks

### The `DOUTU` is the only declaration (decomp, high)

| Task | Temporaries declared | Where the count comes from |
|---|---|---|
| Microkernel (every event entry and init entry that runs code) | 32 | Fixed in the init library's PDS programs |
| Empty init task (an ending no-op) | 0 | Fixed |
| Client pixel and vertex shaders | The shader's own count | The compiled shader's descriptor (GLES) |
| Pixel-event tasks (end of tile, end of render) | Each program's own count; end of render 1, end of tile 5 in GLES | The program descriptor (GLES and the transfer queue) |
| Transfer pixel tasks | Each transfer program's own count | The transfer queue's program descriptors |

- **No PDS info word carries a temporary count.**
  - `EVENT_OTHER_PDS_INFO` (the EDM) and `EVENT_PIXEL_PDS_INFO` (pixel events) have an
    attribute-size field. The stock computes it from the PDS program's data size in 16-byte
    units, not from a USE register count.
  - They also carry `ODS`, `PNS`, `SD`, the pipeline and the data master. None of these is
    a temporary count. Sure: high.
- **The transfer queue keeps the larger of its end-of-tile and end-of-render temporary
  counts in its own context.** Where that value goes afterward was not traced. Sure: medium.

### Registers that could have reserved temporaries, and what the stock does with them

| Register | What the stock does | Reserves temporaries? |
|---|---|---|
| `DMS_CTRL` task limits | Written once at init: **32 pixel, 32 vertex, 63 EDM** tasks. The microkernel later writes only the disable-DM bits (0-3) and the two partition fields. Sure: high. | They cap how many tasks of each kind are resident, not their registers. |
| `DMS_CTRL` partition fields | Pixel partitions (bits 22-24): render and transfer kicks. Vertex partitions (bits 25-27): TA kick. Sure: high. | They size the output partitions, not temporaries. |
| `EVENT_OTHER_PDS_INFO` `OBUFFER_REQD` | 0 (no output buffer for the EDM). Sure: high. | No. |
| `EVENT_OTHER_PDS_INFO` `USE_PIPELINE` | 1. Pixel events use "both" (3). Sure: high. | No, but see below. |
| `USE_CTRL` | `INSTLIMIT` 31. `REGBOUND_ZERO` (bit 19) stays 0 unless the "RegBoundReturnZero" hint is set. Sure: high on the values. | See below. |
| `USE_G0`, `USE_G1` | 0 at init, never written again. Sure: high. | No. |
| `USE_ST_RANGE`, `USE_LD_REDIRECT` | Loaded from the TA command at each TA kick. Sure: high. | No: they bound a vertex task's memory accesses. |

The register header has **no register or field naming a temporary base, a temporary limit
per pipe or per data master, or a split of the unified store.** The stock register set
gives no way to fence the microkernel's temporaries off. The only controls are its own
`DOUTU` count, and the task and partition limits for the other data masters.

### The microkernel runs on USE pipe 0 (decomp, medium)

Two facts agree:
- The EDM's PDS info selects pipeline value 1, while the pixel-event info selects "both".
- Before powering down, the microkernel expects its own event task in a slot of
  `USE0_DM_SLOT` and expects `USE1_DM_SLOT` fully idle (see the EDM/partitions page).

So a microkernel task shares pipe 0's register store with half of the pixel tasks. Pixel
tasks are not kept off that pipe.

### `REGBOUND_ZERO`: what an out-of-bounds read returns (low)

- The register header defines `USE_CTRL` bit 19 as "register bound zero". Its two named
  values are "return one" (0, the stock default) and "return zero" (1, under the hint).
- That suggests the USE checks register numbers against a bound, and that a read past it
  returns a constant instead of storage. The stock lets the hint choose which constant.
- **What the bound is is not established.** It might be the task's declared temporary count,
  or the register file's size, or something else.
- If it is the declared count, a task that reads past its declaration gets 1 (by default),
  not another task's data.

### Top-down or bottom-up (not established)

Nothing in the stock shows the order in which the hardware places temporaries, attributes and
output partitions in a pipe's store. The stock driver never computes a register offset or a
store layout; it only declares counts and limits.

The one structural hint: the stock sizes pixel partitions by output need. It uses 6 without
multisampling and 4 for 2×2 multisampling, which needs more output per pixel. So the output
area appears to be a fixed pool that partitions divide. Where that pool sits relative to
temporaries is not shown. Sure: low.

## 3. What the stock writes before pixel tasks start

### Transfer kick (decomp, high)

In this order, from the transfer command:
1. `DMS_CTRL` bits 22-24 (pixel partitions) replaced. The stock value is always 6. Bits
   25-27 (vertex partitions) are left as the last TA kick set them: 4, unless a hint changed
   them.
2. The transfer's list of (register, value) pairs, if any.
3. The ISP registers (render, region base, render box, background object, multisample,
   Z-load/store control), the pixel back end, `EVENT_PIXEL_PDS_EXEC`, `_DATA` and `_INFO`,
   and `PDS_EXEC_BASE`.
4. If the command carries them, the USE filter registers.
5. Two PDS invalidates and a TSP parameter-cache write, then the start.

The pixel-event info word is `0xffe` in the low 13 bits plus the data size at bits 13-21:
- `ODS` 0x7f;
- both pipelines;
- `PNS` 1;
- data master pixel;
- `SD` 0.

Renders build it the same way.

### Render kick (decomp, high)

The same pattern as the transfer kick:
- pixel partitions from the render command (6, or 4 for a 2×2-multisampled target, or the
  hint);
- the 3D register set;
- the pixel-event PDS words.

### What is not written (decomp, high)

The stock writes none of the following per kick:
- the `DMS_CTRL` task limits;
- `USE_CTRL`;
- `EVENT_OTHER_PDS_INFO`;
- the EDM's `DOUTU` words;
- any USE global register.

The microkernel's own temporary declaration is the same 32 for every task, during a transfer
as at any other time.

### `ODS`: meaning not established

- Pixel events (render and transfer) carry `ODS` = 0x7f, the field's maximum.
- The EDM carries `ODS` = 0.

The field sits next to the pipeline and data-master fields in both info words. It may size an
output area for the pixel event, but nothing in the stock settles that. Sure: low.

## How it compares with ours

From the coordinator's report and our kernel source (**open source**), not run for this
question:
- **Task limits.**
  - Our kernel writes `DMS_CTRL` at init with 63 pixel, 32 vertex and 32 EDM tasks.
  - The stock writes 32 pixel, 32 vertex and 63 EDM.
  - So the pixel and EDM limits are swapped relative to the stock. The stock never runs with
    more than 32 pixel tasks.
  - The `DM_SLOT` registers have 16 slots per pipe, two pipes, which makes 32 in all.
    Whether the pixel limit is meant to match that is inferred only. Sure: low.
- **Transfer partitions.** Our transfer command sets 3 pixel and 3 vertex partitions. The
  stock sets 6 pixel and leaves the vertex count at the TA's 4.
- **The microkernel launch on the SGX530.**
  - With the EDM-init option, our launch's `DOUTU` words match the stock's exactly: base 15
    with bit 21, word 1 `0x04000000`, word 2 1, so 32 temporaries.
  - Without it (the default), the launch has word 0 bit 27 set, word 1 = 2 and word 2 = 0.
    Read with the stock's SGX530 packing, that declares **0** temporaries. The stock never
    sets word 0 bits 22-31, so its packing gives bit 27 no meaning.
- **Working registers.** Our microkernel's working registers in r24-r31 are a range the
  stock never uses in a running frame.

## Not established

- **What the hardware allocates for a `DOUTU` that declares fewer temporaries than the task
  uses**, including 0. In particular, whether a minimum allocation covers some low registers
  (our earlier logs found r17 usable in the bare-`DOUTU` launch) while higher ones fall
  outside it.
- **The order of temporaries, attributes and output partitions in a pipe's store.**
- **What `REGBOUND_ZERO` bounds-checks against.**
- **The meaning of `ODS`**, and of `DOUTU` word 1 bit 26 (set only on microkernel tasks).
- **Whether the stock host turns on the microkernel's logging routine** (the only frequent
  user of r30 and r31).
- **The per-primitive pixel PDS state words.** They were not decoded for a partition or
  output-size field.

## Checks that would settle it

On the board, from our side:
1. With the microkernel's `DOUTU` set to the stock's words (32 temporaries), see whether the
   r24-r31 fault rate drops to the r0-r17 rate.
2. Write a known pattern to r24-r31 in a microkernel task, run a transfer, and read them back
   with different declared counts. This shows which registers a declaration protects.
3. Sample `USE0_DM_SLOT` and `USE1_DM_SLOT` at the fault. This shows whether pixel tasks
   share pipe 0 with the microkernel task when the overwrite lands.
4. With a small declared count, read a temporary above it under each `REGBOUND_ZERO`
   setting. A constant 1 or 0 means that the bound is the declared count.
