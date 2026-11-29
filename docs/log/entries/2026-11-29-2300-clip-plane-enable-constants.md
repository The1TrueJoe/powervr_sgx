# A clip plane enable uploads the vertex constants

2026-11-29, a CE5300 board (SGX545 rev 1014), our Mesa (x86_64, glvnd), surfaceless EGL,
desktop GL 2.1. Issue #73: `glClipPlane` with `GL_CLIP_PLANE0` enabled didn't clip, until
something like `glLoadIdentity` ran.

**Cause** (found by the reporter). The driver sets `caps.clip_planes = 0`, so st lowers the planes
into the vertex shader (`lower_ucp`). The variant for a new enable adds a `gl_ClipPlane<n>MESA`
state parameter to the program. `NewClipPlaneEnable` dirtied only the shader state, so the
constant buffer bound before, with only the MVP, stayed bound. The plane read as zeros, every
distance was 0, and everything was kept. It happens once per program, for the first plane: after
that the program's parameters carry `_NEW_TRANSFORM`, and the next enable uploads them.

**Change.** Mesa patch 0009: without `clip_planes`, `NewClipPlaneEnable` also dirties the VS, GS
and TES constants. The fix is in st because the plane is one of st's program parameters, and only
st uploads those. The driver would have to lower the planes itself (`caps.clip_planes > 0`, with
`set_clip_state`) to avoid this. It costs one constant upload per enable change. Drivers with
`clip_planes` aren't affected.

**Results.** `mesa/tests/sgx_ucp_enable` runs the reporter's sequence with fixed function and with
a GLSL 1.20 program that writes `gl_ClipVertex`, without touching the matrices between steps:

| | fixed function | GLSL |
|---|---|---|
| dev fdc758b8 | 7/9 (steps 2 and 3 draw everything) | 7/9 |
| this change | 9/9, 3 runs | 9/9, 3 runs |

Other tests, dev against this change:

- piglit's clipping tests (137 tests, 1,433 results with subtests): the same results.
- `fixed-clip-enables`, 20 runs each: 4 pass on dev, 10 here. It is still flaky, so the stale state
  it hits (plane 2 when the enables go from 0, 1, 4, 5 to 0-3) is another bug.

PR #69 (eight planes in the TA) keeps `caps.clip_planes = 0`, so st still lowers the planes. With
#69 alone, `sgx_ucp_enable` fails the same 4 steps as dev. With #69 and this patch it passes
18 of 18, and #69's `sgx_ucp` gives the same results with and without the patch.
