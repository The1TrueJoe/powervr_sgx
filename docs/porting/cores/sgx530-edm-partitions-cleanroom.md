# SGX530: microkernel temporaries and pixel output partitions (clean-room spec)

This page answers three questions about the stock stack on the SGX530 (#380):
1. How does the stock keep the microkernel's (EDM's) temporaries apart from the pixel output
   partitions?
2. What pixel-partition and output-buffer values do the stock's 3D and transfer commands
   carry, and do they differ?
3. Does the stock write any register at init that splits the unified store or the output
   buffers between the EDM and the pixel data master?

They come from a fault on our side. A transfer's pixel task writes `o0`, that overwrites a
microkernel working register, and the microkernel then loads through it: the faulting
addresses are ARGB colors. Our kernel sets the transfer's pixel-partition count
(`DMS_CTRL` bits 22-24) to 3, and 7 stalled.

It is a clean-room spec. The facts come from TI's SGX530 user space, its init library and the
microkernel inside it (DDK 1.14, the SGX530 rev 1.2.5 build). Some come from the
observation-only captures already in the log. They are written here in our own words as
behavior. No vendor code, tables or offsets are reproduced.

| Tag | Meaning |
|---|---|
| **decomp** | Read from the vendor user space, init library or microkernel. Not yet run by us. |
| **capture** | Seen on an OMAP3630 board running the stock stack (the earlier observation-only captures, cited). |
| **public header** | The Dual MIT/GPLv2 register headers and kernel module of the PowerVR DDK (openpvrsgx, and the GPL kernel trees of later DDKs). |
| **hardware, open driver** | Confirmed by our own driver running on the hardware. |

## Summary

1. **The stock separates them by what each task declares. Nothing reserves storage, and
   nothing is fenced off while 3D runs.**
   - Every EDM task that runs microkernel code is started by a PDS `DOUTU` that declares
     **32 temporaries**.
   - The EDM event PDS info word asks for **no output buffer**.
   - The microkernel never names an output register.
   - It does not stop the EDM, and it does not hold the pixel data master off, around a
     render or a transfer.

   On the SGX530 the stock puts a task's temporary count in `DOUTU` **words 1 and 2**, not
   word 0. Word 0 bits 22-31 are 0 in every stock SGX530 `DOUTU` decoded. See section 1.
2. **Renders and transfers carry the same default: 6 pixel partitions.**
   - A render without multisampling carries 6. A render to a 2×2-multisampled target
     carries 4.
   - A transfer always carries 6. It has no hint and does not depend on multisampling.
   - An app hint can force the render's count. Nothing can change the transfer's.
   - The microkernel copies the command's value into `DMS_CTRL` bits 22-24 at each render
     and each transfer kick.
   - The stock never uses 3 or 7.
3. **No init-time register splits the unified store or the output buffers.**
   - Init writes `DMS_CTRL` with 0 partitions of either kind, up to 63 EDM tasks, and 32
     pixel and 32 vertex tasks.
   - The partition counts are set only per kick.
   - The init register set has nothing else that names temporaries, output buffers or a
     store split.

## 1. How the microkernel's temporaries are kept apart

### The EDM task declares 32 temporaries (decomp)

The init library builds the PDS programs that start the EDM: the init programs and the
event programs (the "EDM other events" program and the event-dispatch program with one entry
per event group).
- Every `DOUTU` in them that starts **microkernel code** has the same words 1 and 2:
  - word 1 = `0x04000000`;
  - word 2 = `0x00000001`.
- One init program starts a USSE task at an **empty** code location (an ending no-op) after
  its DMA. That `DOUTU` has word 2 = 0.

The stock packs a task's temporary count into these words the same way for client pixel
shaders (in the GLES user space):
- the count's **low five bits** go to word 1 bits 27-31;
- the **rest of the count** goes to word 2 from bit 0;
- client shaders also set word 2 bit 5, which the EDM tasks do not.

Read that way:
- the microkernel tasks declare **32** temporaries;
- the empty init task declares 0.

The end-of-tile task is a check on the units. It uses five registers and declares 5 (word 1
`0x28000000`, see `sgx530-3d-setup-cleanroom.md`). So the field counts registers, not groups
of four.

The microkernel code uses temporaries r0-r23, r30 and r31. Thirty-two covers all of them.

Other bits in these words, as found:
- **Word 1 bit 26 is set on every microkernel task** and on no client task decoded. Its
  meaning is not established.
