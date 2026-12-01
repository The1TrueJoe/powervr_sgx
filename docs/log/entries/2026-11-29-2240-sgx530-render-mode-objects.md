# SGX530: a stock frame with more objects, and render-mode register tests

**2026-11-29, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-11-29-2215](2026-11-29-2215-sgx530-host-pb-objects-no-pixels.md). The host buffer, render
type 0 and the counting programs are set up as in that entry.

## The render-only registers (C)

These are set to the stock render's values on top of a transfer:
- `ISP_ZLSCTL` and the depth/stencil bases (0x480-0x490);
- `3D_AA_MODE` (0x42c);
- 0x630;
- 0x63c.

All of them hold, and none changes the result: bg off still gives no pixel task, and bg on
still never ends the tile. 0x63c holds only if the microkernel's transfer start stops writing
it. At 3, with bg on, the job faults at address 0 (requestor b3). With bg off, the render
completes with no pixels.

The other changes made no difference either:
- `ISP_IPFMISC` (0x414) at the stock's 0xf0000 (`UPASSSTART` = 0xf), at 0, or at the
  transfer's 0x100 (`PROCESSEMPTY`);
- `BIF_TA_REQ_BASE` (0xc90) set to the 3D base. The stock render has it equal to its 3D base
  (O). Ours is 0.

## A stock frame with two more triangles (O)

The test client drew a small triangle inside tile (0,0) and a second one across the top two
tile rows, after the frame's red triangle. The stock driver's frame:
- **Register values:** `ISP_RGN_BASE` (0x408) at the region headers when the 3D starts, as
  before. `BIF_3D_REQ_BASE` (0xcac) and `BIF_TA_REQ_BASE` are both the parameter buffer's
  page 0. `ISP_BGOBJ` 0x300, `ISP_IPFMISC` 0xf0000.
- **`ISP_BGOBJTAG` (0x4c4) is 0x0203ed00.** That gives a TSP data size of 2, and a vertex
  pointer to the background block, outside page 0. Our transfers write the same register as
  2 << 24 | block offset / 16.
- **The region headers are unchanged:** sixteen headers, one per 16x16 tile, at 8-pixel
  positions. Only the last header has b31 and b28.
- **Each tile's stream** lists the frame's objects in draw order. The new objects are in the
  tiles they touch, and each stream ends with 0xc0000000.

The object blocks have the same layout as on 11-20:
1. three PDS words;
2. the TSP data;
3. ISP word A, then word B if A's b9 is set;
4. 0x46124612;
5. 0x41 or 0x42, then one more word;
6. three vertices.

The stream entry points at word A. Read with img-sgx's ISP word A fields (L):

| object | word A | what it means | PDS words | stream entry |
|---|---|---|---|---|
| depth clear | 0x01e00000 | compare always, depth write on, tag write off | all zero | 0x4468ffff |
| colour clear (2 TSP words per vertex) | 0x01d00200 | compare always, depth write off, word B (0xf0) follows | set | 0x44a8ffff |
| red triangle (1 TSP word) | 0x01d00200 | the same | set | 0x44a8ffff |
| the two new triangles (1 TSP word) | 0x01d00200 | the same | set, first word different per object | 0x4488ffff |

So the depth clear never makes a pixel task: its tags aren't written. Every shaded object
compares always, so depth can't be what keeps our objects from shading. The stream entry's
b21-23 differ between the objects (3, 5, 5, 4), but their meaning isn't known yet.

## Render type 3 shades the background whatever the stream says (C)

With 0x404 = 3 (the transfer's type) and `ISP_RGN_BASE` at our header:
- with bg off, tile (0,0) is shaded by the background program;
- the output is the same with the red triangle, an 8-pixel triangle, or the depth clear alone;
- the stream position reads 0.

In type 3, the ISP shades the background tile and doesn't read the stream. Type 2 faults at
3D base + 0x1902000: it treats 0x408 as an offset.

## Render type 0 with the background on (C)

| pixel program | result |
|---|---|
| the plain clear (one `limm o0`) | no end-of-tile task runs, the job times out |
| the counting one (`phas`, load, add, store) | 4-5 pixel tasks, then 3 end-of-tile tasks, all on tile (0,0). The job times out |

With bg off, the same streams complete, with one end-of-tile task and no pixel task. A stream
that holds only the terminator hangs in both modes (`ISP_STATUS2` primitive field 0x1f).

## Where it stands

The object words now match the stock's word for word, including the page layout and the
stream. In render type 0:
- with the background off, the ISP walks the stream but the objects give no pixel tasks;
- with it on, the tile never ends.

What's left to compare is the state a render sets that these tests didn't cover:
- the render box (0x40c/0x410) in 8-pixel units;
- the background block that the stock's `ISP_BGOBJTAG` points at;
- the stock's pixel and end-of-tile programs' sideband (observation only).
