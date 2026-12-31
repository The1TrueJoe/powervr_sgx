# SGX530: a host-tiled render path

**Status: being built (option A). Joseph reversed the earlier "wait for the TA" on
2026-12-01: "Revisit host tiling".** It describes a 3D
path for the SGX530 that uses no TA. The CPU writes the parameter buffer (region headers,
control streams, object blocks), and the GPU's ISP, TSP, USSE and PBE rasterize and shade it.
The TA on this core is still blocked ([sgx530.md](sgx530.md), "The TA stream"). This path
gives Mesa working 3D on the SGX530 while the TA stays parked, and can be retired, or kept as a
fallback, once the TA runs. **Nothing changes on the SGX545.**

Facts are tagged as in the rest of the porting docs:
- **C**: confirmed on the SGX530 test board;
- **O**: observed on the stock stack;
- **L**: from a cleared source.

## What the hardware already takes (C, 2026-11-27 to 11-29)

A 64x64 target, all 16 tiles, with one host-written triangle crossing them. It is shaded by its
own pixel program over the background object, and the render completes
([log](../../log/entries/2026-11-29-2345-sgx530-host-triangle-every-tile.md)). What that took:

- **Render type 0** (`ISP_RENDER` 0x404 = 0). `ISP_RGN_BASE` (0x408) holds the address of the
  region headers. `BIF_3D_REQ_BASE` (0xcac) is the buffer's base; stream and object offsets
  count from it.
- **Region headers**, 12 bytes per tile, grouped by macrotile as the stock's render is
  ([sgx530-3d-setup-cleanroom.md](sgx530-3d-setup-cleanroom.md) §3-4):
  - word 0: `x/8 << 16 | y/8`, the tile's position in 8-pixel units, with the macrotile
    number in b12-15, b28 on each macrotile's last header and b31 on the frame's last;
  - word 1: the stream's byte offset;
  - word 2: 0.

  The columns and rows split at half the tiles rounded up to 4, so a frame has up to four
  macrotiles (numbers 0, 3, 12 and 15). One transfer takes the whole frame (C, 2026-12-22:
  800x480 at 30 ms a fill against 80 ms in 94 transfers of 16 headers). The 16-header limit
  noted on 2026-12-02 was not a count: transfers of 32, 64 and 256 headers render too. 17 does
  not (nothing drawn, no stall), likely because a part starting 204 bytes on is not 64-byte
  aligned.
- **The clear as an object, first in every tile's stream** (one triangle from (0,0) to
  (2w,0) and (0,2h), as the stock driver draws it). With the background object visible beside
  another object, the 3D stalls. Render targets are linear: the PBE ignores the side word's
  twiddled bit (C, [log](../../log/entries/2026-12-03-0300-sgx530-mesa-triangles.md)).
- **`DMS_CTRL` pixel tasks 63** (b4-9; the init script's 32 stall frames whose objects hide
  part of each other, C, [log](../../log/entries/2026-12-03-0600-sgx530-pixel-task-limit.md)).
- **PDS programs 64-byte aligned.** At 16 bytes past a 64-byte boundary, an 8-word-layout
  program stalls the frame after a few tiles (C, the same log).
- **Control streams**, one per tile. Each entry is two words: an object word (`0x44a8ffff`
  and similar; b22-23 count the object's ISP words, 3 with ISPC: `0x44e8ffff`, C 2026-12-07;
  the other high bits aren't decoded yet), then the object's dword offset. The
  stream ends with `0xc0000000`. The ISP walks every entry (C: `ISP_STATUS1` reads the last
  entry it read).
- **Object blocks**, the stock layout (O, decoded in
  [2026-11-29-2240](../../log/entries/2026-11-29-2240-sgx530-render-mode-objects.md)):
  1. three PDS words: secondary, control, primary;
  2. the TSP data, n words per vertex, the first 1/w;
  3. ISP word A, then word B if A's b9 is set;
  4. `0x46124612`;
  5. the vertex format: b6 when the first TSP word is 1/w, and in the low bits 1 plus the
     attributes' components (a packed color counts one; 2026-12-08, O);
  6. the sets' word: b30 when a packed color follows 1/w; for coordinate set k, b2k-2k+1
     its size (0 two components, 1 three, 3 four) and b(20 + k) when it's packed as halves
     (2026-12-08, O);
  7. three vertices: X and Y as 12.4 fixed point plus a 0x4000 bias (x in the high half, C
     2026-12-01), then Z as a float.

  The stream entry points at word A. Its depth compare, depth write and pass type are the
  SGX545's ISPA fields (STATE.md) and work here (dEQP-GLES2's depth, stencil and blend cases pass
  on the board); its tag-write bit is untested on this core and open.
