# SGX530: programs over 16 registers a pixel

**2026-12-07, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-12-07-1600](2026-12-07-1600-sgx530-cube-maps.md).

The biggest refusal left in the `shaders` list was "over 16 registers a pixel": 53 cases. A
compiled program now runs with up to 48 registers a pixel.

## The limit was PDSTASK's, not the pixel size's (C)

The 16 traces to 2026-12-03-0300, where "at 20 or more nothing renders" was about `PDSTASK`
(control word b25-29), not the pixel size (b0-6). No pixel size over 16 had been tried. Lifting the limit to 64 ran 36 of
the 53, and 17 reset the GPU.

The hwt hook's flat objects (no primary attributes), with `limm` to r0-r(n-1) and r<n> read
back:

| pixel size | PDSTASK | result |
|---|---|---|
| 20 | 16 | r19 its own, r20 reads r0 |
| 21-24 | 16 | rounded up to 24: r23 its own, r24 reads r0, r40 reads r16 |
| 25 and up | 16 | every task resets the GPU, a program that only touches r4 too |
| 24 | 17, 20 | reset |
| 28, 32 | 12 | every register its own (r30 at 32) |
| 32 | 13 | reset |
| 44 | 9 | runs |
| 64, 96, 127 | 6, 4, 3 | run |
| 127 | 4 | reset |

So registers wrap modulo the pixel size in fours, as at 16 and under (2026-12-07-0000). The
pixel size times `PDSTASK` has a ceiling of about 400 here. `PDSTASK` over 16 always resets, as at
pixel size 1 (18, 2026-12-03-2300). `DMS_CTRL`'s pixel-task count (63, 32, 16, 8) doesn't
move any of this.

## Real programs reset lower (C)

`reg530` is new. It draws a vec4 array of n values computed per pixel, read through a
uniform index so that all n stay live:
- over a 64x64 pbuffer;
- rect A, then rect B over part of it with its vertical edges at x = 8 (mod 16), then
  8-wide strips;
- every pixel against the CPU.

With the primary attributes iterated, the ceiling is lower and depends on the program:

| n | pixel size | PDSTASK: runs | PDSTASK: resets |
|---|---|---|---|
| 5 | 19 | 16 | |
| 6 | 24 | 11-14 | 15, 16 |
| 8 | 28 | 9-11 | 12 |
| 10 | 34 | 7 | 8, 9 |
| 7, extra registers | 32 / 40 / 48 | 6-8 / 4-6 / 3-5 | |
| 7, extra registers | 64 | 4 in one run | 2, 3, and 4 in another |

In dEQP, `random.trigonometric.fragment.22` (pixel size 20) reset at 16 while
`atan.highp_vec4` reset nowhere. Both have 4 primary attributes, 16 temporaries, 2 iterations
and 7 SA words. Every program at 16 x 16 = 256 or under ran.

**The change:** `PDSTASK` = min(16, 256 / the pixel size rounded up to four), for example:
- 12 at 20;
- 8 at 32;
- 5 at 48.

Programs at 16 or under keep 16. Over 48 a program is refused ("over 48 registers a pixel"),
since 64 reset now and then at any `PDSTASK`. The constant-color blend's own check moves to
48 as well.

The partial-cover stall that made `PDSTASK` 16 (2026-12-03-2300) was at pixel size 1.
`reg530`'s rect B and strips are that scene, and at the smaller `PDSTASK`s none of them
stalled or drew wrong.

## A secondary attribute count of 1 doesn't reach sa31 (C)

`reg530` with n = 6 drew its last element's alpha as 0. That element was the one in sa31: the
program's SA words ran from sa9 to sa31, 32 words, and the object said 1 (b18-21, in 32s).
With 2, every pixel is right. Extra registers don't change it. So the count is now the words
up to the last, divided by 32, plus 1. Only the 32-word boundary is measured.

## Results (C)

`reg530` n = 2-12 (pixel sizes 9-48): 0 pixels off in 4 frames, and again in 8 frames for
n = 5, 6, 8, 10 and 12. No resets. `cube530`, `tex530` and `ff530` stayed at 0.

dEQP-GLES2, the same runner as 2026-12-05-0300:

| | Pass, before | Pass |
|---|---|---|
| the 53 refused cases | 0 | **50** (twice more: 50 and 50, no resets) |
| `shaders` list (2,021) | 1,872 | **1,922** |

The 3 that fail have no resets:
- `atan2.mediump_vec3`;
- `random.trigonometric.fragment.22`;
- `random.all_features.fragment.79`.

They're trigonometry, like the list's other trigonometry fails. No case went from Pass to
Fail, and the list had no reset.

Nothing else moved:
- `texture.format` stayed at 17 and `texture.size` at 24;
- `color_clear` stayed at 19, `depth_stencil_clear` at 11 and `rasterization` at 36;
- `fragment_ops` stayed at 1,920 Pass and one after the rare reset (the same blend case as
  2026-12-07-1200).

## Still open

- Why a program resets above 256 and not above 400 the way the flat objects do. This is
  probably how long its tasks stay resident.
- Pixel sizes over 48.
- The secondary attribute count at the 64-word boundary.
