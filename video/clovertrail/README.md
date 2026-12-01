<!-- SPDX-License-Identifier: MIT -->
# Clover Trail MSVDX VA-API driver

VA-API decoder for the MSVDX of Intel Clover Trail (Atom Z2760), on top of the
`msvdx` DRM render node ([`drm/msvdx/`](../../drm/msvdx/)). It is a port of
AOSP `psb_video`'s H.264 decoder (`pnw_*`, MIT) to libva 2.x, with its own
backend replacing the old "psb" DRM driver.

H.264 8-bit progressive, baseline/main/high, up to 1920x1088, decoded on the
hardware bit-exactly against software. Frames can be downloaded, or exported as
dma-buf planes (R8 + GR88) and imported by GL in place. Hardware facts,
provenance and measurements: [docs/MSVDX-CLOVERTRAIL.md](../../docs/MSVDX-CLOVERTRAIL.md).

## Sources

`src/` and most headers come from AOSP `hardware/intel/img/psb_video` at commit
`da9cacb46d93adf85f65d28172f8321a9c9d832f` (MIT), with their notices intact.
`msvdx-sources.lock.json` has the URL and SHA-256 of every upstream file.
Changes are marked `PORT:` in the files. The files written for this port are
listed in the doc page; `include/psb_drm.h` is ours (no ioctl of the old driver
is issued).

## Build

```
sudo apt install build-essential pkg-config libva-dev libdrm-dev
make                 # pvr_drv_video.so, host architecture
make cc32            # every unit compiled as i386, no link (CI check)
```

The tablet is i386: build there, against its own libva and libdrm, and point
libva at the result. A 64-bit build compiles and links but will not be loaded
by the tablet's 32-bit libva.

```
LIBVA_DRIVER_NAME=pvr LIBVA_DRIVERS_PATH=/path/to/video/clovertrail \
  ffmpeg -hwaccel vaapi -i file.mp4 -f null -
```

`vainfo` works without root (the device is opened lazily, on the first buffer).

## Firmware and module

Neither is built here: the firmware is the vendor's signed image and stays out
of the repository (path, size and hash in the doc page), and the module is
`drm/msvdx/`. Load order is `powervr_sgx` first, then `msvdx`; the node is
found by driver name, not by number.

## Tests

```
tests/verify-bit-exact.sh FILE [FRAMES]   # hardware vs software framemd5
tests/bench-null.sh FILE [FRAMES]         # -f null throughput, 3 runs
make probe                                # root backend: one empty decode
```

The tests of this port were run on an ElitePad 900 with every measurement
serialized behind `flock /root/.bench.lock`; the numbers in the doc page come
from those runs.
