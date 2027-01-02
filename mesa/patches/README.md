# Mesa patches

`mesa/build.sh` applies every `*.patch` here in name order, then
`local/`. Each patch is one Mesa commit; its description is at the top.

| Patch | Change |
|---|---|
| 0001 | gallium: add the sgx driver for the PowerVR SGX545 |
| 0002 | sgx: the SGX545 ISA trees and sgx-asm/sgx-disasm (`-Dtools=sgx`) |
| 0003 | isaspec: `<param>`s on derived fields of bitset type, and override fields |
| 0004 | kmsro, dril, loader: sgx as a render-only GPU |
| 0005 | mesa: texture swizzle parameters in an ES2 context when the driver swizzles (not for upstream) |
| 0006 | nir: let a driver keep its varyings where the GLSL linker put them |
| 0006 | sgx: build src/sgx for the gallium driver |
| 0007 | glsl: a default precision for sampler2DShadow under GL_EXT_shadow_samplers in GLSL ES 1.00 |
| 0008 | drirc: force_glsl_extensions_warn for ioquake3 and OpenArena |
| 0009 | st/mesa: a clip plane enable uploads the constants when st lowers the planes |
| 0010 | mesa: R11F_G11F_B10F is color-renderable in GLES only with EXT_color_buffer_float |
| 0010 | st/mesa: combine a depth-only and a stencil-only attachment into one Z24S8 |
| 0011 | draw: forget a deleted vertex shader's tokens in the TGSI machine |
| 0011 | mesa: GL_EXT_debug_marker, the three calls as no-ops |
| 0012 | st/mesa: an ES varying limit above the driver's |
| 0013 | mesa/fbobject: check a texture attachment's real target in the format query |
| 0014 | glx/dri3: invalidate the depth and stencil buffers at a swap, as EGL does |
| 0015 | st/mesa: record the program's GLSL version in shader_info, so a driver can run older GLSL's integers as floats |
| 0016 | glsl: a flat packed varying takes the widest precision of what it holds |
| 0017 | glsl: mark a flat packed varying that carries a float bit pattern |
| 0018 | mesa/fbobject: let depth_stencil_combine satisfy the ES3 "same image" rule |
| 0019 | gallivm: report a JIT module MCJIT couldn't link (it runs the code unrelocated) |
| 0019 | st/mesa: a depth texture's border color goes out as its depth, unswizzled, where st swizzles borders |
| 0020 | st/mesa: EXT_frag_depth, OES_texture_border_clamp and OES_depth_texture from the driver, not dummy_true |
| 0021 | st/mesa: the edge flag's output base counts a point size added late |
| 0022 | st/mesa: a texture whose type asks for a renderable format may be sampled only |
| 0023 | st/mesa: EXT_color_buffer_float only with its float formats multisampled |
| 0024 | mesa/fbobject: GL_FRAMEBUFFER_UNSUPPORTED for a float attachment only where no extension makes it renderable |
| 0025 | mesa: glClearBufferfv reports a bad buffer or draw buffer before an incomplete framebuffer |
| 0026 | gallivm: fail loudly (name the op, abort) on a NIR ALU op it has no code for |
| 0026 | mesa: no counter bits for SAMPLES_PASSED when the driver cannot count (the SGX544's boolean occlusion queries) |
| 0027 | gallivm: fmad, an fmul then an fadd |
| 0027 | st/mesa: render targets smaller than the largest texture (`max_render_target_size`) |
| 0028 | gallivm: a no-integer shader's bcsel becomes an fcsel, which its own rules turn back into a select, not an flrp it has no code for |
| 0028 | st/mesa, glsl: varyings unpacked beside transform feedback for a driver with few texture indirections, up to its `max_unpacked_varyings` slots |
| 0029 | gallivm: a sampler bit for c = 0.5, the min/mag switch-over GL ES 2.0 requires (the SGX530's vertex textures) |
| 0030 | gallivm: a non-seamless cube map keeps its wrap modes |
| 0031 | mesa: GL_EXT_separate_depth_stencil where st combines a depth-only and a stencil-only attachment (depth_stencil_combine) |
| 0032 | vbo: the index min/max of a client-array draw in SSE2 (32-bit indices without SSE4.1, and 16-bit) |
| 0033 | mesa: look up the texenv program only when its texture inputs change (not on every texture bind) |

## Why 0013 is core and not the driver's

The driver can store RGB565 in 2D and array render targets but not in a
volume's layer. `is_format_supported` refuses B5G6R5 as a render target
for `PIPE_TEXTURE_3D`, but framebuffer completeness
(`do_validate_attachment` in `fbobject.c`) asks about `PIPE_TEXTURE_2D`
whatever the attached texture's target. A GL_RGB565 volume is sampled as
B5G6R5, so its layer was reported complete and the draw failed. The
driver could only avoid that by refusing B5G6R5 for every use of a
volume, which stores GL_RGB565 volumes at four bytes a texel and still
reports their layers complete.
