# SGX530: host tiling through the transfer extension: colour, texture, streams

**2026-12-01, the OMAP3630 test board, RAM only. Released clean.** Host tiling is being built
([design](../../porting/cores/sgx530-host-tiling.md)). It follows
[2026-11-29-2345](2026-11-29-2345-sgx530-host-triangle-every-tile.md).

## The extension renders the host PB (C)

`DRM_POWERVR_SGX_EXT_SGX530_TRANSFER` with `HOST_TILED` and the region headers' address, and no
bring-up parameters (no `probe_xfer`, no `probe_init`). `powervr_sgx_blit -c -H -L`: the
11-29 triangle over all 16 tiles of a 64x64 target, in render type 0. 1420 pixels are the
triangle's colour (its area is about 1418), 2676 the background's, and none are anything else.
The TE region-table write (0x21c) the bring-up runs also made isn't needed.

## Iterated vertex colour (C)

Each vertex of the object gets its own colour, and the pixel program writes what the iterator
delivers: `or o0, pa0, pa0 [skipinv end]` (the copy's form: `mov` hangs on this core). The
three vertices red, green and blue give a smooth blend: red at (5,5), green at (20,56), blue
at (57,20), and 0xff515757 at (28,28).

What it takes:
- **The iterator word** (img-sgx's SGX535 fields, L): no coordinate set (b0-3 = 15), USE issue
  10 (the packed colour, b12-15), four components (b22-23 = 3), gouraud (b26-27 = 3), the last
  USE issue (b25). 0x0ec0a00f. b24 (perspective, by img-sgx's reading) is left clear: these
  vertices carry no RHW.
- **DOUTU word 0 b19**, the wait for the iterator. Without it the task runs before the colour
  lands, and pa0 holds unrelated values.
- **A pixel size of 2** in the object's pixel control word (b0-6, L: the primary attribute
  registers a pixel takes): 0x10030002. With 1, the render never ends once the task waits
  for the iterator.

The primary program is the clear's DOUTU, then `DOUTI ds1[1]`, then `HALT`.

## The vertex word is x high (C)

The colours put x in the high half of an ISP vertex word and y in the low half, and the TSP
records in the same order as the vertices. The 11-29 entry had it the other way. Its triangle
is the same shape transposed, so it couldn't tell.

## The TSP record layout (C)

Per vertex, in the object block's TSP data:
- word 0, a float (1.0 here);
- the packed colour, when the vertex format's b6 is set;
- then the texture coordinates, u and v.

The vertex format word (the low bits are the words per vertex) has to match. Tested: 0x42
`[1.0, colour]` (the stock object's), 0x44 `[1.0, colour, u, v]`, and 0x03 `[1.0, u, v]`.
With a wrong format, the object's coordinates are garbage: 0x02 or 0x43 for `[u, v]` or
`[1.0, u, v]` sample row 0.

## A textured object (C, but it stalls)

The copy's textured program, the background textured too, and the triangle's (u, v) set to
the transposed position. Every pixel the triangle covers is exactly the texel it should be:
1384 triangle pixels and 2648 copy pixels, none wrong, in a run that finished all 16 tiles.

But most runs stop partway: the job times out after 5 or 10 of the 16 tiles. Three identical
runs gave 5, 10 and 16. The first tile it stops at, (1,1), is the first one the triangle
covers completely. Varying the pixel control word:
- the pixel size: 1 to 4;
- the USE task size: 1 to 3, where 0 renders nothing;
- the PDS task size equal to the USE task's (0x08030001, img-sgx's rule, L): stops at tile 5
  every time.

None of them fixes it. Without the secondary PDS program, the object faults. The untextured
object with iterated colour never stopped, over the same tiles, in six runs. The background
alone, textured in render type 0, finished every tile.

## Streams (C)

- **More than one object per stream:** two entries, then the terminator. Both objects draw, each
  with its own colour.
- **A link:** the entry pair `0x80000000`, then the byte offset of the stream's next part from
  the 3D base, like an object entry. It works within a page and into another 4 KiB page. A
  single-word link (in bytes, dwords, 16-byte units, or as an absolute address) hangs the 3D.

## The object word (C, partly)

For one triangle, the stream entry's low 16 bits don't matter: 0x0000, 0x0001, 0xfffe and
0xffff all draw. Bits 20-23 must be 0xa, whether the object has 1, 2 or 3 TSP words a vertex.
- 0x8 or 0x6 (the stock frame's other values): nothing drawn.
- 0: the 3D hangs.
- b26 clear: nothing drawn.
- b27 set: a fault.

So each triangle in its own block, with 0x44a8ffff, is the form that works. Strips and fans
in one block (where the mask would matter) are still open. The draw module can hand over
independent triangles, and lines and points as triangles.

## For the TA (parked)

What the TA would have to write is now known on this core: the stream entry pair and link pair,
an object block per triangle, and a TSP record whose vertex format names word 0, the colour
(b6) and the coordinates. A TA output that differs from these is a lead when it's unparked.

## Open

- **The textured object's stall**, above: intermittent, with textured objects only.
- **Strips and fans** in one object block: the vertex count, word 6 and the mask bits.
- **An unpacked iterated value** (USE issue 0, two floats, pixel size 2) delivers 0.
