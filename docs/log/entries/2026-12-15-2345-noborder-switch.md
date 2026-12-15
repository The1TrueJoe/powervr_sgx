# SGX_DEBUG=noborder

**2026-12-15, SGX545 and SGX530 Mesa driver; Doom 3 regression report in #72.**

## Why

A tester's Doom 3 (dhewm3, ARB2 renderer) went from about 30 FPS on the
2026-11-18 build to 13-20 FPS now, and its stats show the GPU is the limit.
Since then, `lower_border` (12-07) puts CLAMP_TO_BORDER's border color in the
fragment program. dhewm3 samples every light's projection and falloff images
with CLAMP_TO_BORDER, border 0, so each lit pixel of each interaction pass runs
it. No switch turned it off, so the tester couldn't measure it.

## What changed

`SGX_DEBUG=noborder` skips the border variant bits, so CLAMP_TO_BORDER clamps
to the edge in the texture unit, as 0.2.4 and earlier did. The default doesn't
change.
