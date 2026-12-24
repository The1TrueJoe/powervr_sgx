# SGX530: a pass start per transfer for iterated tiles works, and isn't worth it

**2026-12-04, the OMAP3630 test board, RAM only. Released clean. Not merged.** It follows
[2026-12-03-2355](2026-12-03-2355-sgx530-rare-stall-now.md).

## What was built (C)

Branch `wip/sgx530-iter-pass-start` (695093cb, pushed, no PR):
- the SGX530 transfer extension takes `DRM_POWERVR_SGX_EXT_SGX530_TRANSFER_ITERATED` (bit 1,
  with `HOST_TILED` only), reported by `DRM_POWERVR_SGX_CAP_SGX530_ITERATED`;
- with the flag, the kernel writes `ISP_IPFMISC` pass start 0 rather than 15;
- Mesa sets it on each transfer (part of 16 tiles) whose tiles hold an iterated triangle,
  and flat-only parts keep 15.

`docs/uapi/check.sh` (header, tables and checker test) passes. The kernel change is
SGX530-only.

## Board (C)

The modules came from that branch's `powervr-sgx-omap3630` run. The 64x64 Gouraud set at pass
start 15 is 24 of 30 from the 2026-12-03-2300 batch; the rest of the "flag off" column used
`SGX_HT_NOITER`, a temporary switch on the same modules:

| target and scenes | flag off (15 everywhere) | flag on |
|---|---|---|
| 64x64 gouraud, gquad, gmix | 24 of 30; 13 of 15 | **29 of 30**; **15 of 15** |
| 64x64 flat, 10 runs | | 90 of 90 (unchanged: no iterated part) |
| 320x240 flat, 5 runs | | 44 of 45 |
| **320x240 gouraud, gquad, gmix** (5 each) | **9 of 15** | **1 of 15** (26 resets) |

At 64x64 the flag ends gmix's wrong block. At 320x240 the blended triangles span many
tiles, where they partly hide the clear object. Pass start 0 brings back the stall it
causes for objects partly hiding each other (2026-12-03-2345), and those parts are now
iterated ones too. The trade is the one a global pass start made, confined to iterated
tiles. Over both sizes it's worse, so it isn't proposed.

## The rare stall: one more register (C)

`EVENT_PIXEL_PDS_INFO` through the transfer's word 11 (the SGX530 default 0x100ffe): PNS off
(0x100bfe), and USE pipeline 1 or 2 (0x100dfe, 0x100efe). Every one stalls every frame, flat
or grid (0 of 20 and 0-2 of 16). The default stays. At the default, in the same session, the
grid was 20 of 20 with 9 resets.

## Where it stands

- **gmix:** right at 64x64 only with pass start 0 for its tiles, which breaks bigger blended
  frames. It needs another lever than the pass start.
- **The rare stall:** in small objects sharing 4x4 blocks. Every register lead logged so far
  is ruled out. The recovery keeps frames right.