- **The PDS control word** (an object's middle PDS word, and the background's) needs a
  nonzero `PDSTASK` (b25-29). 8 blocks works over the whole target; 16 stalls after a few
  tiles.
- **The end-of-tile program's first emit is `emitpix1`** (w0 b26). With `emitpix2` the PBE
  writes nothing in render type 0, and a transfer stalls after its first tile.
- **The background object on** (`ISP_BGOBJ` 0x300) is what makes the TSP run objects' pixel
  programs. With it off, objects never reach the TSP.

## Where it plugs in

The Gallium driver talks to the winsys through `sgxws_begin` / `sgxws_clear` /
`sgxws_draw` / `sgxws_flush` (`src/gallium/winsys/sgx/drm/`). Today those build a VDM
stream for the TA. The host-tiled path is a second backend behind the same calls, chosen
when the device is an SGX530:

| call | the TA path (SGX545, unchanged) | the host-tiled path (SGX530) |
|---|---|---|
| `sgxws_begin` | VDM stream, render target | a frame buffer (PB) for the target: one region header per tile, an empty stream per tile |
| `sgxws_draw` | a state block and a draw in the VDM stream | transformed vertices in, triangles out: an object block each, appended to the streams of the tiles it touches |
| `sgxws_clear` | a full-screen object | the background object's color and depth (already a single 3D register set), or a full-screen object |
| `sgxws_flush` | TA kick, then 3D | terminate every stream, set the last header's b31/b28, submit one 3D-only job |

**ES 2.0 and GLSL 1.00 only:** a host-tiled screen sets `noglsl130` and `nocbf` itself, so
its programs take the float path, with no native integers and no ES 3.0 or GL 3.1. On the
native-integer path the shaders list lost 257 cases and reset the GPU 90 times. Its fragment
stage reports more than 8 texture indirections, so st packs varyings without transform
feedback: seven unpacked floats need seven sets, and the core has five (C,
[log](../../log/entries/2026-12-08-1300-sgx530-es2-only.md)).

**A frame without a color clear** (draws after a flush or a readback, or only a depth or
stencil clear) starts from the target's pixels. Its clear object samples the target as a
linear texture, and each tile reads its own pixels before the PBE stores them. A clear after
draws is two triangles over the target, in draw order (C,
[log](../../log/entries/2026-12-07-1200-sgx530-frames-without-a-clear.md)).

**Depth and stencil across frames (ZLS).** The stock driver's renders store depth and stencil
at the end of every render and load them when the next one doesn't clear (O, 2026-12-08):

- `ISP_ZLSCTL` is 0x3d9 for a 64-pixel-wide store: tiled loads and stores, the depth store
  and forced depth store, the stencil store, and `ZLSEXTENT` (b8-15) 3. To load as well it
  is 0x3ff, which adds the depth and stencil loads and the forced depth load. `ZLSEXTENT` is
  the last 16-pixel tile column: 5 at 96 wide.
- The depth load and store bases are the same buffer, and so are the stencil's (bit 31 on).
  `BIF_ZLS_REQ_BASE` was 0. The region headers carry no load bit.
- Depth is a float per pixel and stencil a byte. Both are in 32x32-pixel blocks (4 KiB and
  1 KiB), row-major over the width rounded up to 32, with the rows linear inside a block. The
  height is rounded up to 32 too: at 96x48 the stencil starts 0x6000 past the depth.
- A `glFinish` alone between two draws doesn't end the render: the stock driver merges both
  into one scene. A readback does.

The transfer extension `DRM_POWERVR_SGX_EXT_SGX530_ZLS` passes the buffer's two addresses
and a load flag, and the kernel writes these registers through transfer command words 17-22
(UAPI.md 3.5). Mesa gives it the depth/stencil surface's ZLS buffer, padded to 32x32 blocks.
A frame that loads keeps its clear object from writing depth (ISPA b20), so the loaded depth
stays (C, [log](../../log/entries/2026-12-09-0100-sgx530-zls.md)).

