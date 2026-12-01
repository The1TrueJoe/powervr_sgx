# SGX530: the stock render's pixel settings, against ours

**2026-12-01, the OMAP3630 test board: one capture boot (observation only, register values;
restored and verified), then RAM-only runs. Released clean.** It follows
[2026-12-01-2300](2026-12-01-2300-sgx530-host-tiling-partitions.md).

## The stock render (O)

The stock stack rendered our client's multi-object scene (a clear and three overlapping
triangles, the result as expected). The 3D's registers, sampled while it ran:

| register | stock render | our host-tiled transfer |
|---|---|---|
| `ISP_IPFMISC` (0x414) | 0x000f0000 | 0x000f0100 (#157) |
| `ISP_BGOBJ` (0x4bc) | 0x300 | 0x300 |
| `EVENT_PIXEL_PDS_INFO` (0xa64) | **0x00004ffe**: attribute size 2 | 0x00100ffe: attribute size 128 |
| `DMS_CTRL` (0xa74) | 0x083f8200, then **0x09bf8200** for the 3D: 6 pixel and 4 vertex partitions, b16-20 set | 0x06e08200: 3 and 3, b16-20 clear |
| pixel event data rows (0xa60) | 4 | 4 |

## Their settings in our frames (C)

Twelve runs of the untextured triangle and six of the textured quad per row. The blit test runs
three rounds.

| 0xa64 attribute size | `DMS_CTRL` | untextured | quad | blit test |
|---|---|---|---|---|
| 128 (ours) | ours | 0 of 12 stall (1 in 24 over all runs) | 2 of 6 stall | exact |
| 64 | ours | 0 of 12 | none stall; 2 runs with 8 to 16 wrong pixels | exact |
| 32 | ours | 0 of 12 | 2 runs lose half a tile, 1 with 24 wrong | exact |
| 2 (the stock's) | ours | 0 of 12 | 4 runs lose half a tile or more | 6 bad cases, a timeout |
| 4 | ours | 0 of 12 | 4 runs lose half a tile or more | 1 bad case |
| 2 | the stock's | 11 of 12 stop after tile 2 | 1 run loses half a tile | (not run) |
| 4 | the stock's | 12 of 12 stop after tile 2 | 1 run wrong in one pixel row | (not run) |

So the stock's two values don't work with our end-of-tile program. The stock pairs them with its
own end-of-tile and pixel-event programs. Ours (2026-12-01-1000) DMA the PBE words and the
pitch into pa0-pa4 and emit from there. The smaller our attribute size, the more often a quad
loses half a tile: one of the two emits writes nothing, as if part of pa0-pa4 never arrived.

## Where it stands

- The pass start (#157) holds the stall to about 1 in 24 on the untextured scene, and the blit
  test stays exact. That remains the driver's setting.
- What's left (the rare stall, wrong texel blocks, and missing tail tiles with more partitions)
  points at how our end-of-tile task shares attribute and partition space with pixel tasks.
  The stock's settings only fit its own end-of-tile program.
- Next, with the coordinator's OK for a data read: the stock render's pixel-event data segment
  (data rows only, as in 2026-11-30's option (a)). It would show how the stock's end-of-tile
  gets its PBE words, with an attribute size of 2.
