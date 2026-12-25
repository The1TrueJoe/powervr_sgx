# scangrab

Capture what the display is showing by reading the current scanout
framebuffer through raw DRM ioctls. Only libc is needed; the binary is
cross-built statically for the A31 board (`build-armhf.sh`, output under
`build/scangrab/`).

The A31 tablet's (F9X) scanout buffers are sun4i dumb buffers: XRGB8888, pitch
8192, 2048x1536. The CRTC's fb_id changes on every page flip, so a tight
grab loop shows which buffer each frame is scanned from and where the
drawn content sits inside each one.

## Usage

    scangrab [-D /dev/dri/card1] [-n COUNT] [-i INTERVAL_MS] [-s SCALE] -o OUTDIR
    scangrab --selftest
    scangrab -P [-D /dev/dri/card1] [-s SCALE] -o OUTDIR

- `-D CARD` DRM card to read (default `/dev/dri/card1`).
- `-n COUNT` number of grabs (default 1).
- `-i INTERVAL_MS` milliseconds between grabs; `0` (default) grabs as
  fast as possible, which is how you catch page flips.
- `-s SCALE` downscale factor, nearest neighbor (default 4: a 2048x1536
  frame becomes 512x384).
- `-o OUTDIR` output directory (created if missing; its parent must exist).
- `-P` once, every plane that has a framebuffer: `OUTDIR/planes.txt` (plane,
  CRTC, fb, the fb's size, type 0 overlay / 1 primary / 2 cursor, zpos and the
  CRTC rectangle) and `OUTDIR/plane_ID_fbID.ppm` each, downscaled by `-s`.
  What the panel shows is the planes stacked by zpos at their rectangles
  (a compositor that puts a window on an overlay plane).

GEM handles (`DRM_IOCTL_MODE_GETFB2`, falling back to the legacy
`DRM_IOCTL_MODE_GETFB`) need root or DRM master. Without it, or when the
active framebuffer belongs to the kernel itself (e.g. an fbdev
emulation's boot framebuffer, which some kernels answer with no usable
handle), scangrab exits with a clear error.

All grabs are kept in memory until the end, so the disk writes do not
disturb the timing. COUNT x scaled frame size must stay under 64 MiB
(about 109 grabs at the default scale); above that scangrab refuses to
run.

## Output

- `OUTDIR/grab_NNNN_fbID.ppm` — one P6 PPM per grab (RGB, the unused
  XRGBA byte dropped), downscaled by `-s`.
- `OUTDIR/grabs.txt` — one line per grab: index, monotonic time in ms,
  fb_id, the grab's duration in µs, and the bounding box (minx, miny,
  maxx, maxy) of the pixels that differ from the frame's corner pixel,
  taken as the background color. The box is in **full-resolution
  pixels** (2048x1536 space): it is computed on the downscaled copy and
  reported as scaled x `-s`, so its coordinates are multiples of the
  scale. `-1 -1 -1 -1` means every pixel matched the corner pixel.

These bounding boxes show whether the image jumps up and down between
buffers.

## Speed

The scanout dumb buffer is write-combined/uncached: every CPU read of
it is a slow bus transaction. A grab therefore reads **only the pixels
the nearest downscale samples**, one whole 32-bit word each — at `-s 4`
that is 512x384 = 196,608 word reads per grab, about 17x fewer pixel
reads than a full-resolution pass (3,342,336 pixels, each read as up to
three bytes), and never touches the full frame. The bbox comes off the
downscaled copy in memory. The `dur_us` column of grabs.txt shows the
rate; the target is under 20 ms per grab at `-s 4` on a Cortex-A7.

Scangrab prints one line per distinct fb_id: how many grabs, and the
mean and range (min-max) of the bbox's miny and maxy over the grabs of
that fb; empty boxes are counted, not averaged.

## Build

    mesa/tests/scangrab/build-armhf.sh

Cross-builds with `$REPO/mesa/cross/zigcc cc arm-linux-musleabihf
-mcpu=cortex_a8 -O2`, statically linked against zig's musl, with the
armhf install's libdrm headers staged as `<drm/drm.h>` includes under
`build/scangrab/include/drm/`. Also builds a native x86_64 binary
(`build/scangrab/scangrab-native`) for the host-side tests.

## Selftest

`scangrab --selftest` exercises the bbox and downscale code on a
synthetic in-memory frame (a 2048x1536 background with a rectangle at a
known spot) and checks the boxes and sampled pixels exactly. It needs no
DRM card; it must pass natively and under `qemu-arm`.