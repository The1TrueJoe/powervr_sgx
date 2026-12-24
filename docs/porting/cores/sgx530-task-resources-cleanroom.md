# SGX530: per-task USE resources in the stock driver (clean-room spec)

This page answers how the stock stack on the SGX530 declares and bounds the USE resources of
each kind of task: vertex, pixel, state, secondary-update, pixel-event and microkernel (EDM)
tasks (#380). It covers:
1. how temporaries are counted, rounded and encoded per task, and their limits;
2. primary attribute and output sizes, and how they relate to the partition counts;
3. whether any register range is avoided or reserved;
4. what the stock writes to the task-limit and partition registers, and when;
5. any rule that ties a task's register count to the number of tasks in flight;
6. what the stock does when a program needs more than fits.

The question comes from a fault on our side. On an OMAP3630 board, a microkernel whose working
registers are r24-r31 faults about five times as often as one that stays low. Declaring 32
temporaries in the launch `DOUTU` does not help.

It builds on three merged pages and does not repeat them:
- `sgx530-usse-temp-allocation-cleanroom.md`: which temporaries the stock microkernel uses
  (r0-r23 in a running frame);
- `sgx530-edm-partitions-cleanroom.md`: the `DOUTU` count packing, the EDM PDS info word, the
  partition counts and the `DM_SLOT` registers;
- `sgx530-host-tiling.md` and `docs/ISA.md`: our own hardware results on an object's pixel
  size and `PDSTASK`.

It is a clean-room spec. The facts come from TI's SGX530 user space: the GLES2 library, the
services library and the init library (DDK 1.14). One check comes from an earlier
observation-only capture. Everything is written in our own words as behavior. No vendor code,
tables, offsets or addresses are reproduced. The GLSL compiler library is not part of the set
read, so whatever the compiler itself decides (register numbering, spilling) is only seen from
the outside.

| Tag | Meaning |
|---|---|
| **decomp** | Read from the vendor user space or init library. Not yet run by us. |
| **capture** | Seen on an OMAP3630 board running the stock stack (an earlier observation-only capture, cited). |
| **public header** | The Dual MIT/GPLv2 kernel module of the PowerVR DDK (openpvrsgx, 1.14.3699939). |
| **hardware, open driver** | Confirmed by our own driver on the hardware (the cited repo pages). |

Each fact also says how sure it is: **high** (read directly, in places that agree),
**medium** (read once, or inferred from a strong pattern), or **low** (inferred only).

## Summary

1. **A pixel task's registers are sized in the object's PDS control word, not in the
   `DOUTU`.** The stock writes the program's primary attributes plus temporaries, unrounded,
   into bits 0-6 of each object's middle PDS word, the "pixel size". It works out `PDSTASK`
   (bits 25-29) from that size and the size of the unified store. The same temporary count
   also goes into the `DOUTU`. Our own hardware tests already found that the pixel size, not
   the `DOUTU`, is what grants a pixel task its registers (section 3).
2. **The stock gives one object's pixel tasks at most a quarter of the store.** It first takes
   10 blocks of 32 registers and the secondary attributes off the store. It then caps
   `PDSTASK` so that `PDSTASK` groups of 4 instances, each instance holding the program's
   attributes and temporaries rounded up to 4, fit in a quarter of what is left. `PDSTASK` is
   never above 16 (section 3).
3. **Vertex tasks are sized the same way, in the VDM state.** Attributes plus temporaries are
   rounded up to an *odd* number of fours. The instances per task are capped at 8 and at a third
   of the store, after 126 registers and the secondaries are taken off. The output buffer is
   treated as 64 registers (section 4).
4. **Temporaries are counted in single registers and never rounded** in the `DOUTU`.
   - The count is the larger of the compiler's count and what the patcher adds. It is raised to
     cover the result register when the result lands in a temporary.
   - It is multiplied by 4 in one multisampled case.
   - State-copy tasks declare 0 temporaries and microkernel tasks 32.
   - Vertex `DOUTU`s leave word 2 bit 5 clear. Pixel and secondary-update `DOUTU`s set it
     (section 2).
5. **Nothing in the GLES library or the services reserves a register range.** The compiler is
   not in the set read, so whether it avoids r24-r31 or allocates from the top is not shown.
   The registers that the patcher adds go above the compiler's own (section 6).
6. **`DMS_CTRL` task limits are set once at init (32 pixel, 32 vertex, 63 EDM). The
   partitions are set per kick.** The only hints that touch any of this are `MaxEDMTasks`,
   `RegBoundReturnZero`, `NumPixelPartitions` and `NumVertexPartitions`. None controls
   temporaries (section 7).
7. **On overflow the stock never splits a draw or refuses a program.**
   - Too many iterated components (over 64) or iteration commands (over 32) prints a debug
     message and carries on.
   - Big programs get a smaller `PDSTASK`, down to 1.
   - The compiler can spill to a "scratch area" and keep indexable temporaries in memory. The
     GLES library allocates both per program (section 8).
8. **The microkernel's own grant is open.** The pixel-event and EDM tasks have no object
   control word. Their info words carry an attribute-size field (9 for the EDM). By analogy
   with the pixel-event results already on the board, that field may be what bounds the
   microkernel's registers, and 9 would cover r0-r23 but not r24-r31. Test 1 checks this.

## 1. Where each task's resources are declared

| Task | Temporaries | Primary attributes, outputs, instances | Source |
|---|---|---|---|
| Pixel (object) | `DOUTU` count = the program's count | The object's PDS control word: pixel size (attributes + temporaries), `PDSTASK`, secondary blocks | decomp, high; capture agrees |
| Vertex | `DOUTU` count = the program's count | The VDM state for the draw: size per instance in fours, instances per task, outputs | decomp, high |
| State copy (MTE) | `DOUTU` count 0 | Output words only | decomp, high |
| Secondary update (constants upload) | `DOUTU` count = the upload program's own count | VDM state: secondary count in fours (vertex side) | decomp, high |
| Pixel event (end of tile, end of render) | `DOUTU` count of the program (1 and 5 in GLES) | `EVENT_PIXEL_PDS_INFO` attribute size | decomp, high (from the EDM/partitions page) |
| Microkernel (EDM) | `DOUTU` count 32 | `EVENT_OTHER_PDS_INFO` attribute size 9, no output buffer | decomp, high (from the EDM/partitions page) |

- No task type has a register that sets a temporary base or a per-data-master store split.
  This repeats the earlier pages. Sure: high.
- The pixel and vertex rows are the new facts on this page. Their sizing fields hold the
  primary attributes **and** the temporaries together. Sure: high.

## 2. Temporaries: count, rounding, encoding, limits

### Encoding (decomp, high)

The packing is as in the EDM/partitions page:
- low five bits of the count in word 1 bits 27-31;
- the rest of the count in word 2 from bit 0.

New on this page:
- **Pixel `DOUTU`s** set word 2 bit 5, and so do secondary-update ones.
- **Vertex `DOUTU`s** do not set word 2 bit 5. Everything else is packed the same way.
- **Pixel `DOUTU`s** also set word 1 bit 24 when a context state word is nonzero. One bit of
  the same word enters the ×4 condition below. The meaning of bit 24 is not established.
- **State-copy tasks** carry words 1 and 2 = 0: no temporaries.

### Where the count comes from (decomp)

- **The compiler** gives each program a temporary count, a primary-attribute count and a
  secondary-attribute count. The GLES library unpacks them from the compiled program. Sure:
  high that the fields are unpacked; the compiler's rules are not seen.
- **The patcher** in the GLES library finishes each fragment program for the bound texture
  formats and the output mode. It then recomputes the counts. Sure: medium.
  - **Primary attributes:** the larger of the compiler's count and the end of the patcher's
    iterated and pre-sampled attribute list. That list sits above a base the compiler gives.
  - **Temporaries:** the compiler's count. If the program's result lands in temporaries, it
    is raised to cover the result's last register.
  - If the result lands in primary attributes, the attribute count is raised to cover it
    instead.
- **Fragment variants.** The temporary count for the `DOUTU` and the pixel size is the larger
  of the patched count and one the variant's setup needs. Sure: high.
- **The ×4 case.** The count is multiplied by 4 in one case. Sure: high on the
  multiplication; medium on the condition.
  - A context-wide flag must be on. It comes from the surface configuration and is very
    probably multisampling.
  - The object's ISP state word A bits 25-27 must also select one particular value. A second
    value counts too, unless another state bit is set.
  - Read with the field names in our docs, bits 25-27 are the ISP pass type, so this looks
    like per-sample shading of some pass types. That reading is low.
- **Vertex variants.** The count is the program's, raised to at least 1 when one of the vertex
  fetch's format conversions is on. Sure: medium.

### Rounding (decomp, high)

- The temporary count is never rounded. It is a count of single registers in the `DOUTU` and
  in the pixel size.
- The register-sizing arithmetic rounds the per-instance size (attributes plus temporaries)
  up to a multiple of **4**: a multiple of 4 for pixel tasks, an odd multiple of 4 for vertex
  tasks (sections 3 and 4). That matches our hardware result that the pixel size is granted
  in fours.

### Limits (decomp)

- **The GLES library clamps no temporary count.** Sure: high.
- **The pixel size field is 7 bits.** The stock writes attributes plus temporaries there with
  no clamp, so the sum must stay at or under 127 for the stock's word to be well formed.
  Sure: high on the field mask; the 127 bound is low (no guard was found).
- **The `DOUTU` count has 10 bits in its two places** (5 + 5, below word 2's bit 5). Sure:
  medium.
- **The GLES library checks only two other limits.** Section 8 gives them.
  - **Iterated components:** at most 64. That is the primary-attribute budget of a pixel task.
  - **Iteration commands:** at most 32.

## 3. The pixel object's PDS control word

Each object in the parameter stream carries three PDS words: secondary binding, control,
primary binding. The control word is the per-object resource declaration for its pixel tasks.

### Fields the stock writes (decomp, high)

| Bits | Value the stock writes |
|---|---|
| 0-6 | **Pixel size:** the fragment program's primary attributes plus temporaries, in single registers, unrounded. |
| 7-14 | Left as set elsewhere (not decoded here). |
| 15 | Set when the program has secondary attributes. |
| 16-17 | *n* − 1, where *n* (1-4) is the number of 4-instance groups that fit in a third of the available store (below). Always 3 for small programs. |
| 18-24 | Secondary attributes, in blocks of 32 registers, rounded up. All 7 bits are cleared before the write. |
| 25-29 | **`PDSTASK`**, at most 16 (below). |
| 30-31 | Left as set elsewhere. |

**Capture check** (`docs/log/entries/2026-11-30-1230-sgx530-stock-pb-format.md`):
- The stock's clear object carries `0x20030001`: pixel size 1, bits 16-17 = 3, no
  secondaries, `PDSTASK` 16.
- Its triangles carry `0x20078001`: the same, plus bit 15 and 1 block of secondaries.

That matches the computation for a one-register program with zero or a few secondaries.
Sure: high.

### How `PDSTASK` is computed (decomp, high on the steps; low on what they mean)

Inputs:
- *P*, the pixel size;
- *s*, the secondary count;
- *U*, a store size in registers that the GLES library reads from the services' client
  information (section 7).

Steps:
1. *Q* = *P* rounded up to a multiple of 4. If *Q* is 0, `PDSTASK` = 16 and bits 16-17 = 3.
2. Available blocks: *B* = *U*/32 − 10 − ⌈*s*/32⌉. Available registers: *A* = 32·*B*.
   So 320 registers and the secondaries are taken off before anything is shared out.
3. *n* = 4 if 16 instances of *Q* fit in ⌈*B*/3⌉ blocks; otherwise the number of groups of 4
   that fit there. This value goes in bits 16-17 as *n* − 1. The code does not guard *n* = 0.
4. The library counts how many 4-instance groups fit in *B*, allowing for block
   fragmentation, and calls the result *G*.
5. If *G* groups of 4·*Q* registers would take more than *A*/4, *G* becomes
   ⌊(*A*/4) / (4·*Q*)⌋, and at least 1.
6. `PDSTASK` = the smallest of *G*, 16 and 4·*n*.

In practice *G* always exceeds the quarter. So:

> `PDSTASK` = min(16, max(1, ⌊*A* / (16·*Q*)⌋)), with *Q* = (attributes + temporaries) rounded up to 4.

Put another way, `PDSTASK` × 4 instances × *Q* registers ≤ a quarter of the store left after
320 registers and the secondaries.

**Against our hardware results** (`sgx530-host-tiling.md`, `docs/ISA.md`, **hardware, open
driver**):
- We found that the pixel size grants a pixel task's registers, in fours, and that `r<n>`
  wraps modulo the grant.
- We found that `PDSTASK` × the size (in registers, rounded to 4) must stay at or under 256.

The stock rule has the same shape: `PDSTASK` · *Q* ≤ *A*/16. Our 256 corresponds to
*A* = 4096. The stock's *U* is not established, so that match is low.

### Example values (low: they assume *A*/16 = 256)

| Attributes + temporaries | *Q* | `PDSTASK` |
|---|---|---|
| 1-16 | 4-16 | 16 |
| 20 | 20 | 12 |
| 24 | 24 | 10 |
| 32 | 32 | 8 |
| 36 | 36 | 7 |
| 40 | 40 | 6 |
| 48 | 48 | 5 |

A program using r0-r31 with 4 attributes has a pixel size of **36**, not 32. The stock counts
the attributes in.

## 4. The vertex side: VDM state per draw (decomp, high on the steps)

The GLES library sizes vertex tasks with a second routine of the same kind. Its inputs are the
vertex program's primary attributes and temporaries, its secondaries, and its output count.
1. *P* = attributes + temporaries. If ⌈*P*/4⌉ would be even, the library adds 4, so the
   per-instance size is an **odd** number of fours. *R* is that size rounded to 4.
2. Available registers: *U* − 126 − (*s* rounded up to 32).
3. Instances per task = min(8, ⌊(available / 3) / *R*⌋). It is written as the count − 1 into
   the draw's index block word.
4. *O* = the output count rounded up to 4.
   - If 12 vertices of *O* fit in 64 registers, the stock writes "12 vertices" and a 2-bit
     field of 3.
   - Otherwise it writes 64/*O* − 1, and that value capped at 3 in the 2-bit field.

   So the vertex output buffer is treated as **64 registers**. Sure: medium on the 64 as a
   hardware size.
5. The state word gets the per-instance size in fours at bit 8, *O*/4 at bit 25, and the 2-bit
   field at bits 23-24.

Why the size must be odd is not established. Spreading instances across two register banks is
a guess (low).

## 5. Primary attributes, outputs and the partition counts

- **Pixel primary attributes** are counted inside the pixel size together with the temporaries.
  Up to 64 iterated components are allowed (section 2). Sure: high.
- **No pixel output size is declared per task.**
  - The control word has no output field.
  - The pixel-event info words carry `ODS` = 0x7f.
  - The pixel output is shared out by the `DMS_CTRL` pixel-partition count: 6, or 4 for a 2×2
    multisampled target. See the EDM/partitions page.

  Sure: high that no per-task field exists; the pool reading is medium.
- **Vertex outputs** have their own per-draw sizing against a 64-register buffer (section 4).
  The `DMS_CTRL` vertex-partition count (4) is set from the TA command. How the 64 registers
  relate to the 4 partitions is not established.
- **No formula ties the partition counts to a task's temporaries.** The only multisampling link
  is twofold. Multisampled targets get 4 pixel partitions instead of 6. In one multisampled case
  the temporaries are multiplied by 4 (section 2). Sure: high.

## 6. Register ranges

- **Nothing in the GLES library, the services or the init library avoids or reserves
  temporaries by number.** No code computes a temporary base. No register count is held back
  for the microkernel inside a pixel or vertex program. Sure: high.
- **The patcher's added primary attributes go above a base the compiler sets.** The result
  register is wherever the compiler put it, and the count is stretched to cover it. Sure:
  medium.
- **The compiler's own numbering is not seen.** That covers bottom-up against top-down, and
  any avoidance of r24-r31.
- **The stock microkernel uses r0-r23 in a running frame.** See the temp-allocation page.

## 7. Task-limit and partition registers: what the stock writes, and when

| Register | When | Value | Sure |
|---|---|---|---|
| `DMS_CTRL` (0xa74) task limits | Once, at init | 32 pixel (bits 4-9), 32 vertex (bits 10-15), 63 EDM (bits 16-21; hint `MaxEDMTasks`): `0x003f8200`. Never rewritten. | high (decomp, capture) |
| `DMS_CTRL` pixel partitions (bits 22-24) | Each render and transfer kick | 6; 4 for a 2×2 multisampled render; hint `NumPixelPartitions` | high |
| `DMS_CTRL` vertex partitions (bits 25-27) | Each TA kick | 4; hint `NumVertexPartitions` | high |
| `DMS_CTRL` disable bits (0-3) | Power-down, out-of-memory, the partial render | See the EDM/partitions page | high |
| `USE_CTRL` | Once, at init | `INSTLIMIT` 31; `REGBOUND_ZERO` only with its hint | high |
| Per-object control word | Every object, from the program's counts | Section 3 | high |
| VDM state | Every draw | Section 4 | high |

- **The four hints above are the only resource controls.** The GLES library's other hints only
  size buffers. Sure: high.
- **The store size *U*.** The GLES library reads it from the client information that the
  services library fetches from the kernel. The public kernel module copies that block from
  the device data the init library supplies at start-up and does not compute it itself
  (**public header**). The number was not found in the init library. Sure: high on the path;
  the value is not established.

## 8. Overflow: split, spill or refuse?

| Case | What the stock does | Sure |
|---|---|---|
| More than 64 iterated components | Prints "exceeded maximum number of HW iterated components" and carries on with the count as is | high |
| More than 32 iteration commands | Prints a "SW limit" message and carries on | high |
| A big program | Shrinks `PDSTASK`, down to 1, and the vertex instances per task, down to 1. It never splits the draw. | high |
| A program so big that 4 instances don't fit in a third of the store | Not handled: *n* comes out 0 and the word is malformed | medium |
| Registers beyond what the compiler allocates | The compiler can use a **scratch area** in memory and keep **indexable temporaries** in memory. The GLES library allocates both per program, at sizes the compiled program states, and passes their addresses in secondary attributes. Neither is scaled by tasks in flight in the GLES library. | medium (the compiler is not read) |
| A temporary count over a limit | No check exists | high |

## Confidence table

| # | Fact | Source | Sure |
|---|---|---|---|
| 1 | The object control word's bits 0-6 = fragment attributes + temporaries, unrounded | decomp, capture | high |
| 2 | Control word bits 18-24 = secondaries in 32s; bit 15 with secondaries | decomp, capture | high |
| 3 | Control word bits 25-29 (`PDSTASK`) ≤ 16, from the quarter-of-store rule | decomp | high (steps), low (meaning) |
| 4 | Bits 16-17 = *n* − 1, the 4-instance groups that fit in a third of the store | decomp | high (steps), low (meaning) |
| 5 | The stock takes 320 registers + secondaries off the store before sharing it (pixel) | decomp | high |
| 6 | Vertex: odd number of fours per instance; ≤ 8 instances; 126 registers taken off; 64-register output buffer | decomp | high (steps), medium (64 as hardware size) |
| 7 | The temporary count is never rounded; no clamp | decomp | high |
| 8 | Vertex `DOUTU` word 2 bit 5 clear; pixel and secondary-update set it | decomp | high |
| 9 | State-copy tasks declare 0 temporaries | decomp | high |
| 10 | ×4 temporaries in a multisampled case selected by ISP word A bits 25-27 | decomp | high (×4), medium (condition) |
| 11 | No register range is reserved by the GLES library or services | decomp | high |
| 12 | `DMS_CTRL` task limits only at init; partitions per kick; four hints only | decomp, capture | high |
| 13 | Too many iterations: debug message, no refusal | decomp | high |
| 14 | Spill and indexable temporaries go to memory buffers allocated per program | decomp | medium |
| 15 | The store size comes from init-supplied device data via the kernel | decomp, public header | high (path) |
| 16 | Our 256 cap matches the stock rule at *A* = 4096 | hardware, open driver + decomp | low |
| 17 | The EDM's info-word attribute size (9) bounds the microkernel's registers | inference | low |

## Board tests, in order

Each is a single change on our side. They are listed in the order that most cheaply separates
the explanations for the r24-r31 faults.

1. **Raise `EVENT_OTHER_PDS_INFO`'s attribute size from 9 to 16**, keeping everything else
   (`DOUTU` 32, the same microkernel with working registers in r24-r31).
   - *Confirms the EDM grant comes from the info word:* the r24-r31 fault rate falls to the
     r0-r17 rate.
   - *Rules it out:* no change.
2. **Measure the microkernel's grant directly.** In a microkernel test entry, write a distinct
   value to each of r0-r31, then read them back, once at attribute size 9 and once at 16.
   - *Confirms test 1's mechanism:* at 9, registers from some point below r32 read back as
     lower ones (a wrap), and the point moves up at 16.
   - *Shows it is not the grant:* all 32 read back at both sizes.
3. **Make every object's pixel size the program's primary attributes plus temporaries**, the
   transfer's objects included, rather than temporaries alone or a fixed value.
   - *Confirms that under-declared pixel tasks are the overwriting tasks:* the fault rate falls.
     This matters most for programs that touch r24-r31: with 4 attributes the size is 36,
     not 32.
4. **Halve `PDSTASK` on every object** from the current `min(16, 256 / size)` rule.
   - *Confirms pixel tasks in flight reach the microkernel's storage:* the fault rate falls
     with the lower `PDSTASK` and rises again when it is restored. This matches the stock's
     margin: the stock keeps 320 registers and the secondaries out of the pixel share.
5. **Subtract the secondaries from the `PDSTASK` budget the stock's way.** Use
   `PDSTASK` = min(16, ⌊*A* / (16·*Q*)⌋) with *A* = 32·(*U*/32 − 10 − ⌈*s*/32⌉), taking
   *U* = 4096 + 320 as a first guess.
   - *Confirms:* the fault rate falls for objects with many secondaries and stays the same for
     objects with few.
6. **Set `DMS_CTRL` to the stock's `0x003f8200`** (32 pixel, 32 vertex, 63 EDM), with nothing
   else changed.
   - *Confirms task-count pressure is involved:* the fault rate changes. Note the stall that our
     kernel's comment records at 32 pixel tasks, and watch for it.
7. **At a fault, sample `USE0_DM_SLOT` and `USE1_DM_SLOT`** (see the EDM/partitions page).
   - *Confirms a cross-task overwrite:* slot 3 (the microkernel) on pipe 0 is resident beside
     pixel slots when the bad value lands.

Tests 1 and 2 need nothing from the stock beyond this page. Tests 3-5 also need each program's
attribute and temporary counts, which our compiler already has.

## Not established

- **The store size *U* the stock uses**, and so the exact `PDSTASK` it would pick for a big
  program. A stock capture of a draw whose fragment program has 20 or more registers would show
  it (`PDSTASK` < 16 in its control word).
- **What sets the microkernel's and the pixel events' register grant on this core**: the info
  word's attribute size, the `DOUTU` count, or something else (tests 1-2).
- **The meaning of control word bits 16-17 and 7-14**, and why the vertex size must be an odd
  number of fours.
- **The compiler's register numbering**: whether it allocates from the bottom or the top, and
  whether it avoids any range.
- **The units of `PDSTASK`** (tasks of 4 instances is the reading the arithmetic suggests).
- **How the 64-register vertex output buffer relates to the 4 vertex partitions.**
- **How the stock transfer queue sizes its transfer objects' control words.** Only the GLES
  library's routine was read.
- **How the scratch area is shared among tasks in flight**, and its size per instance.
- **What word 1 bit 24 of a pixel `DOUTU` does.**