- **Word 0 bit 21 is set on every stock SGX530 `DOUTU`**, microkernel and client alike. Its
  meaning is not established either.
- **Word 0 bits 22-31 are 0 on every stock SGX530 `DOUTU`.** The code offset ends at
  bit 18 in the stock's word 0 packing (offset bits 4-14 at bits 8-18, offset bits 15-18 at
  bits 4-7, the code base index at bits 0-3). The stock puts no temporary count in word 0.

**Not shown:**
- that the hardware allocates the declared count, or what it does with a task that uses
  more registers than it declared (capture);
- that a 32-temporary declaration is what keeps the microkernel's registers out of
  partition 0.

The stock's microkernel never runs with a smaller declaration, so the decomp cannot show
what goes wrong without one.

### The EDM asks for no output buffer (decomp, matches ours)

The init library writes `EVENT_OTHER_PDS_INFO` = `0x00013d01`. Decoded with the register
header:

| Field | Value |
|---|---|
| `OBUFFER_REQD` | **0** (no output buffer) |
| `DM` | 3 (event) |
| `ATTRIBUTE_SIZE` | 9 |
| `PNS` | 1 |
| `USE_PIPELINE` | 1 |
| `SD` | 1 |

`EVENT_OTHER_PDS_DATA` = 3. Our kernel writes the same two values.

The microkernel then replaces the other-events PDS program's address and data once its init
runs. The info word is not changed.

### The microkernel never touches an output register (decomp)

- No instruction in the four microkernel segments (the main one, TA, SPM and 3D) names an
  `o` register.
- Its working state is in temporaries, in secondary attributes (the init DMA loads them),
  and in primary attributes (the event status the PDS hands it).
- Each event entry sets two of its temporaries (r15 and r22) to 0 before anything else.
  Nothing else is cleared or reloaded per task.

### Nothing is held off while 3D runs (decomp)

The microkernel writes `DMS_CTRL` bits 0-3 ("disable DM") only in these cases:
- **Power-down and idle:** it sets the low three bits, waits, then clears them. It clears
  all four at start.
- **DPM free-list and out-of-memory handling:** it sets the vertex bit (bit 0) and clears
  it after.
- **The SPM partial render:** it sets the vertex bit before the start. That render is the
  one the microkernel starts when the parameter buffer runs out mid-scene.

The normal render path and the transfer path never write bits 0-3. Pixel, vertex and EDM
tasks are all allowed to run during a render or a transfer.

### Seeing who holds the USE: `USE0_DM_SLOT` and `USE1_DM_SLOT`

Two read-only status registers show which data master holds each USE task slot, one register
per USE pipe. Sampled at fault time, they show whether a microkernel task and a pixel task
are both resident on a pipe when the overwrite happens.

**Offsets**

| Register | Offset | How it is known |
|---|---|---|
| `USE0_DM_SLOT` | **0x0AA4** | **public header** (the SGX544 header gives `EUR_CR_USE0_DM_SLOT` = 0x0AA4); **decomp** (the SGX530 microkernel reads 0x0AA4 and compares it against the idle pattern below) |
| `USE1_DM_SLOT` | **0x0AA8** | **decomp** only (the SGX530 microkernel reads 0x0AA8 and compares it against the idle pattern). The public kernel module names `EUR_CR_USE1_DM_SLOT`, but no public header found gives its offset. |

- The public SGX530 header has neither register. It is a trimmed header that lists only what
  the kernel module touches.
- Around 0x0AA4, the public SGX530 and SGX544 headers agree where both list a register
  (`PDS_EXEC_BASE` 0x0AB8, `EVENT_KICKER` 0x0AC4, `EVENT_KICK` 0x0AC8, `EVENT_TIMER` 0x0ACC,
  the PDS invalidate registers 0x0AD0 on). That supports, but does not prove, the same
  offset on the SGX530.
- The stock host (public kernel module) and the microkernel only ever read them. Neither
  writes them.

**Field layout**

