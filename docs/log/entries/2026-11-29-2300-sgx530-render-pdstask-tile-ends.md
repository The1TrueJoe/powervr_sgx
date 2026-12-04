# SGX530: a render's tile ends with the background on; the PBE stays silent

**2026-11-29, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-11-29-2240](2026-11-29-2240-sgx530-render-mode-objects.md). Setup as before: our
host-written parameter buffer at `3D_REQ_BASE`, render type 0, `ISP_RGN_BASE` at its header,
and the stock frame's red triangle as the only object.

Two blit knobs make these runs possible. `-J` offsets from 0x3000 now poke the background
block, which sits right after the PB. `-F val` prefills tile (0,0) of the destination, so a tile
the PBE didn't write can be told apart from one it wrote with zeros. The counting programs
here have no `phas`: one with `phas` changes how many tasks run.

## The stock render's background block (O)

A full register-window sample and the whole 4 MiB parameter buffer, taken through a stock
render:
- **`ISP_BGOBJTAG` counts in 16-byte units**, as in our transfers. The stock's 0x0203ed00
  points at PB base + 0x3ed000.
- **The block is in the object form:**
  - three PDS words (secondary, control, primary);
  - the TSP data, two words per vertex: (0,0), (1,0), (0,1);
  - 0x00000002, then 0;
  - three vertices (12.4 XY with the 0x4000 bias, Z 1.0);
  - 0.
  It has no ISP words. The 0x2 matches the 0x41/0x42 word in the objects, whose low bits
  are the TSP words per vertex.
- **The PDS control word** is 0x20030002 for the background and 0x20078001 / 0x20030001 for the
  objects. Read with img-sgx's fields (L), that's a nonzero `PDSTASK` (2x2 blocks per PDS
  task, b25-29) in every one. Ours, copied from the transfer, is 0x00030001: `PDSTASK` 0.

## PDSTASK ends the tile (C)

With bg on (0x300), the render goes from hanging to completing:

| PDS control word | result |
|---|---|
| 0x00030001 in both (ours, as before) | no end-of-tile task, the job times out |
| 0x20030001 in the object only, or in the background block only | the same |
| **0x20030001 (or the stock's 0x20078001 / 0x20030002) in both** | **9-13 pixel tasks, end-of-tile, the render completes** |

The block's tail (the object form above, or our transfer's) makes no difference.

**The TSP reads the object's own PDS words with the background on.** Garbage in them faults
on a code fetch (requestor b2) at PDS base + offset·16. With the background off, it doesn't:
the object never reaches the TSP.

## The PBE writes nothing in render type 0 (C)

In every type 0 and type 1 run, these are unchanged:
- tile (0,0) keeps its prefill;
- `PIXELBE_SIG01/02` (0x308/0x30c) stay 0;
- `PIXELBE_EMIT` (0x4ec) stays 3.

The same programs in type 3 write the tile and change both signatures. The end-of-tile task
runs in type 0, but its emits produce no PBE output.

None of these changes it:
- a constant tile word for tile (0,0) (write enable, with or without b27);
- ptoff events running the end-of-tile program (`-j`), or no ptoff mask (`-k 0`);
- the stock's `DMS_CTRL` 0x09bf8200 (0xa74 left alone by the microkernel);
- the stock's `USE_CTRL` instruction limit, `PDS` DOUT-timeout disable, `USE_MOE`, and the
  SW-event bit of `EVENT_PDS_ENABLE`;
- the stock's ISP state (0x414-0x424) and stencil bases (0x48c/0x490 = 0x80000000).

Notes on render types and partitions:
- type 2 hangs without reading the stream, even with 0x408 as an offset;
- `CACHE_CTRL` 0x804 holds stock's partition fields (0x1000ffff). Ours is 0x10000000. Setting
  0xffff without the invalidate bit hangs the pixel side.

## Our 3D state against the stock render's

Read the same way after the job (32 registers a run, `probe_read`). Apart from the addresses,
our state differs from the stock render's in:
- the DPM (0x600-0x64c: page tables, thresholds, 3D deallocate);
- the USE code bases (0xa0c-0xa48);
- the other-event PDS program (0xa68/0xa6c);
- the PDS PC base (0xb2c);
- `BIF_TA_REQ_BASE`;
- the cache partitions.

What's next: what a render needs before the PBE takes an emit, with the DPM state first.