**A compiled program's texture samples** (non-dependent ones, 2D) are the PDS's: a DOUTI
with the sample's coordinate set in b0-3 and b11 on the last sample, then a DOUTT of the
texture's three words, the SGX535 form (C,
[log](../../log/entries/2026-12-07-1400-sgx530-texture-samples.md)).
A cube map's sample, and any other dependent one, is an `smp` in the program, its texture's
three words in SA after the constants (T1 type 2 for a cube). The PDS hands a sample only two
coordinates. The `smp`s have skipinv clear: with it set, a sample that works out its level
resets the GPU. Twiddled tiles are in Morton order on this core, not row by row (C,
[log](../../log/entries/2026-12-07-1600-sgx530-cube-maps.md)).

**A compiled program's registers** come from its object's pixel size (PDS control word
b0-6): its primary attributes and temporaries together, in fours. The pixel size times
`PDSTASK` (b25-29) stays at or under 256, so a program over 16 registers gets a smaller
`PDSTASK`: 12 at 20, 8 at 32, 5 at 48. Above that, the GPU resets. Programs over 48 registers
are refused, since frames at 64 reset now and then whatever the `PDSTASK`. The secondary
attribute count (b18-21, in 32s) is the words up to the last one, divided by 32, plus 1: a
count of 1 doesn't reach sa31 (C,
[log](../../log/entries/2026-12-07-2000-sgx530-pixel-registers.md)).

**Flat colors** each get a program of their own, `limm o0, #color`: 64 a frame, the clear's
among them. A flat color past those runs the iterated color's program, with its color at
all three vertices. That's exact, and frames have no limit on colors (C,
[log](../../log/entries/2026-12-07-2200-sgx530-flat-colors.md)).

**Mipmaps** are sampled from a twiddled chain, each level right after the one before
(TEX.md "Mipmaps"), the same layout as on the SGX545. T0 b18 clear turns them on and b9 blends
the levels. T0 b21-26 is the LOD bias, in eighths of a level, with 32 meaning no bias: 24 is one
level finer, and 48 two levels coarser. The SGX545 has no bias at 0x3f, and 0 on this core
reads level 0 up to LOD 4. That also picks the min or mag filter from the biased LOD, so before
this, a texture whose min and mag filters differed filtered wrongly too. A mipmapped 2D texture
that something may render into is rows, and is sampled from a separate twiddled chain
(`sgx_tex_ht_chain`). The rows are made at the first render into it. glGenerateMipmap fills
its levels on the CPU. Cube maps keep their levels in each face's chain, the faces
`sgx_tex_offset` apart, and read right (C,
[log](../../log/entries/2026-12-07-2330-sgx530-mipmaps.md)).
A cube with levels that's sampled without mipmaps reads its level-0 copy
(`sgx_resource_cube0`), as on the SGX545. A sampler without mipmaps steps from face to face as
if each were level 0 alone, so with the chain in place it read the next face's levels (C,
[log](../../log/entries/2026-12-08-0000-sgx530-cube-levels.md)).
A shader's bias runs as the compiler emits it: for 2D, gradients scaled by 2^bias, and for a
cube, an explicit LOD. Both read the right level (C,
[log](../../log/entries/2026-12-08-0300-sgx530-bias.md)).
A cube whose faces aren't a power of two is stored as the SGX545 stores it, each level an
atlas of the six faces one under another (`sgx_tex_npot_cube`). The draw binds level 0's
atlas as a linear 2D texture, and a variant of the fragment program, compiled only while
such a cube is bound (`sgx_fs_for_ht`), reads it at (s, (face + t) / 6) with float math
(`lower_npot_cube_ht`). Two of dEQP's 15x15 LINEAR size cases are still a little outside
its threshold (C,
[log](../../log/entries/2026-12-09-1800-sgx530-npot-cubes.md)).

