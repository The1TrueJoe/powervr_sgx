# SGX530: 3D job setup, end of tile and end of render (clean-room spec)

This page describes how the stock stack runs the SGX530's 3D: what its microkernel does
between 3D jobs, what its pixel-event, end-of-tile and end-of-render tasks do, and how one
3D job covers a whole frame. It answers two questions [sgx530.md](sgx530.md) and
[sgx530-host-tiling.md](sgx530-host-tiling.md) leave open:
- why each of our 3D jobs leaves the USE holding something, which only a USE reset clears;
- why our host-tiled path splits a frame into jobs of 16 tiles.

It is a clean-room spec. The facts were read from TI's SGX530 user space and microkernel
(DDK 1.14, the SGX530 rev 1.2.5 build) and are written here in our own words as hardware
behaviour. No vendor code or tables are reproduced. Instruction words are given in our own
USSE and PDS notation ([ISA.md](../../ISA.md), [PDS.md](../../PDS.md)), as our
disassemblers print them. Register names are the ones our docs already use.

Each fact is tagged with how it is known:

| Tag | Meaning |
|---|---|
| **decomp** | Read from the vendor user space or microkernel. Not yet run by us. |
| **capture** | Seen on an OMAP3630 board running the stock stack (the earlier observation-only captures, cited). |
| **hardware, open driver** | Confirmed with our own code on the board. |

## Summary

- **The stock does reset a unit after every 3D job: the ISP, not the USE.** When the pixel
  back end's end-of-render event arrives, the microkernel clears it. It then waits until the
  ISP's clock has gated off, and pulses `SOFT_RESET` bit 5 (the ISP's reset): it writes the
  bit set, then clear. This runs after every 3D kick, renders and transfers alike (decomp,
  §1). The earlier register sampling (about every 265 µs) could not see a pulse this short,
  which is why it reported no `SOFT_RESET` writes.
- **The stock end-of-tile task differs from ours in what it asks for.** It is given five
  temporaries. Its PBE words are immediates inside the program, which is rebuilt for each
  render target, so nothing is DMA'd. Its attribute-size field is 2. Ours asks for no
  temporaries and takes the words by DMA, with an attribute-size field of 128 (decomp, §2).
- **The stock pixel-event program starts a task for each of the three events.** An
  end-of-render event without an end-of-tile gets its own small PBE emit task, and the
  ptoff event gets a one-instruction `ptoff` task. Ours starts nothing for the first and
  runs an emit task for the second (decomp, §2).
- **One stock 3D job covers the whole target.** A transfer uses render type 3 with the
  render box set to its tile rectangle and no region headers. A render uses render type 0,
  with region headers grouped by macrotile and the render box left at 0 (decomp and
  capture, §3).
- **A region header's first word carries a macrotile number (b12-15),** a "last region of
  this macrotile" flag (b28) and a "last region of the render" flag (b31) (decomp, §4).
  Our host-tiled headers put every tile in macrotile 0.

## 1. Between 3D jobs: the ISP reset (decomp)

The microkernel keeps two flags per 3D job: "3D running" and "ISP reset owed". It sets both
at every 3D kick. A render that also deallocates its parameter memory sets a third flag,
"DPM free owed". A transfer doesn't.

