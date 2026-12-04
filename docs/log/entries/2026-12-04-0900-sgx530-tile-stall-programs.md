# SGX530: the one-tile stall and the pixel programs: no lever moves it

**2026-12-04, the OMAP3630 test board, RAM only. Released clean. No code change.** It follows
[2026-12-04-0600](2026-12-04-0600-sgx530-kmscube-stall.md).

The repro: tile (2,1) of kmscube frame 4 moved to 64x64. It holds two flat triangles meeting
along a slanted edge, a 5-pixel sliver of a third, and the clear. It's drawn in two orders
(`a023`, `a302`), plus the whole shifted frame (`sall`). The switches are on branch
`wip/sgx530-tile-stall` (7ac3c014, not for dev). Resets are counted over the runs shown.

| switch | a023 | a302 | sall | kmscube, 30 frames | test scenes |
|---|---|---|---|---|---|
| (none) | 1-6 / 4 | 1-6 / 4 | 5-9 / 4-6 | 26-29 timeouts | right |
| `limm` without skipinv | 4 / 4 | 6 / 4 | 8 / 4 | 26 | |
| `limm [skipinv]`, then `nop [end]` (no skipinv) | 4 / 4 | 1 / 4 | 7 / 4 | 27 | |
| every flat object on one PDS program (the clear's) | **0 / 6** | **0 / 6** | **0 / 6** | 18 | the `many` grid 9 resets in 20 (2 without) |
| one USE program, a PDS program per colour | 4 / 6 | 10 / 6 | 12 / 6 | | |
| no secondary task on triangles | 8 / 4 | | | 0 | **wrong**: 0-15 of 24 frames right, 28-69 resets |

What these rule out:
- **skipinv on a one-instruction program:** a task of only invalid instances that skips its
  own `end` would be a lockup. With the end on an instruction without skipinv, nothing
  changes.
- **Different pixel programs in a tile:**
  - One PDS program for every flat object clears this repro.
  - The `many` grid has only two programs, the clear's and one colour, and stalls more with
    one program.
  - Sharing only the USE code doesn't clear the repro.

  So it isn't the number of programs.
- **The secondary task:** without it, kmscube stops timing out. That isn't a fix: frames
  of the test scenes go wrong and reset much more, so the GPU just isn't doing the work.

The stall follows partial cover at 4x4-block level: small objects, slivers and slanted edges
that split blocks between objects. It depends on draw order, and the registers, programs and
frame forms tried here don't move it.

## Next leads

- **The hang state on the deterministic repro:** the USE, PDS and DMS status registers at
  the stall, against a run of the order that doesn't stall (`a230`).
- **The stock stack drawing the same tile:** the repro's three triangles through the
  vendor GLES (observation only, as for the earlier stock captures), and its parameter
  buffer for that tile against ours: object grouping, stream entries, ISP words and PDS
  words. The stock driver doesn't stall on arbitrary geometry, so its frame for this tile
  is the reference.
