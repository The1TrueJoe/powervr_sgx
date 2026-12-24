# gma500 patches for the Cedarview SGX

The GMA3600/3650 GPU of the Atom D2000/N2000 (Cedarview) is a PowerVR SGX545
behind the display engine's PCI function and register BAR, which mainline
`gma500` drives. These patches against mainline publish the SGX as an
auxiliary device, `gma500_gfx.sgx`, for powervr_sgx (`CONFIG_DRM_POWERVR_SGX_GMA500`).

- `0001`: the auxiliary device, the interrupt hand-over, and gma500 keeping its
  hands off the SGX's registers while it has another owner.
- `0002`: PRIME export of gma500's GEM objects, so Mesa (kmsro) can render into
  scanout buffers allocated on the display device. gma500 had no PRIME at all.
- `0003`: the graphics power island gets 10 ms to come up instead of 50 us, which
  stops a "GPU: power management timed out" at every Cedarview boot.
- `0004`: a pipe that doesn't start after a DPMS on gets enabled once more.
- `0005`: memory self-refresh is left off with a single pipe. With it on, the
  LVDS panel goes black (backlight on, pipe B's FIFO underruns) on an Atom
  N2600 and a D2500 laptop.
- `0008`: a page flip waits for the SGX's write fences on the new framebuffer,
  so a frame the GPU is still drawing isn't scanned out (tiles in GNOME's
  animations, #334).
- `0009`: a flipped-out framebuffer stays pinned until the flip's vblank. It
  was unpinned while still being scanned out, which showed as a black band
  from a scanline down under direct scanout (#335). A flip with the pipe off
  completes at once.
- `0010`: the LVDS panel fitter honors the connector's "scaling mode" property,
  with "Full aspect" the default as in i915. A 640x480 mode on a 1024x600 panel
  is pillarboxed to 800x600; it used to fill the width and run off the bottom
  (#397). The fitter's mode field picks the scaling, as on Oaktrail, without
  the older fitter's auto scale bits, so "Full" can stretch to fill.

`pending/` holds patches that aren't applied yet (`0006`, the page-flip event fix, until it has run on Cedarview hardware).

They are written to go to the gma500 maintainers as they are. Before sending,
the author adds a `Signed-off-by:`.

On hardware: `0001` is proven on an Atom N2600 (the auxiliary device appears,
powervr_sgx binds and identifies the core). `0002` hung its first importer (X's front buffer, canteroman's kit v3.4): the PRIME helpers call pin with the reservation lock held and pin took it again. Its importers also couldn't mmap a dumb buffer, which has no fake offset until MAP_DUMB, so export creates one. Both fixed, not yet run on hardware. CI builds both
(the `cedarview` and Debian package jobs).

`0100` adds optional MSVDX H.264 decoding, built with `CONFIG_DRM_GMA500_MSVDX=y` and disabled unless `msvdx=1`. See [docs/MSVDX.md](../../docs/MSVDX.md) for the interface and companion userspace. Firmware is obtained separately; no binary is included.

`0101`, on top of it, names the firmware's full path and [docs/VIDEO.md](../../docs/VIDEO.md)
once when the image is missing, instead of only the firmware loader's error -2. It points
at this project's page, so it stays downstream: it is not for the gma500 maintainers.

Our Debian kernel packages (`deb.fragment`) build the host in, `CONFIG_DRM_GMA500_MSVDX=y`.
It stays off unless the kernel command line has `gma500_gfx.msvdx=1`: until then
`cdv_msvdx_register()` returns before it maps a register or registers `/dev/cedar-msvdx`,
the host takes no interrupt at all (it polls), and only a picture written to that device
requests the firmware. The test kernel (`cedarview-kernel.sh`) leaves it out.