When the pixel-event PDS program reports the pixel back end's end of render
(`EVENT_STATUS` b18), the microkernel:
1. clears that event (`EVENT_HOST_CLEAR` b18);
2. if the ISP's clock gating is automatic (`CLKGATECTL` b4-5 = 2), spins until
   `CLKGATESTATUS` b4 (the ISP's clock) reads 0. With the ISP's clock forced on, it skips
   the wait;
3. clears "ISP reset owed";
4. if "DPM free owed" is also clear, writes `SOFT_RESET` = 0x20 (ISP), then
   `SOFT_RESET` = 0, and goes on to the job's completion.

When the DPM's 3D-free event (`EVENT_STATUS` b0) arrives, the microkernel clears it and
clears "DPM free owed". If "ISP reset owed" is already clear, it goes to the same ISP reset
and completion. So whichever of the two events comes last triggers the reset.

This is the only `SOFT_RESET` write we found in the microkernel. No path resets the USE
(b4).

**What it means for ours.** Our driver pulses the USE's reset (b4) before each transfer,
while the ISP's and 2D's clocks have gated, and that lets the next transfer run
([sgx530.md](sgx530.md), "Known workaround"). The stock pulses the ISP's reset (b5) instead,
once per 3D job, after the end of render, once the ISP's clock has gated. The stock runs
jobs back to back with that reset and no other. A test that fits this: drop the USE pulse
and pulse the ISP's reset at the same point in each job's completion.

### Other things the stock microkernel does around a 3D kick (decomp)

- **Before a 3D kick** (once per pass of its event loop), it invalidates the USE's code
  cache (`USE_CACHE`), the PDS caches (`PDS_INV1`, `PDS_INV_CSC`, then the PDS cache clear)
  and the TSP's parameter cache.
- **The pixel partitions** (`DMS_CTRL` b22-24) come from the 3D command for every kick.
  The vertex partitions (b25-27) come from the TA command for every TA kick.
- **Just before starting a render's 3D,** it sets `DMS_CTRL` b0, which stops the vertex
  data master issuing tasks. It clears b0 again after the 3D.
- For a render, it writes `ISP_RENDER` (0x404) = 0 and the render box (0x40c, 0x410) = 0
  before setting the region base (§3).

## 2. The pixel-event, end-of-tile and end-of-render tasks (decomp)

The stock GLES render and the stock transfer build the same pixel-event program (16 data
words, 24 code words, in the SGX530's 8-word data layout). It tests the event word `in1` in
this order and starts one task:

| `in1` bit | event | task started (DOUTU words 0, 1, 2) |
|---|---|---|
| b3 (8) | ptoff | the **ptoff task**, one instruction: `ptoff [end]`. Words 1 and 2: 0 |
| b1 (2) | end of tile | the **end-of-tile task**. Word 1: its temporaries in b27-31 (5 for the normal program, see below). Word 2: `0x10000000 | (in0 << 11 & 0x7f800) | (in0 << 11 & 0x7f80000) | (in1 << 25 & 0x08000000)`, so the tile's position, and b27 when this tile is also the end of render (`in1` b2) |
| b2 (4), without b1 | end of render | the **end-of-render task**. Word 1: its temporaries in b27-31. Word 2: `0x18000000` |

A second form of the program is used when the target is written "sub-twiddled". Before
the end-of-tile task, it DOUTAs `in0` (the tile's position) into the task's first primary
attribute. The sub-twiddled end-of-tile program computes the tile's addresses from it and
uses 13 temporaries.

`EVENT_PIXEL_PDS_INFO` (0xa64) is 0x4ffe for every stock render and transfer. In its
fields (b13-21 attribute size, b11-12 data master, b8-9 USE pipelines, b1-7 output data
size), that's attribute size 2, the pixel data master, both pipelines and output data
size 127. Ours is 0x100ffe: attribute size 128.

### The end-of-tile program

It is rebuilt whenever the render target changes. It has seven instructions:

```
limm r0, #<PBE word 0>
limm r1, #<PBE word 1>
limm r2, #<PBE word 2>
limm r3, #<PBE word 3>
limm r4, #<PBE word 4>
emit.t0 r0, r1, r0 [f3_20 imm=16]
emit.t0 r2, r3, r4 [end f3_20 imm=<sideband>]
```

- It uses five temporaries, and its DOUTU word 1 asks for exactly five (`0x28000000`).
- No PBE word comes from memory. The program carries them, so the pixel-event program does
  no DMA and the task needs no attributes.
- The first emit's third source is r0 (PBE word 0). The second's is r4 (PBE word 4).
- The sideband of the second emit is per target. Its b2 is set for an ordinary target (one
  target option clears it). Its b3 and higher bits come from the target's format and
  options.

### The end-of-render program

- **GLES:** the same seven-instruction program, built from the target's PBE words with
  word 0 = `(word0 & 0xff000000) | 1` and word 1 = `word1 & 0xff000000`. Its DOUTU word 1
  asks for one temporary (`0x08000000`), though the program writes five.
- **Transfer:** two instructions, `limm r0, #0` then `emit.t0 r0, #0, r0 [end f3_20 imm=4]`,
  with one temporary.

Either way, the end of render reaches the pixel back end as an emit with the end flag, from
a task whose DOUTU word 2 is `0x18000000`.

### Compared with ours

| | stock | ours (`sgxtex` and the host-tiled frame, SGX530) |
|---|---|---|
| end-of-tile temporaries (DOUTU word 1 b27-31) | 5 | 0 |
| end-of-tile PBE words | immediates in the program | DMA'd into pa0-pa4 by the pixel-event program |
| attribute-size field (0xa64) | 2 | 128 |
| end of render without end of tile (`in1` b2 alone) | a PBE emit task, word 2 `0x18000000`, the end flag | nothing |
| ptoff (`in1` b3) | `ptoff [end]` | an emit task (`phas.i`, `limm r0, #0`, `emit.t0 … [end imm=512]`) in `sgxtex`; the host-tiled frame's own ptoff task |

## 3. One 3D job for a whole target (decomp and capture)

**Transfers.** A stock transfer is one 3D job for its whole rectangle, however many tiles
it has:
- `ISP_RENDER` (0x404) = 3, `ISP_RGN_BASE` (0x408) = 0: no region headers;
- the render box: 0x40c = the first tile, 0x410 = the last tile (x << 16 | y, in tiles;
  8 bits each);
- the ISP visits every tile in the box and draws the background object (0x4bc, 0x4c4) in
  each;
- `ISP_IPFMISC` (0x414) = 0x100, which asks for empty tiles to be processed too.

The capture of 2026-11-26 shows this for a 64×64 target (0x410 = 0x00030003). The capture
of 2026-11-27 shows a 1024² upload running as one job, at about 2.6 µs a tile, with one
end of render after the last tile.

**Renders.** A stock render is also one 3D job for the whole target:
- `ISP_RENDER` = 0 and the render box = 0; `ISP_RGN_BASE` = the region headers the TA
  wrote;
- the headers are grouped by macrotile (§4). There is one 12-byte slot per tile. The
  slots of one macrotile are contiguous, and the microkernel finds a macrotile's first
  header by multiplying its number by the macrotile block's size (a multiple of 16 headers);
- a partial render (when the DPM runs out of memory) renders a range of macrotiles at a
  time: it moves `ISP_RGN_BASE` to the first header of the next macrotile and sets
  `DPM_3D_DEALLOCATE` (0x63c) to 2, or 3 for the last.

### Macrotiles (decomp)

The SGX530 has a 4 × 4 grid of macrotiles, set by three X and three Y boundaries in tiles
(`TE_MTILE1`/`TE_MTILE2`). For a normal target, the stock puts all three X boundaries at
`ceil(tiles_x / 2)` rounded up to a multiple of 4, and the same for Y. An 800 × 480 target
(50 × 30 tiles) therefore has macrotile columns at 0-27 and 28-49, and rows at 0-15 and
16-29: four macrotiles with tiles, of up to 28 × 16 = 448 tiles each. A large target ("MT
mode", above a pixel-count threshold) uses boundaries at r, 2r and 3r, with
r = `ceil(tiles / 4)` rounded.

The stock keeps a 16-entry table per target: for each macrotile, the byte offset of its last
region header, with b0 set if the macrotile has any tile. It also keeps the number of the
last macrotile that has a tile.

So a stock macrotile holds far more than 16 tiles, and 16 headers is not a limit of the
stock layout.

## 4. The region header (decomp, with the capture's values)

Twelve bytes:
- **word 0:**
  - the tile's position: x / 8 in b16 and up, y / 8 in b0-11 (the capture's values fit
    both);
  - **b12-15: the macrotile number;**
  - **b28: this is the last region of its macrotile;**
  - **b31: this is the last region of the render;**
- word 1: the tile's control stream, as an offset from the parameter base;
- word 2: 0.

The evidence for the macrotile field and b28 is the render context's "dummy region
headers". That is a list of 16 headers, one per macrotile, each with word 0 =
`0x10000000 | m << 12` (macrotile m, last region of its macrotile), the 16th with b31 as
well, and words 1-2 = 0. After a render, the microkernel points `ISP_RGN_BASE` at this list
for its deallocation pass (`DPM_3D_DEALLOCATE` = 3), which frees every macrotile's pages.
The capture of 2026-11-20 saw this same list as "the 3D's region array"
(`0x10000000 | n × 0x1000`, b31 on the last) after the render. It is not a per-tile array.

In the 64 × 64 capture all 16 tiles are in macrotile 0, so only the last header had b28,
with b31 (0x90060006).

### The 17th header (open question)

Our host-tiled frame writes the stock's per-tile header but puts every tile in macrotile 0.
It sets b28 and b31 on the last header of each 16-tile part, and runs each part as its own
transfer, with the render box at the whole frame. A 17th header in one job stalls the 3D.
Decomp gives no fixed 16-region limit. These are the differences from a stock render that
are left to test:
- **Macrotile numbers and b28.** The stock never gives one macrotile more regions than its
  boundaries allow, and ends each macrotile with b28. A frame laid out by the stock's
  boundaries, with b12-15 and b28 set to match and the macrotile registers programmed,
  would test this.
- **The render box.** The stock leaves 0x40c/0x410 at 0 in render type 0. Ours sets the
  last tile there.
- **Per-tile leaks.** §2's differences (no end-of-tile temporaries, an attribute size of
  128, a DMA in each pixel event) and §1's missing ISP reset could leave per-tile state
  that a 16-entry resource runs out of. If the leak is the cause, the stall and the
  held USE would go away together.

**Since then (hardware, open driver, 2026-12-22):** with the macrotile layout above, one
transfer takes a whole 800×480 frame (1500 headers), and parts of 32, 64 and 256 headers in
macrotile 0 render too. A part of 17 draws nothing, without a stall: its second part starts
204 bytes on, which isn't 64-byte aligned, the most likely cause of the "17th header" limit.

## 5. Where the frame time goes (decomp and capture)

The stock spends one 3D job per frame. The tile walk is the hardware's (about 2.6 µs a tile
for a background-only transfer, capture). Its per-tile software cost is one pixel-event
PDS program with no DMA and a seven-instruction end-of-tile task. At 800 × 480 (1500 tiles)
and that rate, a background-only frame takes about 4 ms. Our host-tiled path pays a job
kick, an interrupt and a USE reset for every 16 tiles, 94 times a frame. Fixing §1 and §4
together would remove both the per-part resets and the round trips.

## Captures that would confirm this

Observation only, on the stock stack, in one boot:
1. **An 800 × 480 render's region headers** at the 3D's start (`ISP_RGN_BASE`), with
   `TE_MTILE1`/`TE_MTILE2` and 0x40c/0x410: the macrotile field, b28 at each macrotile's
   last header, and the order of the headers.
2. **The pixel-event program's data words** (`EVENT_PIXEL_PDS_EXEC` / `DATA`) during a render
   and during a transfer: the DOUTU words for the three tasks (temporaries, `0x10000000`,
   `0x18000000`).
3. **`CLKGATESTATUS` and `SOFT_RESET` around a transfer's end,** sampled as fast as the
   sampler allows. It may still miss the pulse. On our side, the reset from §1 is the
   direct test.
