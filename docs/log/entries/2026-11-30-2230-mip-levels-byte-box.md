# Mip levels from a 2x2 byte box

2026-11-30, a CE5300 board (SGX545), our Mesa (x86_64, glvnd), surfaceless EGL, desktop GL 2.1.
Issue #131 (Cedarview, N2600): `sgx_blit_gpu` handles only level 0, so `glGenerateMipmap`
builds every lower level with `sgx_blit_cpu`'s bilinear path. That path calls
`util_format_unpack_rgba` four times for each destination texel. SuperTuxKart spends 12-20 s of
its loading time there. danilolc designed and measured the change.

**Change.** When a blit builds a mip level, each byte becomes the average of its 2x2 block, with
exact halves rounded to even. This applies only when the source and destination share a format
whose channels are all 8-bit UNORM and linear, the destination is exactly half the source on
both axes, and the blit is unmirrored, linear and covers all of RGBA. Everything else takes the
existing path: sRGB, odd sizes, 2x1 to 1x1, other formats, scissor and blend.

**Results.** `mesa/tests/sgx_mipbox` fills a texture with random texels, generates its mipmaps,
and reads every level back with `glGetTexImage`:

| | cases | bytes off on the 2:1 levels | 512x512 BGRA upload + mips | RGBA |
|---|---|---|---|---|
| dev 0fb638d0 | 3/8 | ~8% (by 1) | 67.0 ms | 63.1 ms |
| this change | 8/8 | 0 | 18.5 ms | 14.5 ms |

- sRGB levels still take the float path and stay within 1 of the box of the decoded texels.
- Luminance formats aren't render targets, so st/mesa builds their levels itself.
- These give the same results on dev and with the change:
  - piglit's mipmap selection, 243 tests: 189 pass, 7 fail (`glsl-fs-texture2d-mipmap-const-bias-*`, failing on dev too), 45 skip, 2 missing.
  - dEQP-GLES2 `texture.mipmap.*generate*` plus `texture.mipmap.2d.basic`: 72/72.
- A Minecraft session on X (glamor) with this change and #137: no GPU hangs, no kernel messages.