**A8, L8 and LA88** are kept as RGBA8888 on this core: the driver reports them unsampleable
on a host-tiled core, so st picks RGBA8 and expands the texels on upload, (0, 0, 0, A),
(L, L, L, 1) and (L, L, L, A). None of this core's T1 codes returns GL's channels for them.
With T0 b30 set, code 19 (20-22 the same) reads an 8-bit texel as (x, x, x, x), and code 7
reads a 16-bit one as (lo, hi, lo, hi). Each would need a swizzle in the program, and this
core's programs don't take the view's swizzle yet. The SGX545's codes 0x19-0x1b read as
other formats (C, [log](../../log/entries/2026-12-07-2345-sgx530-luminance-alpha.md)).

**RGBA8 textures are stored B, G, R, A:** this core's PBE stores B, G, R, A bytes whatever
the sideband says. Codes 5 and 7 change the texel size, not the order, so a render into an
R8G8B8A8 texture (an FBO, or a GPU blit for glCopyTexImage) came out with R and B swapped. On
a host-tiled core, every texture sampled as T1 0x0d (RGBA8 and RGBX8, and R8 and RG8, which
are widened to RGBA8) keeps B, G, R, A bytes instead. It is sampled as 0x0c, which delivers
the same texel, and the CPU copy swaps R and B on encode and decode. A GPU blit into a texture
without alpha goes through the CPU: the X byte stays 1 only through a compiled program's
epilogue, and u_blitter's program has a noperspective varying, which this core's compiled
path doesn't take (C, [log](../../log/entries/2026-12-08-1900-sgx530-rgba-targets.md)).

**Perspective comes from the first TSP word:** with format b6 set, the TSP divides the
attributes it iterates by each vertex's first TSP word, and the stock stack writes 1/w there,
unscaled, with the depth in the ISP z (O, 2026-12-08: triangles with w 1, 2 and 4, with and
without a depth test, read back perspective-correct). Without b6 the TSP divides by the ISP z
instead, so a depth-tested draw iterated its attributes by its depth (C). Every host-tiled
object now carries 1/w (the clears 1), and the attributes are exact with any depth state (C,
[log](../../log/entries/2026-12-08-0400-sgx530-rhw.md)). The earlier way, z as 1/w when depth
was unused, is in [2026-12-08-0100](../../log/entries/2026-12-08-0100-sgx530-perspective.md).

**That division needs DOUTI b24, except for samples:** a plain iteration (a varying the
program reads, or the vertex color) with b24 clear is iterated affine, whatever 1/w is. The
texture coordinates the PDS samples come out perspective-correct either way, and 2026-12-08's
check (`persp530`) sampled them. With b24 on every plain iteration, a vec2 varying read by
the program and a varying color are both exact at w 1 to 3 and 1 to 0.4 (C, 2026-12-10, a
sweep of the DOUTI bits no field was known for, [log](../../log/entries/2026-12-10-1400-sgx530-iter-perspective.md)).

**The scissor is applied on the CPU:** each triangle is clipped to it in window space before
it's binned. The SGX545's way, pass type 3 objects that write the ISP's visible bits (STATE.md
"Scissor and partial viewports"), isn't tried on this core yet.

The pixel side doesn't change. The driver already makes, per draw:
- the fragment program and its PDS programs;
- the ISP words A and B (depth, stencil, cull, blend);
- the TSP iteration words and the texture words.

The TA state block carries those today. The host-tiled backend copies them into the object
block's PDS words and ISP words instead.

**The kernel: one SGX530-only extension.** A transfer is already a 3D-only job with a
background object and an end-of-tile program, the job this path needs.
`DRM_POWERVR_SGX_EXT_SGX530_TRANSFER` (id 3) on `drm_powervr_sgx_cmd_transfer` adds:
- `flags`, bit 0 `HOST_TILED`: render type 0. A flag, not the render type itself, because an
  absent field reads as 0 and 0 is the host-tiled type;
- `region_headers_addr`: the region headers, 16-byte aligned, with 12 bytes a tile of the
  command's tile range checked mapped in the client's VM. It is set exactly when the flag is.

**Bring-up only** until SGX530 client isolation is closed (the kernel's heaps and EDMPROTECT
reachable from client page directories on this single-context core). The extension is accepted
only under `allow_unisolated=1`, the parameter the SGX530 already needs to probe. The submit
refuses it otherwise, and the query leaves it out. The header array is checked mapped for 12
bytes a tile of the command's tile range.