| Fact | How sure | How it is known |
|---|---|---|
| Each register holds **16 two-bit fields**, slot *n* at bits 2*n*+1:2*n*. | High | **decomp**: the microkernel builds its expected value as `3 << (2 * own slot)` OR'd into the all-idle pattern, and compares the whole word |
| A field of **2** (binary 10) means **no task in that slot**. A pipe with every slot idle reads **0xAAAAAAAA**. | High | **public header** (kernel module): before powering the core off, the host polls `USE0_DM_SLOT` (or `USE1_DM_SLOT` on cores without USE0) until it reads 0xAAAAAAAA and reports a USE-idle timeout otherwise. **decomp**: the SGX530 microkernel waits for the same pattern on pipe 1 |
| A field of **3** means the slot holds an **event (EDM / microkernel) task**. | Medium | **decomp**: on pipe 0 the microkernel expects 3 in its own slot, and 2 in every other, before powering down. The value matches the data-master number 3 that the USE code base registers use for the microkernel (**hardware, open driver**: our kernel sets code base 15 to DM 3 and the microkernel runs) |
| A field of **1** means a **pixel** task, and **0** a **vertex** task. | Low | Inferred only: it is the same data-master numbering as the USE code base DM field (pixel = 1 is **hardware, open driver**). No stock code reads a slot for 0 or 1 |
| The microkernel runs on **pipe 0**. | Medium | **decomp**: it allows for its own slot only in `USE0_DM_SLOT`; it expects pipe 1 fully idle |
| A **global register** gives a task its own slot number on its pipe. | Medium | **decomp**: the microkernel reads it to place its own 3 |
| The registers update live (they are not latched). | Low | **decomp**: the microkernel polls them in a loop until they change. When a slot changes relative to a task's start is not known |

Reading them at fault time:
- A slot reading 3 on pipe 0 alongside slots reading 1 is a microkernel task and pixel tasks
  resident together.
- A pipe reading 0xAAAAAAAA has nothing resident.
- The fields say which data master holds a slot, not which task or which registers it has.

## 2. Pixel-partition values in the stock commands

### Where `DMS_CTRL`'s partition counts come from (decomp, capture)

| When | What the microkernel does to `DMS_CTRL` | Value the stock carries |
|---|---|---|
| Init | written whole by the init library | 0 vertex, 0 pixel partitions (`0x003f8200`) |
| TA kick | bits 25-27 replaced from the TA command | 4 vertex partitions unless a hint sets it |
| Render kick (normal or SPM partial) | bits 22-24 replaced from the render command | 6 pixel partitions; 4 for a 2×2-multisampled target; or the hint |
| Transfer kick | bits 22-24 replaced from the transfer command | **6 pixel partitions, always** |

- The command holds the count **already in place** at bits 22-24 (or 25-27), and the
  microkernel does a masked replace. The rest of `DMS_CTRL` is left alone.
- **Render.** Two app hints are read when a render context is created: "NumPixelPartitions"
  and "NumVertexPartitions". Both default to 0, and 0 means "use the default".
  - Pixel default: if the render target's sample counts in X and Y multiply to more than 1,
    4 pixel partitions; otherwise 6. The render target accepts only 1×1 or 2×2.
  - A nonzero hint is shifted into place as given.
- **Transfer.** The transfer command builder writes the constant for 6 pixel partitions.
  There is no hint and no other source.
- **Capture** (`docs/log/entries/2026-11-30-0615-sgx530-stock-two-transfers.md`):
  - `DMS_CTRL` goes 0x003f8200 at idle, then 0x083f8200 at the first TA (4 vertex), then
    0x09bf8200 at the first 3D (6 pixel).
  - It then stays at 0x09bf8200 through two back-to-back transfers and the renders around
    them, at a 12 µs sampling rate.

  That fits the decomp: a non-multisampled client's renders and the transfers both carry 6.

So on the stock, a transfer and a non-multisampled render run with the same pixel-partition
count (6), and the count does not change between them.

### Output-buffer settings that come with them (decomp)

- **The only output-buffer field in the SGX530 register set is `OBUFFER_REQD`, on the EDM.**
  The stock leaves it at 0 (section 1). Client pixel tasks get their output buffer from the
  partition, and the PDS program does not choose it.
- **The pixel-event PDS info word** (`EVENT_PIXEL_PDS_INFO`) is built the same way for a
  render (GLES) and a transfer (the transfer queue):
  - the low 13 bits are `0xffe`:
    - `ODS` = 0x7f;
    - `USE_PIPELINE` both;
    - `PNS` 1;
    - `DM` pixel;
    - `SD` 0;
  - the attribute size, in 16-byte units, is at bits 13-21.

  That gives 0x4ffe for a 2-unit program. Renders and transfers differ only in the attribute
  size.
