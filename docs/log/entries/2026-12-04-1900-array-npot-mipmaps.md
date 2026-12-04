# 2D array mipmaps: the level is picked in the program

**2026-12-04, Clover Trail tablet (SGX545, Debian 13 i386, kernel 7.3.4 `#7`), open
microkernel, our Mesa over #195 (`cmp-195-on-dev`, `3f6c35b7`), surfaceless EGL.**

A 2D array's layers are separate 2D textures at a layer stride: T3's depth field is 0, so
the sampler has no chain to walk across the levels (which are chains of their own). A
mipmapped array therefore samples level 0 at every LOD, POT or NPOT. In dEQP-GLES3
`basic_teximage3d.rgba8_2d_array` the 28x22 layer-0 level-1 image is the 57x44 level-0
gradient; the POT `texture.filtering.2d_array.combinations.nearest_mipmap_*` cases fail the
same way. This was the open "2D arrays' NPOT mipmaps" of the NPOT-mipmap entry.

**The driver:** `sgx_tex_level_select` now accepts non-planar 2D arrays, so #195's
program-side level pick (`npot_levels`) applies. Its level table addresses layer 0;
`npot_state` adds the layer's stride (the `SGX_K_TEXSTATE + 8` word) to each level's T2.
When the layer varies inside a quad, the four layers are sampled and each pixel keeps its
own, as `lower_tex_array` does at level 0. Vertex samples stay on the old path: building
the fragment-style state there crashes the compiler, and a mipmapped array sampled from a
vertex shader was already failing.

**Tests:**
- `sgx_texarray` case 16, an NPOT 57x44 array with six levels, `textureLod` at levels 0,
  2 and 3 on layers 2 and 4: 0 of 42 checks fail on both builds, 2 fail on the base.
- dEQP-GLES3 `basic_teximage3d.*_2d_array` (49): 0 -> 21 pass, 21 Fail->Pass, 0
  Pass->Fail; the fixed ones are the 8-bit texel formats.
- dEQP-GLES3 `functional.texture.*` with `2d_array` (690): 282 -> 338 pass, 56 Fail->Pass,
  0 Pass->Fail (the fixed ones include the POT `filtering.2d_array` mip pairs).
- dEQP-GLES2 `functional.texture.*` (807): 626/50/131 both sides, no case changes.
- The 93 NPOT cases of #195 (same flags): base 34/59, this branch **55/38** — 21 Fail->Pass, 0 Pass->Fail.

Open (all fail at layer 0, level 0, so not the sampler's level pick):
- planar 32-bit arrays (RG32/RGBA32, RGB9E5, R11G11B10F, RGB10_A2): the compiler reads a
  channel from a plane at `sgx_tex_plane_stride`, but an array's layers are laid out as
  chains (`sgx_tex_offset`); `sgx_tex_size` has no `array_size` factor for those formats.
- 16-bit integer and RGB565 arrays: `sgx_tex_format` has no sampler format for
  `R16I`/`R16UI` and RGB565 arrives with R and B exchanged.
- `R32F`/`R32I`/`R32UI`/`R16F` arrays pass level 0 and fail level 1: the single-plane
  strided formats can take the same program-side pick once their pitch is carried.