With the flag, the kernel writes command word 1 (`ISP_BGOBJ`) as 0x300, word 3 (the render type)
as 0, word 4 (`ISP_RGN_BASE`) as the address, and word 5 (`ISP_IPFMISC`) as 0x000f0100. The microkernel's `k_transfer` already
programs words 0-16 (`T3_CMD`), so it needs no change. The bring-up runs set the same words
through `probe_xfer`. Other cores refuse the extension (-EOPNOTSUPP). The streams and objects
the headers point at are read in the client's own VM, as a transfer's source already is.

## The vertex work

The ISP takes screen-space vertices: 12.4 fixed-point X/Y and float Z. With no TA, something
else has to run the vertex shader, clip, and do the viewport transform.

**A. On the CPU, with Gallium's draw module (recommended to start).** That's how i915g runs
on hardware with no vertex shading. The draw module:

- runs the vertex shader (gallivm/LLVM where available, otherwise the interpreter; the armhf
  kit has LLVM, `mesa/cross/llvm.sh`, and `DRAW_USE_LLVM=0` picks the interpreter);
- clips and culls;
- hands post-transform vertices to a `vbuf_render` backend.

Our backend bins each triangle and writes its object block. The TSP data per vertex (color,
texture coordinates) are the vertex shader's outputs, written as the block's per-vertex TSP
words.

As built (`sgx_draw530.c`), a draw of filled triangles with no clipped vertex goes through
the `vbuf_render` (`ht_render`): each vertex's position and color words are made once
(`sgxws_ht_vert`) for all the triangles that share it, and the triangles are culled and
binned in the pipeline's order, so the parameter buffer is the same. Points, lines, clipped
vertices' triangles, unfilled polygons, polygon offset, two-sided color and a scissor cut
still go through the pipeline to its last stage (`ht_stage`). `SGX_DEBUG=novbuf` sends every
draw through the pipeline.

- Cost: the CPU runs every vertex shader. On a Cortex-A8 that limits geometry-heavy scenes,
  but the fill work, the 530's real job, stays on the GPU.
- It needs no new GPU knowledge beyond the object block. That makes it the shortest path to
  correct images.
- Vertex texture fetch is the draw module's too: gallivm samples each vertex unit from the
  texture's linear CPU copy, or a render target's rows, after any render into it has landed
  (`ht_vs_textures`). Without LLVM the draw module's interpreter samples through
  `ht_vs_samples`. With `SGX_DEBUG=novtf` there are no vertex units (`sgx_draw530_vtf`).
  dEQP-GLES2's vertex texture cases all pass. Two carried Mesa patches make gallivm
  sample as GL ES 2.0 says: 0029, the min/mag switch at lod 0.5 for a LINEAR mag
  and a NEAREST_MIPMAP_* min, and 0030, a non-seamless cube's wrap modes.

**B. On the USSE, as a pass of its own (later, if A is too slow).** Run the vertex shader as a
pixel program over a target of one pixel per vertex. The attributes come in as textures or
DMA'd secondary data, and the PBE writes positions and outputs to a buffer. The CPU then
reads it back and bins.
- It needs a GPU-to-CPU sync each draw batch, which serializes the frame.
- It needs fragment-program output wider than one color, which isn't done on this core.

Worth it only if A's measured vertex cost dominates.

