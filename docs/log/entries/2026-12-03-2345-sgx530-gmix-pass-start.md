# SGX530: gmix and the ISP pass start: any value but 15 cures it, and stalls everything else

**2026-12-03, the OMAP3630 test board, RAM only. Released clean. No code change.** It follows
[2026-12-03-2330](2026-12-03-2330-sgx530-gmix-narrowed.md).

These are the register leads from that entry, through the kernel's bring-up parameters, one
setting per module load. `probe_xfer=5,v` replaces the transfer's `ISP_IPFMISC` (pass start in
b16-19; the host-tiled transfer writes 15). `probe_init` writes an init register.

## A first batch (C)

gmix 15 runs, then each flat scene once:

| setting | gmix | flat |
|---|---|---|
| (none) | 5 of 15 | 9 of 9 |
| pass start 0 | **15 of 15** | 8 of 9 |
| pass start 7 | **15 of 15**, no reset | 8 of 9 |
| pass start 14 | **15 of 15** | 7 of 9 |
| `USE_CTRL` (0xa00) 0x7c000, the stock's instruction limit | 6 of 15 | 9 of 9 |
| `CACHE_CTRL` (0x804) 0x1000ffff (the stock's) or 0x0000ffff | 0 of 10 | 0-1 of 18: every frame stalls |

## The pass start, measured (C)

| pass start | 64x64 flat, 10 runs | 64x64 gouraud/gquad/gmix, 10 runs | 320x240 flat, 5 runs |
|---|---|---|---|
| 15 (now) | 90 of 90 (#178) | 24 of 30 | 90 of 90 (#178, 10 runs) |
| 0 | 82 of 90, 39 resets | **30 of 30** | 16 of 45, 101 resets |
| 7 | 81 of 90, 32 resets | 28 of 30 | 18 of 45, 91 resets |
| 14 | 81 of 90, 39 resets | 29 of 30 | 18 of 45, 98 resets |

Any pass start but 15 ends gmix's wrong block. It also brings back stalls in flat frames:
- `many` and `ties` at 64x64;
- every scene at 320x240.

So 15 stays. A frame with an iterated triangle could take another pass start, but the
transfer extension has no field for it. That would be a UAPI addition to
`drm_powervr_sgx_ext_sgx530_transfer`, and is left for a decision. Even then, a frame that
mixes iterated triangles with flat partial cover at larger sizes would likely trade gmix's
block for the flat stalls.

`USE_CTRL`'s instruction limit doesn't change gmix. `CACHE_CTRL` breaks every frame, as it
did in November.

## Still open

- gmix: a per-frame pass start (UAPI) is the one lead that moves it.
- The rare stall (next).
