<!-- SPDX-License-Identifier: MIT -->
# Clover Trail MSVDX host and video stack

The MSVDX decoder of Clover Trail (Atom Z2760, HP ElitePad 900) sits in the
graphics PCI function `00:02.0` at `BAR0 + 0x90000` (16 KiB), next to the
SGX545 that `powervr_sgx` drives. Nothing here touches that driver: the
decoder has its own window, its own MMU, its own storage and its own bit in
the display interrupt latch.

Three pieces:

| Piece | Where | What it is |
|---|---|---|
| `msvdx.ko` | [`drm/msvdx/`](../drm/msvdx/) | GPL-2.0-only DRM module with a render node: powers the video island, has the SCU start the firmware, owns the decoder MMU and RENDEC, takes the decoder interrupt. |
| VA-API driver | [`video/clovertrail/`](../video/clovertrail/) | AOSP `psb_video`'s H.264 decoder (MIT), ported to libva 2.x on top of that node. |
| mpv patch | [`video/patches/mpv/`](../video/patches/mpv/) | Presentation only: GR88 chroma on GL 2.1/GLES 2. |

Zero copy into GL uses the R8/GR88 plane sampling in
[PR #30](https://github.com/The1TrueJoe/powervr_sgx/pull/30): the VA driver
exports the decoded NV12 as dma-buf planes and mpv imports them in place.

## Source provenance

**`msvdx.ko`** was written for this port, from scratch, in GPL-2.0-only C. No
vendor source, binary or decompiler output is copied into it. The facts it
depends on were learned by watching how the Windows driver behaves on this
tablet (register writes after a cold boot, the ACPI call the IPC driver makes,
the interrupt that arrives) and then confirmed on the hardware: the block's
identity and clock registers, the firmware signature appearing, H.264 frames
decoding bit-exactly against software, the interrupt being delivered. The
register map, the sequence and the way each was established are written down in
this page and in the module's own comments; see "Start-up" below. Public
sources used while writing it are the GPL `gma500` display code (the VDC
interrupt registers, `psb_drv.h`) and the AOSP register headers below (message
ids and offsets). Where a fact could not be confirmed on the hardware it is not
relied on.

**`video/clovertrail/`** is a port of AOSP `hardware/intel/img/psb_video`
(MIT) at commit `da9cacb46d93adf85f65d28172f8321a9c9d832f`
(`codeaurora-unofficial/platform-hardware_intel-img-psb_video`, Jan 2015; the
same source tree the Cedarview work in `video/` uses, at a different commit).
Intel's and Imagination's notices stay in every file that carries them, and
`video/clovertrail/msvdx-sources.lock.json` records the URL and SHA-256 of each
upstream file. Files added for the port, written here:

- `winsys/vxdk.c` — the backend over `msvdx.ko` (GEM BOs, submit, wait, dma-buf).
- `winsys/vxdu.c`, `winsys/vxdu.h` — the root `/dev/mem` backend used during
  bring-up and by the register probes.
- `winsys/psb_ws_vxdu.c`, `include/wsbm/*`, `include/va/*` — the libwsbm
  replacement and the small libva 2.x shims.
- `src/port_glue.c`, `src/port_decls.h`, `include/port_*.h` — the parts of the
  old driver this port does without (X11 output, overlay, VPP, encoders).
- `include/psb_drm.h` — the interface types the AOSP code expects from the
  removed "psb" DRM driver, written for this port (no ioctl is issued).

Changes to AOSP files are marked `PORT:` in place and are limited to: the
profile used for Main (the decoder's Main path corrupts even I slices here, so
Main is decoded through the High path), weighted-prediction mode selected by
slice type, a lock in `object_heap.c` (ffmpeg's frame threading allocated from
the same heap concurrently and got duplicate ids), large-BO reuse in the
backend, `vaExportSurfaceHandle` for dma-buf, and libva 2.x API changes.

**Not in this repository, and not needed to build it:** Intel's signed decoder
firmware (`fw/` upstream of this port), the Windows driver and IPC driver
binaries, and the disassembly used while bringing the block up (`win/`,
`ref/`). No test in this subtree needs any of them; the hardware tests run
against the firmware the user installs (below).

## Start-up, and how each step was established

Measured on an ElitePad 900 (Atom Z2760, PCI `8086:08cf`), kernel
7.3.4-elitepad i386.

1. **Power.** The video island is not powered by ACPI: `GFX0._PS0` only sets
   `SSID`/`GDDS`. It is the P-Unit's APM block, reached by the message bus
   ports (`apm_base` 0x580, `ospm_base` 0x500 here; I/O ports, not MMIO).
   Island 1 (`APM_VIDEO_DEC_ISLAND`) has to be asked for and then read back.
   With `powervr_sgx` loaded the graphics function stays in D0 and the island
   is up; the module takes a runtime-PM reference on `00:02.0` and writes the
   clock-enable register (`0x620`) itself.
2. **Clock enable** `0x620 = 0x7f`, read back. If it falls back to `0x1` the
   block is not powered, and nothing else in the window decodes.
3. **MTX reset** `0x200 = 1` (self-clearing), comms flags `0x2FF8 = 0x8`,
   timer divider `0x208 = 199`, comms registers cleared.
4. **Firmware, loaded by the SCU, not the host.** Once per boot the host hands
   the SCU the physical address and size of a physically contiguous copy of the
   signed image through the IPC window (`0xFF11C000`, command `0xDF`); after
   that, `0xDE` restarts the image the SCU kept. The firmware signs in by
   writing `0xA5A5A5A5` to `0x2FE0`. Without the `0xDF` load, `0xDE` fails.
   The host-side register interface for the MTX RAM does not exist on this
   platform (writes there read back as a copy of `CORE_REV`), so the host
   cannot upload the image itself.
5. **MMU.** Two levels, 1024 × 1024 × 4 KiB, PTE = `pfn << 12 | 1`. The page
   directory goes in the four bank registers `0x694/0x6A4/0x6B4/0x6C4` and then
   `0x680 = 8` invalidates; the `mmu_ptd` field of a message alone is not
   enough. Every client gets its own directory; the kernel range below 16 MiB
   (RENDEC) is shared by copying PDEs 0-3.
6. **Queues.** Host→MTX and MTX→host rings in comms RAM, described by the
   firmware at `0x2FF0`/`0x2FE4` (offset in the high half, size in the low
   half). Message header: byte 0 size, byte 1 id, bytes 2-3 fence. INIT `0x80`
   first, then decode `0x81` and friends; each kick is `0x80 = 1`.
7. **Interrupt.** The MTX raises `MTX_IRQ` (`0x4000` in `0x608`, enabled in
   `0x610`); it reaches the CPU through the display block's interrupt latch
   (`BAR0 + 0x20A0/0x20A4/0x20A8`) as **bit 19** (the SGX's is 18) on the
   function's single MSI, which `powervr_sgx` also requests — shared, with
   `IRQF_SHARED`, without touching its handling. The handler clears the source
   and then the latch bit; a 10 ms poll stays as a safety net and counts what
   it rescues (a few per thousand under GPU load).

Measured aliasing, worth knowing before probing: `0x0F8-0x10C`, `0x350`,
`0x500-0x55C` (the host DMAC is not accessible), `0x680` (write-only) and
`0x860`/`0x894-0x898` return a previous register's value rather than their own.
Read a register twice after writing two different sentinels before believing it.

## What is measured

ElitePad 900 (Atom Z2760, SGX545 + MSVDX), Debian 13 i386, kernel
7.3.4-elitepad, `test1080p.mp4` (1920x1080, 30 fps, H.264 High, CABAC, 3 B
frames), tablet otherwise idle, every run under `flock /root/.bench.lock`.
All of it with this branch built on the tablet: the module against its 7.3.4
tree, the VA driver natively from `video/clovertrail/`.

| Check | Result |
|---|---|
| `framemd5`, 300 frames, `-hwaccel vaapi` vs software | identical, MD5 of the per-frame hashes `bc49149d5c2eabd0c97e1b5fb300e15e` both sides |
| `ffmpeg -hwaccel vaapi -f null`, 900 frames | 53-55 fps (3 runs) |
| `ffmpeg -f null`, 900 frames, software, 4 threads | 47-48 fps (2 runs) |
| decoder only, `-hwaccel_output_format vaapi -f null` (no download) | 109-121 fps (3 runs) |
| 20 × 900 frames, same command, in sequence (earlier measurement, same stack) | no failures, no firmware restarts |
| mpv `--hwdec=vaapi`, 640x360 window, 20 s (earlier measurement, same stack) | 3-5 frames dropped, ~37 % CPU |
| mpv `--hwdec=no`, same | 31 dropped, ~87 % CPU |

So: bit-exact against software, and the win is playback (CPU, dropped frames),
not raw ffmpeg throughput. `vaapi-copy` is not a fallback here (~440 dropped in
the same test). With the download in the loop ffmpeg is only ~15 % ahead of
software; the download is most of the frame time (the backend's
`VXDU_STATS=1` counters break it down per operation).

Coverage: baseline, main and high profile, CAVLC and CABAC, weighted P, up to
three B frames, 176x144 to 1920x1088, whole-file `framemd5` equal to software
on 10/10 runs of 300 frames after the object-heap lock. One decoder, one
client at a time: the VA driver is a single object with a single owner.

## Limits

- H.264 8-bit 4:2:0, progressive. No VC-1, MPEG-2, MPEG-4, H.263, JPEG, no
  encoders (the AOSP files for them are not compiled).
- One MSVDX: one process decodes at a time; a second `vaInitialize` while the
  first is decoding will wait on the hardware lock, not interleave.
- No VPP: no scaling, deinterlacing, rotation or overlay. The frames reach
  the screen through GL (mpv, or any EGL/GL user of the dma-buf).
- Main profile is decoded through the High path; the decoder's Main path
  corrupts even I slices on this part (measured, x264 `-profile main`).
- ffmpeg gains little; do not present this as an ffmpeg speedup.

## Firmware

The decoder runs Intel's signed REL_1472 image for this device (`Z2760`,
device id `0x08CF`), as the SCU accepts it. It is not redistributable and it is
not in this repository, exactly as for Cedarview: nothing here needs it to
build, and no test needs it to compile.

It is obtained from Intel's Windows graphics driver package for this tablet
(the image is inside `igdkmd32.sys`), unchanged, under its original license.
Install it as:

```
/lib/firmware/msvdx/ved_ctp_signed.bin      41616 bytes
sha256 205e9afb56ee5dab95f2937a1b0a9669a64749cdc3202e7231913f3e1c2f5fce
```

or point the module elsewhere with `msvdx.fw_path=...` (module parameter, read
only for the SCU's first load; after that the SCU keeps the image and `0xDE`
restarts it). Without the file the module still loads, reports the core
revision and refuses to start the firmware: `dmesg` says
`no firmware msvdx/ved_ctp_signed.bin (-2)`.

## Running it

```
# module (after powervr_sgx: it checks that 00:02.0 is a bus master)
modprobe msvdx
ls -l /sys/class/drm/renderD*/device/driver     # find the node; it is ours
                                         # when the driver link says "msvdx"

# VA driver: build it on the tablet (i386) and point libva at it
make -C video/clovertrail
LIBVA_DRIVER_NAME=pvr LIBVA_DRIVERS_PATH=$PWD/video/clovertrail ffplay -hwaccel vaapi file.mp4
```

The node number is not fixed (in the deployed stack the MSVDX was
`renderD129` and the SGX `renderD128`); the backend finds it by driver name.

## Tests

`video/clovertrail/tests/verify-bit-exact.sh` compares hardware and software
`framemd5` over N frames and prints the MD5 of both hash columns;
`tests/bench-null.sh` measures `-f null` throughput. Both take the video as an
argument and expect `msvdx` loaded and the VA driver built.
`tests/root-backend-smoke.c` (`make probe`) exercises the root backend:
one empty decode, fence waited, close.