**Points and lines** (C, 2026-12-10,
[log](../../log/entries/2026-12-10-0500-sgx530-lines-points.md)). The binner takes only
triangles, so the draw module's last stage turns each point and line into triangles. A
point becomes a square its size wide (`gl_PointSize`, clamped to the size range, or the
rasterizer's). A line becomes a band its width wide across its major axis, moved half a
pixel back along that axis so its first pixel is drawn and its last isn't. The moved end
takes the line's own z and attributes at its new place. The half pixel before the start
keeps the start's attributes rather than extrapolating past them. A color at a vertex
clamps to [0, 1], so a saturated end color extrapolated past it shifted every pixel's color
along the line by up to half a pixel (C).

## Building the parameter buffer

Per frame:
- **Region headers:** `tiles_x * tiles_y * 12` bytes. A 1280x720 target is 80x45 = 3600 tiles,
  about 42 KiB.
- **Streams:** 8 bytes per (object, tile) pair, plus the terminator. A triangle's tile set
  comes from its bounding box, with an edge test per tile for large triangles.
- **Object blocks:** about 12 + 3n + 6 dwords per triangle, with n TSP words per vertex. Each
  triangle is its own block, as in the stock frame. Strips and fans as one block are open
  (see below).
- **The background object:** the clear color or depth via `ISP_BGOBJ` and its block (C:
  the stock background block's layout, O).

Allocation: a growable per-context PB in the general heap, reset each frame. The streams are
the only part whose size depends on the scene. The CPU knows that size before submitting, so
there's no out-of-memory path, unlike the TA's.

## Cost (estimates, not measured)

- **CPU binning:** a few tens of cycles per (triangle, tile) pair for the bounding box and the
  stream append. Small triangles touch one or two 16x16 tiles.
- **CPU vertex shading (option A):** the dominant cost for geometry-heavy scenes, set by the
  draw module's speed on the A8. Desktop composition and UI (quads, text) are light.
- **Memory traffic:** the PB is written once by the CPU, and read once by the ISP and TSP. That
  is about what the TA would have written.
- **Latency:** one 3D job per flush, as now; no TA pass before it.

What I'd measure first: glmark2's simplest scenes and a full-screen textured quad. Those set
the GPU fill rate apart from the CPU's vertex cost.

## What it means for the SGX545

Nothing. The backend is chosen by core:
- the SGX545 keeps the TA path, its microkernel image, its uAPI and its golden;
- the kernel extension is SGX530-only, refused on other cores;
- no shared code path changes behavior. Where the two backends could share the
  per-draw state packing, that sharing is a refactor, checked against the SGX545 test suite
  before it lands.

## Open before (or while) implementing

Known gaps, each a short board test or an observation-only stock capture:
- **Stray pixel words.** Fixed by the end-of-tile DMA (2026-12-01-1000): no stray words in
  render type 0 either (C, 2026-12-01-1600). Pixel programs write o0.
- **Per-vertex TSP data.** Iterated color works (C,
  [2026-12-01-1600](../../log/entries/2026-12-01-1600-sgx530-host-tiling-extension-colour.md)):
  the iterator word, DOUTU's wait bit, and a pixel size of 2. Texture coordinates sample exactly
  once the TSP record layout is right (word 0, the color if b6 of the format, then u and v).
  A textured quad of two triangles is exact and reliable (9 of 9). Frames with a source partly hidden in a tile stalled about a third of the time. Setting
  `ISP_IPFMISC`'s pass start to 15 for host-tiled transfers, as the stock's renders do, brings
  that to about 1 in 24 (C,
  [2026-12-01-2100](../../log/entries/2026-12-01-2100-sgx530-host-tiling-pass-start.md)). Still open:
  that rare stall, an occasional wrong 4x2 block of texels, a textured object over the
  textured background stalls 2 of 5 (a real frame's clear is
  untextured), and an empty stream hangs, so every tile's stream gets at least a zero-area
  object.
- **Longer streams.** Solved (C): several entries per stream, and a link entry pair
  (`0x80000000`, then the byte offset of the next part from the 3D base), also across pages.
- **The object-word bits.** One triangle a block works with `0x44a8ffff` (bits 20-23 are 0xa
  for ISP words A and B, 0xe with C; the low 16 don't matter there). Strips and fans in one block, word 6 and `0x46124612`
  are open; independent triangles cover lines and points too.
- **Multiple render passes in one frame** (a render to texture, then a draw using it): one
  3D job each, ordered by the existing syncs.

## The decision

**Build option A** (Joseph, 2026-12-01): CPU vertex shading through Gallium's draw module, the
host-tiled winsys backend, and the SGX530 transfer extension, all chosen only on the SGX530.
The TA stays parked; what host tiling teaches about it gets written down.

The order:
1. close the gaps above that both paths need: the fragment output convention, per-vertex TSP
   data, longer streams, the object-word bits;
2. the kernel extension;
3. the winsys backend;
4. draw-module integration.

The first target is a glmark2-simple-class scene or a textured quad, with the fill rate
measured against the CPU's vertex cost.

An earlier call (2026-11-30) was to wait for the TA.
