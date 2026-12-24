# ES 3.0: flat varyings from the provoking vertex

**2026-12-07, a CE5300 board, `SGX_DEBUG=glsl130,ubo,vtf,tex3d,xfb,bigvary`, on dev 44f883b4.**

## The failures

dEQP-GLES3 `fragment_out` and `fbo` (3,015 cases) on dev: 535 fail, 1,460 pass, 1,020 skip.
The biggest group, 311 fails, is every 8- and 32-bit integer case of
`fragment_out.basic` and `.array` (288) and 23 of `.random`. Their vertex program does
`flat out highp ivec4 var0; var0 = in0;` and the grid of cells comes back as a gradient.

The driver sets DOUTI b25-26 on a flat set, but only the vertex-color source honors it
(GL3.md "Flat varyings"), so every other flat varying is interpolated.

## What changed

GL3.md's plan has the provoking vertex's values reach all three vertices of a triangle.
The simple half of it is done here. A vertex-program variant records which inputs feed
only flat outputs (`flat_only_inputs`): an SSA walk from each output store back to the
input loads, through locals and `if` conditions. It gives up on a shared input, a copy or
an indirect variable. A draw with such inputs is expanded to a list, and those inputs are
fetched from each primitive's provoking vertex (`flat_draw`, after `xfb_draw`). Every
vertex then computes the same flat outputs, and the iterated plane is constant.

Two things went wrong on the way:
- A GLSL vertex output carries no interpolation, so the first version found nothing.
  Flatness now comes from the fragment layout (`sgx_varying.flat`).
- A TGSI vertex output (u_blitter's) reads FLAT after tgsi_to_nir. While the vertex
  side still counted, every blitter draw went through `flat_draw` and each triangle of a
  blit sampled one texel: 148 blit and MSAA cases went from pass to fail. Only the
  fragment layout decides now.

## Numbers

`fragment_out` + `fbo`, ES 3.0 flags:

| build | fail | pass | skip |
|---|---:|---:|---:|
| dev 44f883b4 | 535 | 1,460 | 1,020 |
| this branch | 224 | 1,771 | 1,020 |

311 fail → pass, the whole group, and no other change. The 16-bit integer outputs need
the `int16-rt` branch as well; with all five branches of this batch, 52 fail, 2,868 pass
and 95 skip, none pass → fail.

The plane through three equal values was unconfirmed in GL3.md. It is exact for the
16-bit halves integers travel as: the integer outputs read back exactly.

## Not done

- A flat output that shares an input with a smooth one, or the position, still
  interpolates. That needs the variant of GL3.md's step 2.
- Points need nothing.

## Transform feedback

The first version left a draw that captures on the old path, since the
capture has to hold each vertex's own outputs. piglit's
`ext_transform_feedback-tessellation * flat_first` and `flat_last` (18 tests)
then failed. They compare the capturing draw's image, still interpolated,
with a replay of the capture, now flat; on dev both were interpolated alike.
Such a draw now goes twice (`sgx_draw_vbo_impl`, `ctx->xfb_pass`):
1. The capture, with nothing drawn, through the `GL_RASTERIZER_DISCARD` path.
   It counts no occlusion samples.
2. The flat draw. Its stores go to `xfb_scratch`, every vertex to record 0.

A later plane or MRT pass does only the second. Draws that don't capture,
and captures without flat-only inputs, are unchanged.

That left `triangle_fan flat_first` and `triangle_strip flat_first`: the replay
took its flat color from each captured triangle's first vertex, and the
capture's order (`expanded_vertex`) put GL's provoking vertex second. The
spec leaves the order open. Each expanded primitive is now captured turned
so that `provoking_corner` lands where a list's convention finds it: first
with `flatshade_first`, last otherwise. The turn keeps the winding. It moves
a fan's and an odd strip triangle's vertices under first-vertex, and a
polygon's under last-vertex (piglit's polygon `flat_last`, a warning with
the two passes alone, passes).
