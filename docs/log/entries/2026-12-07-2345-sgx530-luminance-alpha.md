# SGX530: A8, L8 and LA88

**2026-12-07, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-12-07-2330](2026-12-07-2330-sgx530-mipmaps.md).

A8, L8 and LA88 were the biggest class of texture failures left: 115 `texture.*` cases with
those formats in their name, 1 passing. The draw refused them, since the SGX545's T1 codes
(0x19-0x1b) read as other formats on this core and past the texture
([2026-12-07-1400](2026-12-07-1400-sgx530-texture-samples.md)).

## The T1 codes (C)

`fmt530` is new. It draws an 8x8 A8, L8 or LA88 texture over 8x8 pixels with NEAREST, the
texel bytes 4i + 1 (and 255 - 4i for LA88's alpha), and prints what comes back. A probe
build set every T1 code from 0 to 31, with T0 b30 off and on, for the three formats.

None of the 192 returns GL's channels for any of them:
- with b30 set, codes 19-22 read an 8-bit texel as (x, x, x, x);
- with b30 set, code 7 (and 30) reads a 16-bit texel as (lo, hi, lo, hi);
- without b30, 19-22 put the byte in blue alone, and 7-11 read 16-bit texels with the
  bytes in other places;
- 23-27, the SGX545's numbers among them, read constants or what's next to the texture.

So A8 as (A, A, A, A), L8 as (L, L, L, L) and LA88 as (L, A, L, A) are what the TPU offers.
Each needs a swizzle in the program, and this core's programs don't take a sampler view's
swizzle yet (the SGX545's are `sgx_fs_for` variants).

## The change (C)

The driver reports A8, L8 and LA88 unsampleable on a host-tiled core
(`sgx_is_format_supported`). st then keeps GL's ALPHA, LUMINANCE and LUMINANCE_ALPHA
textures as RGBA8888, the texels expanded on upload: (0, 0, 0, A), (L, L, L, 1) and
(L, L, L, A). They read right with no swizzle, and filter and mipmap as RGBA8888 does. They
take four (or two) times the memory; the T1 codes above with a program swizzle would save
it.

## Results (C)

`fmt530`: 64 of 64 pixels exact for A8, L8 and LA88. `mip530`, `cube530` and `tex530`
stayed at 0.

dEQP-GLES2, the same runner as 2026-12-05-0300, dev's libraries and these in the same run:

| | Pass, dev | Pass |
|---|---|---|
| `texture.filtering` (248) | 156 | **180** |
| `texture.format` (36) | 17 | **26** |
| `texture.mipmap` (112) | 70 | **87** |
| `texture.size` (74) | 50 | **69** |
| `texture.specification` (192) | 75 | **131** |
| `texture.wrap` (15) | 12 | **15** |
| `texture.*` (807) | 415 | **543** |
| A8, L8 and LA88 cases (115) | 1 | **91** |

No texture case that passed with dev's libraries fails now. One case passed after a reset,
`mipmap.cube.generate.rgba4444_fastest` (an RGBA4444 cube; nothing here changes it). It
didn't reset in three more runs of `mipmap.cube`, `format` and `size.cube`.

Nothing else moved:
- `fbo` is 446 Pass, case for case the same as dev's;
- the `shaders` list is 1,961, case for case the same as dev's;
- `color_clear` stayed at 19, `depth_stencil_clear` at 11 and `rasterization` at 36;
- `fragment_ops` stayed at 1,920 Pass and one after the rare reset (the same blend case as
  2026-12-07-1200).

## What's still failing among them

The A8, L8 and LA88 cases left are the same cube cases RGBA8888 fails:
- cube filtering without mipmaps (16);
- NPOT cubes (3);
- `teximage2d_align` (4) and one 2048x2048 L8 mipmap, which doesn't fit the texture heap.
