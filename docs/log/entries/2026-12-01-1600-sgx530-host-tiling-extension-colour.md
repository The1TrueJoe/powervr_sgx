# SGX530: host tiling through the transfer extension, and iterated vertex colour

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

## Open

- **A textured object.** Under the copy's textured program, the object samples row 0 at u =
  x/64, whatever its own TSP words and vertex format (0x02, 0x42, 0x43 with a leading 1.0)
  and with the iterator's projection off. The transfer then stalls after five tiles. The
  background alone, textured in render type 0, is exact on every tile (4096 of 4096). So the
  object's texture-coordinate layout isn't known yet.
- **An unpacked iterated value** (USE issue 0, two floats, pixel size 2) delivers 0.
