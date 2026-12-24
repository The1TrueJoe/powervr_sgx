# rasterpos@glsl_vs_uniforms: the draw module ran a deleted shader

**2026-12-07, a CE5300 board.** Issue #101. Follows the open question in
[2026-11-27-2100](2026-11-27-2100-msaa4-discard-depth-plane.md).

piglit's `rasterpos@glsl_vs_uniforms` passed or failed depending only on the size of
`struct sgx_pipe_shader`. The cause is in Mesa's draw module, not the sgx driver.

glRasterPos with a vertex shader runs the shader on the CPU in st's draw module. Without LLVM,
that's the TGSI interpreter, and one exec machine is shared by every vertex shader.
`vs_exec_prepare` binds a shader only when `machine->Tokens` differs from the shader's tokens.
`vs_exec_delete` freed the tokens but left `machine->Tokens` pointing at them. So when the next
shader's tokens were allocated at the same address, the machine kept running the deleted
shader. Whether malloc reuses that address depends on the heap's layout, so any change in the
size of a driver allocation could flip the result.

In this test, `glsl_vs` (its values as immediates, 11 outputs) runs just before
`glsl_vs_uniforms` (uniforms, plus a fog output: 12 outputs). When the second one wasn't bound,
the old program wrote its outputs into the new shader's output layout, one slot early from the
fog slot on. Every texcoord read the next one's value, and texcoord7 read a slot nothing wrote.
That's the "one vec4 late" from 2026-11-27.

The fix, `mesa/patches/0011`: clear `machine->Tokens` when the bound shader is deleted, as
`draw_gs.c` already does for geometry shaders. Upstream Mesa main still has the bug. It's also
why `rasterpos@glsl_vs_uniforms` is on etnaviv's flakes list.

## Board

`rasterpos`, 3 runs each, dev 44f883b4. "pad" adds 128 bytes at the end of
`struct sgx_pipe_shader`. "probe" is dev with a print in `vs_exec_prepare` on every bind.

| Mesa | glsl_vs_uniforms | draw shader binds |
|---|---|---|
| dev | fail, 3 of 3 | |
| dev + pad | fail, 3 of 3 | |
| probe | fail, 3 of 3 | 2 (arb_vp, glsl_vs) |
| probe + pad | pass, 3 of 3 | 3 |
| this change | pass, 3 of 3 | |
| this change + pad | pass, 3 of 3 | |

The probe shows the mechanism. In the failing runs `glsl_vs_uniforms` is never bound. With
the padding, it is, and it passes. The other subtests are the same in every run:
`fixed_func`, `arb_vp` and `glsl_vs` pass, and 10 skip. With this change the whole `rasterpos` test passes.
