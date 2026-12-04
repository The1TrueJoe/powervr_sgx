# SGX530: triangles through Mesa's draw module, the clear drawn as an object

**2026-12-02/03, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-12-02-2200](2026-12-02-2200-sgx530-mesa-clear-frame.md).

## The path (C)

On a host-tiled core, `sgx_draw_vbo` goes to `sgx_draw530.c`. Mesa's draw module runs the
vertex shader (st's NIR), clips and culls on the CPU. A last draw stage hands each triangle in
window coordinates to the winsys (`sgxws_ht_tri`). The winsys bins each triangle into the
tiles its bounding box touches, as a stock-layout object block, with a `limm o0, #colour`
program per colour. The fragment shader has to be a constant or uniform colour so far
(`match_fs`).

## Render targets are linear on this core (C)

A 64x64 pbuffer is a POT texture, so the driver made it twiddled (`t1_layout` 0). The SGX530's
PBE writes rows whatever the side word's twiddled bit says. A readback that de-twiddled them
looked like 2x2/4x4 blocks of the triangle scattered over the target, while uniform clears
hid it. `sgx_tex_twiddled` now gives a host-tiled core's render targets linear rows. A
twiddled target is refused with a warning.

## The stall: the background object beside other objects (C)

Frames with triangles stalled at the first tile where a triangle covered part of the tile.
`powervr_sgx_blit -H` stalls the same way on the same triangles, so it isn't Mesa. Ruled out
(statistics over 6 to 12 runs where it mattered):
- the pixel partitions (2 or 3, through a scratch microkernel image);
- the end-of-tile attribute size, and the `limm` end-of-tile at the stock's size 2;
- ISP word A (depth write, LESS);
- the stream entry's high bits and word 6;
- the stock render's ISP registers 0x418-0x424;
- 0xa00 and 0xa6c.

`ISP_IPFMISC`'s pass start mattered for small triangles, and nothing else did.

The stock driver's parameter buffer (an earlier capture) has the answer. Every tile's stream
starts with a depth clear and then **the clear as an object**: one triangle from (0,0) to
(2w,0) and (0,2h), with the clear's program. The background object is never visible.
Replayed through the blit tool, with a triangle that always stalled over the background:

| per-tile stream | result |
|---|---|
| depth clear, colour-clear object, the triangle (its own program) | no stall, 2 of 2 |
| colour-clear object, the triangle | no stall, 2 of 2 |
| depth clear, the triangle (background visible) | stalls, 2 of 2 |
| the triangle alone (background visible) | stalls, 2 of 2 |

The winsys now puts the clear object first in every tile's stream, and the zero-area object
is gone.

## Board results, 64x64, default modules and microkernel (C)

| scene | runs | result |
|---|---|---|
| `sgx_clearcheck` | 17 | PASS every run |
| `full`: two triangles over the target | 25 | 24 exact (4096/4096); one lost the last tile |
| `blit`, `slant`, `half`: one triangle covering tiles in part | 9 each | exact but edge pixels (40, 1, 32) in 8, 8 and 7 runs; the rest stalled |
| `rect`, `overlap`, `strip` | 3 each | stall every time |

## Still open

- **A later triangle hiding part of an earlier one** stalls when its vertical edge sits at
  x = 8 (mod 16). Rectangles at any other x offset are exact, and swapping the two triangles'
  order passes. The PDS control word's `PDSTASK` (b25-29) moves which offsets fail (at 12,
  `rect` passes and others fail). At 0-2 nothing renders, and at 20 or more nothing either. So
  it's how pixels are grouped into PDS tasks when part of an earlier object's group is hidden.
- **The rarer stall** in single-triangle frames, and the last tile now and then.
- **The iterated colour** (`DOUTI` + `or o0, pa0, pa0`, pixel size 2) delivered zero colour in
  some frames and stalled pairs, so the objects use a `limm` per colour. The background object
  takes no iterated colour in any TSP layout tried.
- **The fill rule:** the edge pixels against a pixel-centre rasterizer.
