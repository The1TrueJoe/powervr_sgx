# No format is a render target in a volume

**2026-12-15, SGX545 Mesa driver; GTA 3 under Wine, #395.**

## Why

GTA 3 (the Windows build, d3d8 through Wine's wined3d) quit at startup:
`d3d8_CreateDevice` failed with D3DERR_INVALIDCALL because its 640x480
B5G6R5 back buffer "cannot be used for render targets".

At startup wined3d checks each format as an FBO color attachment on every GL
texture type. B5G6R5 passed on all of them except 3D. There, our
`is_format_supported()` refused B5G6R5 (since 829e7681, 12-09), and wined3d's
fallback format, GL_RGB8, passed. When a format needs its fallback on one
texture type but not the others, wined3d clears that format's render-target
caps everywhere ("needs different render target formats for different
resource types"). With llvmpipe the game runs.

The B5G6R5 refusal was right, but the 3D answer for every other format was
wrong. No volume is a render target: `sgx_resource_target()` refuses every one,
and a draw into it is skipped (TEX.md section 14). Yet `is_format_supported()`
still said yes for RGBA8, RGBX8 and the rest.

## What changed

While volumes are on (`sgx_tex3d()`), `is_format_supported()` refuses
PIPE_BIND_RENDER_TARGET on PIPE_TEXTURE_3D for every format. A 3D attachment
is now GL_FRAMEBUFFER_UNSUPPORTED, where before a draw into it did nothing.
wined3d's check then fails on 3D for both formats, and B5G6R5 keeps its
render-target caps on 2D. With `SGX_DEBUG=notex3d` a 3D texture is a 2D one
again, and B5G6R5 renders into it too.