- **`EVENT_OTHER_PDS_INFO` is never written per kick.** It keeps the init value.

### What differs between render and transfer (decomp)

- **The pixel-partition count:** nothing differs by default (6 and 6). It differs only when
  a render's target is 2×2-multisampled (4) or a hint is set.
- **Which register words are loaded:**
  - The render kick loads its full 3D register set from the render command.
  - The transfer kick loads `ISP_RENDER`, the render box and the pixel-event PDS words from
    the transfer command.
  - The transfer also applies a list of (register, value) pairs that the command carries
    (see `sgx530-job-ordering-cleanroom.md`).
  - Neither list includes `DMS_CTRL`'s other fields, `USE_CTRL` or the EDM's PDS words.

## 3. Init-time registers (decomp)

The init library's register list, and what touches the USE, the PDS and the data masters:

| Register | Value written | Store split? |
|---|---|---|
| `DMS_CTRL` | `0x003f8200`: 63 EDM tasks (hint "MaxEDMTasks", default 63), 32 pixel tasks, 32 vertex tasks, 0 partitions, no DM disabled | no |
| `USE_CTRL` | `INSTLIMIT` = 31 (`0x0007c000`); `REGBOUND_ZERO` (bit 19) only with the "RegBoundReturnZero" hint | no |
| `USE_G0`, `USE_G1` | 0 | no |
| `DMS_AGE` | 0 | no |
| `EUR_CR_PDS` | 0x40 (DOUT timeout disable) | no |
| `CACHE_CTRL` | from the "CacheCtrl" hint, 0xffff by default (the capture reads 0x1000ffff) | no |
| `USE_CODE_BASE` 0-15 | the code heaps, with their DM field | no |
| `PDS_EXEC_BASE` | the PDS heap | no |
| `USE_MOE` (0xb30) | 0x100 | no |
| `EVENT_KICKER` | the kicker address | no |
| `EVENT_OTHER_PDS_EXEC` / `_DATA` / `_INFO` | the init program / 3 / `0x00013d01` | no (`OBUFFER_REQD` 0) |
| `EVENT_PDS_ENABLE` | the event set | no |

- **No register in the list partitions the unified store** between the EDM and the pixel or
  vertex data masters.
- **No register in the SGX530 register header names temporaries or an output-buffer range.**
  The candidates are only:
  - `DMS_CTRL`'s partition and task-count fields;
  - `OBUFFER_REQD` above;
  - `MTE_CTRL`'s single `NUM_PARTITIONS` bit, which is the vertex/MTE side.
- **The TA kick also writes `USE_ST_RANGE` and `USE_LD_REDIRECT`** from the TA command. They
  bound a vertex task's stores and loads, not the store split.

How it differs from ours, from what the coordinator gave:
- We run 32 EDM tasks where the stock allows 63.
- Our pixel-partition count is 3; the stock's is 6.

## Not established

- **What the hardware does with an EDM task that declares fewer temporaries than it uses.**
  For example, whether its registers then land in pixel partition 0. The stock never does
  this, so the decomp has no case of it.
- **The meaning of `DOUTU` word 1 bit 26 (microkernel tasks only), word 0 bit 21 (every
  task) and word 2 bit 5 (client pixel tasks only).**
- **Whether 32 is a minimum the hardware needs** or only what the stock's microkernel happens
  to use.
- **Why 7 pixel partitions stalls.** The stock never uses 7, and nothing in the decomp
  bounds the field below 8.
- **A second vertex-partition word in the TA command**, always 4. Its purpose is not
  decoded.
- **The full `DM_SLOT` encoding.** 2 = no task is backed by the public kernel module; 3 =
  event is decomp; 0 = vertex and 1 = pixel are inferred only (see the table in section 1).
- **`USE1_DM_SLOT`'s offset from a public header.** 0x0AA8 is from the microkernel only.

## Captures that would settle it

All on the stock stack, observation only:
1. The words of the EDM PDS programs in memory after init. This confirms the `DOUTU` words
   above (word 1 `0x04000000`, word 2 1).
2. `USE0_DM_SLOT` and `USE1_DM_SLOT` sampled during a transfer's pixel tasks. They show
   whether EDM and pixel tasks share a pipe at the same time.
3. `DMS_CTRL` sampled during a transfer started straight after boot, before any render. It
   shows that the transfer's own 6 is written, not one left over from a render.
