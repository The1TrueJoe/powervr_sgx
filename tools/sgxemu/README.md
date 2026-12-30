<!-- SPDX-License-Identifier: MIT -->
<!-- Copyright © 2026 Andrew Haines -->
# sgxemu: emulated PowerVR SGX cores

libsgxemu models an SGX544 well enough for the real kernel module to start the open
microkernel on it and run jobs, without the hardware. It works as a QEMU device for an
x86-64 guest under KVM or for an ARM `virt` guest. The design, what it models, its
guesses and its open questions are in
[docs/porting/sgx544-emulator.md](../../docs/porting/sgx544-emulator.md).

What runs today:

- The microkernel boots, and NULL jobs complete through the CCB, on the A31's SGX544MP2
  profile and on the OMAP4470's one-core profile, in both guests.
- The TA runs the VDM stream: the state and vertex programs, clipping, the viewport,
  culling and binning into tiles.
- The 3D draws the TA's triangles, the background object and host-written objects. It
  rasterizes with the visible bits, stencil, depth and polygon offset, keeps depth and
  stencil across renders (ZLS), iterates varyings and samples textures (2D, cube maps,
  ETC1, mipmaps, bilinear). It runs the pixel shaders, then the pixel event, the
  end-of-tile task and the pixel back end.
- The USSE2's float, lowp (blending) and integer classes run as far as our docs define
  them.
- On a PC our GLES driver for the SGX544 ends dEQP-GLES2's cases as the tablet does,
  but for a handful the design doc lists, and our Vulkan driver's clear, triangle,
  varying and culling cases pass over it.
- 4x MSAA (`SGXEMU_RT_SAMPLES=4` for libfakegpu-emu): 16-pixel tiles, coverage, depth and
  stencil per sample at the 3D's sample positions (0x04c8), the pixel program once a
  pixel, and the PBE's resolve the mean of each byte rounded down, as the 4x captures
  show; ZLS at 4x is the 1x layout of a target twice as wide and high, and a store
  without the resolve writes the tile's samples, as the A31 does. Shading once a pixel
  is a guess.
- Lines, points, projective reads and the lowp forms the docs leave
  undefined don't run yet; each says so on stderr.
- The SGX545 (`ce5300` profile): the USSE1 instruction set runs (`src/usse1*.c`), as far
  as docs/ISA.md and `sgx.xml` define it, and each word's text matches sgx-disasm's. The
  real driver binds the device as the CE5300, the open microkernel starts, and its TA, 3D
  and `smp` run (`src/sgx545_ta.c`, `sgx545_3d.c`, `usse1_smp.c`). Our GLES driver runs
  all of dEQP-GLES2 over it in CI ("dEQP-GLES2 in CI" below): 16053 of the 17165 cases
  end passing, against the board's 17054, and `ci/sgx545-emu-fails.txt` lists the 1086
  differences by what the model lacks (ZLS above all, then some `smp` forms and DOUTI
  sources).
- The SGX530 (`omap3630` profile) behind `sgxemu-pci`: with its own invalidate-done bits,
  its byte-offset DOUTU and its event program counted from PDS_EXEC_BASE, the open SGX530
  microkernel starts and NULL jobs complete. Its 3D doesn't run yet.
- The SGX535 (`ce4100` profile, PCI 8086:2e5b): the SGX530's identity, reset, invalidate
  and BIF_INT_STAT layout and its 8-word PDS data blocks, the SGX545's BIF (16 directory
  lists, 32-bit addresses), code bases and full-range event PDS address, and DOUTU
  offsets in bytes (docs/porting/cores/sgx535.md). It runs the SGX545's TA, 3D and
  `smp` model, since the microkernel drives the SGX545's tables, with the SGX535's
  16 x 16 tiles and pixel event inputs (in0 = x | y << 8 in 8-pixel units, in1 b2 on the
  range's last tile, no separate end-of-render event), and a DOUTU reaching only 32 KiB of
  code from its base (past it the task fails, as on the board). As on the board, a
  transfer waits after the last one until the host soft-resets the USE, and the data
  cache invalidate (0x0804 b28) raises EVENT_STATUS b26. Transfers copy: the SGX530 form
  of the sampling DOUTI, the T words' linear and twiddled BGRA8888 textures (nearest),
  and the background object that carries its (u,v) per vertex. `powervr_sgx_blit`'s
  fills and copies end right, 4096 of 4096 pixels. Not modeled, from the board: a first
  end-of-tile emit with immediate 0 (the board skips the first tile and stops), the
  background's PDS task size (only 2 works on the board), the attribute ring of the
  board's textured primary program, and the microkernel's data cache (the model has
  none, so a missing invalidate shows no stale CCB offsets).
  `.github/workflows/sgxemu-sgx535.yml` runs the blit on demand against given driver,
  microkernel and tool refs, since the SGX535 driver isn't on `dev` yet.

## The library

    make -C tools/sgxemu test            # unit tests, no hardware, no QEMU
    make -C tools/sgxemu check-dis UK_RAW=uk.raw UK_DIS=uk.dis
                                         # the decoder against sgx2-disasm's text

All it needs is C11 and make. `O=DIR` puts the build outside the tree.

## Headless CI

    tools/sgxemu/ci/run-ci.sh            # build and the unit tests
    SGXEMU_CI_VK=DIR SGXV_ICD=libvulkan_sgx.so tools/sgxemu/ci/run-ci.sh
                                         # + the Vulkan cases and their reference images
    SGXEMU_CI_DEQP=DIR SGXEMU_CI_GL=LIBDIR tools/sgxemu/ci/run-ci.sh
                                         # + dEQP-GLES2's smoke list against the tablet
    SGXEMU_CI_DEQP=DIR SGXEMU_CI_GL=LIBDIR SGXEMU_CI_DEQP_TABLET=results.csv tools/sgxemu/ci/run-ci.sh
                                         # + a whole tablet run's cases, against its results
    SGXEMU_CI_DEQP3=DIR SGXEMU_CI_GL3=LIBDIR SGXEMU_CI_GL21=sgx_gl21_544 tools/sgxemu/ci/run-ci.sh
                                         # + dEQP-GLES3's varying list and sgx_gl21_544's
                                         #   integer cases with ES 3.0 on, against the tablet
    tools/sgxemu/ci/guest-ci.sh LINUX powervr_sgx_test
                                         # the kernel driver and the microkernel in a QEMU guest

run-ci.sh needs no display, hardware or QEMU, and exits non-zero when a check fails.
`ci/vk-cases.txt` lists the Vulkan driver's cases. Each one must report a pass, the
last frame it leaves must match its checksum in `ci/ref-images.sha256`, and the CRC of
the pixels it read back (its CHECK lines) must be the one the tablet printed, in
`ci/vk-checks.txt`. `--update` writes the checksums again after a change you have checked
by eye; the frames stay in `build-ci/frames`. `ci/deqp-gles2-cases.txt` holds 302 dEQP-GLES2 cases (clears, depth, stencil and
two-sided stencil, blend, polygon offset, texture formats, cube wrapping and corner
levels, points and lines, swizzles, dynamic indexing, discard, clipping).
`ci/deqp-gles2-expected.csv` is the tablet's result for each one, so a case that ends
differently is a regression of the model or the driver. The comparison is of exact
statuses both ways: an emulator pass where the tablet failed counts as a difference too,
because the model has to fail where the hardware does. The dEQP lists need a GLES driver
built with the SGX544's Gallium driver.

`SGXEMU_CI_DEQP_TABLET` takes a whole tablet run instead (its `results.csv` files joined,
`case,Status` lines). That run's cases are the list, and a case the emulator does not end
counts as a difference, never as agreement. The run prints each emulator/tablet status
pair that differs and leaves the cases in `build-ci/deqp-gles2-join.csv`. Use the GLES
driver built from the same source revision as the tablet run, or the two compare
different compilers. A full run (17,165 cases) takes about 90 minutes of one CPU
thread, as run-ci.sh runs it, or 30 minutes split over three dEQP processes; see
docs/porting/sgx544-emulator.md for the latest numbers.

`ci/deqp-gles3-cases.txt` is the tablet's 26-case dEQP-GLES3 varying list (basic and
struct integer varyings, flat interpolation and flat shading) and
`ci/deqp-gles3-expected.csv` its results there. The cases run one a run with SGX_ES3=1,
Mesa's 3.0 override and SGX_NATIVE_INTS=1, as on the tablet: dEQP's reset after a case
makes a 2D array texture, so a batch stops after its first case. `ci/gl21-cases.txt`
holds sgx_gl21_544's intvary and flatbits, run with the same settings. Both want a GLES
driver with ES 3.0 (SGXEMU_CI_GL3, default SGXEMU_CI_GL), built from the revision the
tablet ran: 07557fbe for the lists here.

`ci/guest-ci.sh` builds QEMU 8.2.2 with the device (x86-64 only), powervr_sgx out of tree
against a built kernel with the emulated IDs, and the SGX544 microkernel from `ukernel/`.
It then boots that kernel in a guest (KVM where it can) and runs `powervr_sgx_test`'s
default set: the device queries, VMs, contexts and the NULL jobs, which the microkernel
runs on the model. See "A guest" below for what it needs.

## On a PC, with no guest: libfakegpu-emu

`tools/usc/fakegpu` lets a real client (the Vulkan or GLES driver, its compiler and
winsys) run on a PC over a pretend powervr_sgx device that draws nothing.
`libfakegpu-emu.so` has the same calls, but every submitted job runs on the model, so
what the client reads back is what the model drew:

    make -C tools/sgxemu fakegpu         # build/libfakegpu-emu.so (libdrm's headers only)
    LD_PRELOAD=tools/sgxemu/build/libfakegpu-emu.so EGL_PLATFORM=surfaceless \
        LD_LIBRARY_PATH=$MESA/lib deqp-gles2 --deqp-surface-type=pbuffer ...

It stands in for the kernel and the microkernel itself: it maps the client's buffers in
a GPU page table of its own, sets the code bases as the kernel does and writes the 3D
registers a render's command programs. It then kicks the TA for each of the render's TA
passes, kicks the 3D and waits. Jobs are done when
the submit returns, so every syncobj is signaled. `SGXEMU_PROFILE` picks the profile,
`SGXEMU_TRACE` the trace flags (stderr), `SGXEMU_DUMP=DIR` writes each render's target
as a PPM (and each uploaded program as raw words), and `SGXEMU_QUIET=1` drops the notes.
What it can't run yet is said on stderr, and a summary of the run is printed at exit.

`SGXEMU_JIT` makes the USSE2 run faster without changing what it does: `1` keeps each
code page's words decoded and runs a quad's private stretches a task at a time, and `2`
also turns those stretches into x86-64 code (on other hosts it acts as `1`). `2` is the
default; `0` runs the interpreter alone, and `make JIT=N` changes the default. `SGXEMU_JIT_CHECK=1`
runs everything the cache runs again on the interpreter and aborts at the first
difference, and `SGXEMU_JIT_STATS=1` prints what the cache did. The same variables work
in the QEMU device. docs/porting/sgx544-emulator.md, "The code cache and the JIT", has
the design and the timings.

## The time estimate

`SGXEMU_TIME=1` prints, after each render, what its 3D and its TA passes would take on
the A31's SGX544MP2 (two cores at 300 MHz), and at exit the average of a render. Use it
to A/B a compiler or driver change on the PC before it goes to the tablet. It only
counts: what the model draws is the same with it on or off, and the interpreter and
both JIT levels give the same estimate (each task's counts are in its struct, which
`SGXEMU_JIT_CHECK` compares). The code is `src/sgx544_time.c`.

    sgxemu-time: render 2, 3072 tiles: 3D 28.083 ms (pixels 22.729, store 0.000, fixed 5.354;
      core 0, 0 of its 1536 tiles bound by the store), TA 2.026 ms, together 30.110 ms

The next lines give each core's time, the pixels shaded and hidden, the words and samples
they ran, the objects over tiles and the TA's counts. `SGXEMU_TIME=2` also lists the
render's pixel programs, each with its window, its DOUTIs, its words a pixel and the
time it took.

### The model

A pixel's task costs its words, counted as the model ran them (branches as taken). The
cost notes in `tools/usc/usse_sim.py` (its `COST_*`, which the compiler's `s2_cost`
shares) weigh them:

    units = words + TIME_FOUR_LANE_EXTRA_WORDS x four-lane words
          + TIME_DOUTI_WORDS x (DOUTIs past TIME_FREE_DOUTIS)
          + (TIME_LONG_WORD_MUL - 1) x (words past TIME_LONG_WORDS)
          - TIME_FREE_PIXEL_WORDS                       (not below 0)
    units x TIME_TEX_SLOW_WINDOW_MUL   if it samples and its window is past TIME_TEX_FAST_WINDOW_REGS
    units x TIME_SLOW_WINDOW_MUL       if its window is past TIME_FAST_WINDOW_REGS
    ns    = units x TIME_PIXEL_WORD_NS

The window is the pixel control word's field (bits 27-31, four registers a step). A
quad's uncovered pixels run in its instances, so they cost the same.

Only the pixels the hidden-surface removal would shade are counted. An opaque object's
pixel waits (ISPA pass type 0). Another opaque pixel at the same place drops it (it is
counted as hidden). A translucent or punch-through pixel shades it first, then itself.
Whatever still waits is shaded when the tile ends. Pass type 3 (visibility only) shades
nothing.

A tile costs `TIME_TILE_FIXED_NS + TIME_ISP_OBJECT_NS x objects + pixels`, or its
end-of-tile store, whichever is longer. The store of one tile runs under the shading of
the next. The store is the color bytes (and any depth or stencil the ZLS stores) over
`TIME_STORE_BYTES_PER_NS`, shared by the cores. Tiles go to whichever core is free
first. The model's one region array has every tile in core 0's walk, but the tablet
gives each core its own. A render takes as long as its slowest core.

The TA costs `TIME_TA_KICK_NS` a kick, `TIME_TA_VERTEX_WORD_NS` a word its vertex tasks
ran, and `TIME_TA_TILE_NS` for each tile each triangle is binned into.
`TIME_TA_REGION_NS`, a part for each region header, is kept but set to 0, because the fit
did not need it. The model runs one vertex task an index, where the hardware may reuse
a vertex, so the word cost also covers that.

### The sa operand reads (`SGXEMU_TIME_SA=1`)

`SGXEMU_TIME_SA=1`, with `SGXEMU_TIME`, adds to each pixel's units what its fma and two-lane
falu words' sa (bank 3) operands cost past the word, from the 2026-12-28 timing probes (96-word
bodies of one form at full occupancy, on the A31, the S4 and the Fire, which agree within 0.01
word). The cost depends on the operands' places, not on the sa index. Without it they cost
nothing, as before.

| form (fma is A * B + C) | extra words | source |
|---|---|---|
| fma r, r, sa, sa / r, r, sa, r / r, r, r, sa | 0.22 / 0.06 / 0.17 | C 2026-12-28 |
| fma r, pa, sa, sa / r, pa, sa, r / r, pa, r, sa | 0.13 / 0.07 / 0.29 | C 2026-12-28 |
| fmul, fadd, fmax r, r, sa | 0.22 | C 2026-12-28 |
| fmul r, pa, sa | 0.13 | C 2026-12-28; fadd and fsub with a pa A take the same: ASSUMPTION |
| fmax pa, pa, sa and fmin pa, pa, sa | 0.22 | C 2026-12-28 (a chain of the two) |
| a pa destination | as an r one (0.02) | C 2026-12-28 |
| an sa A in falu, four-lane words | 0 | not measured |

The table is measured at a window of 44. At 56 (past the step) the same forms cost a little
more relative to a word (fma r, r, sa, sa 0.31) and the fmax/fmin chain less (0.07): **U**,
the model uses the full-speed values everywhere.

### The measured window (`SGXEMU_TIME_OCC=1`)

`SGXEMU_TIME_OCC=1`, with `SGXEMU_TIME`, replaces the window steps above, and the long-program
rule, with what the 2026-12-26 tablet sweeps measured. Each point drew a full-screen quad at
1024 x 768 on both of the A31's cores with one of our own pixel programs (a dependent chain
of vec4 multiply-adds, four independent chains, or the chain with 1 or 4 dependent reads,
hits or misses), the window padded from 8 to 96 registers with the program unchanged, and
its time is the bank 0 timer over the frame's render jobs. Without it the estimate is
unchanged. Like the rest of the estimate it is the SGX544's alone.

    units = words + four-lane and DOUTI extras - TIME_FREE_PIXEL_WORDS   (not below 0)
    past TIME_OCC_FAST_WINDOW_REGS (48):
        units = units x TIME_OCC_SLOW_WORD_MUL + TIME_OCC_SLOW_SAMPLE_WORDS x samples
        units x TIME_OCC_SLOW_LONG_MUL      if words > TIME_OCC_SLOW_LONG_WORDS
    units x TIME_OCC_BANK_MUL               if the window is a multiple of 32

| constant | value | source |
|---|---|---|
| `TIME_OCC_FAST_WINDOW_REGS` | 48 | C 2026-12-26: windows 8 to 48 run alike, 52 is slow |
| `TIME_OCC_SLOW_WORD_MUL` | 1.89 | C 2026-12-26: 0.736 against 0.390 ms a word at 52 |
| `TIME_OCC_SLOW_SAMPLE_WORDS` | 10.2 | C 2026-12-26: about 4 ms a sample over 1024 x 768 at 52, hits and misses alike; nothing at 48 |
| `TIME_OCC_BANK_WINDOW_REGS`, `TIME_OCC_BANK_MUL` | 32, 1.65 | C 2026-12-26: 1.70, 1.63, 1.64 at 32, 64, 96 (ALU programs; with samples it is 1.3-1.6) |
| `TIME_OCC_SLOW_LONG_WORDS`, `TIME_OCC_SLOW_LONG_MUL` | 128, 1.64 | C 2026-12-26: 1.64 at 135 and 143 words, window 52; ASSUMPTION: the threshold (nothing run between 79 and 135 words) |

Against the 132 points of those sweeps it is off by 10.9% on average, against 52.7%
without it. It is worst where a program samples at windows 64-96 (up to 70% over: the
sample cost there is less than at 52) and for one access pattern that is bound by
memory, not by the shader (`m1` at 2 steps, three times under). No program of the real
references below has a window past 24 or more than 128 words, so on them the estimate is
the same with it as without it.

### The constants

| constant | value | source |
|---|---|---|
| `TIME_PIXEL_WORD_NS` | 1.0173 ns | measured: the regsweep, 0.40 ms a word over 1024 x 768 on both cores (2 x 0.4 ms / 786432 pixels) |
| `TIME_FAST_WINDOW_REGS`, `TIME_SLOW_WINDOW_MUL` | 36, 9/5 | measured (cost notes) |
| `TIME_TEX_FAST_WINDOW_REGS`, `TIME_TEX_SLOW_WINDOW_MUL` | 24, 9/5 | measured with dependent reads (cost notes) |
| `TIME_LONG_WORDS`, `TIME_LONG_WORD_MUL` | 128, 2.0 | measured as 1.6 to 3 (cost notes); 2 is a middle value, not checked here |
| `TIME_FREE_DOUTIS`, `TIME_DOUTI_WORDS` | 3, 1 | measured (cost notes) |
| `TIME_FOUR_LANE_EXTRA_WORDS` | 1 | measured: a class 0x01 four-lane word costs about two (cost notes) |
| `TIME_SAMPLE_EXTRA_WORDS`, `TIME_SCALAR_EXTRA_WORDS`, `TIME_ITER_SAMPLE_WORDS` | 0 | not measured; a fit with a sample cost was worse |
| `TIME_STORE_BYTES_PER_NS` | 2.26 | measured: a timed Vulkan clear (vk3t below), 1.8 us a 32 x 32 tile at any pitch, with or without depth |
| `TIME_FREE_PIXEL_WORDS` | 2.40 | fitted |
| `TIME_ISP_OBJECT_NS` | 360 ns | fitted |
| `TIME_TILE_FIXED_NS`, `TIME_RENDER_FIXED_NS` | 0 | not needed by the fit |
| `TIME_TA_KICK_NS` | 317.5 us | fitted |
| `TIME_TA_VERTEX_WORD_NS` | 0.211 ns | fitted |
| `TIME_TA_TILE_NS` | 28.6 ns | fitted |

The 3D's two fitted constants (`TIME_FREE_PIXEL_WORDS`, `TIME_ISP_OBJECT_NS`) were fitted
by least squares to four of sm_jelly's measurements: jellyfish at 2048 x 1536 and at
800 x 600, and `fs_dep` and `fs_const` at 2048 x 1536. The per-word cost was held at the
regsweep's value. The other references below were not used in the fit. The TA's three
were fitted to jellyfish at both sizes, `fs_dep` (0.31 ms under jellyfish on the same
day) and vkcube (about 1.0 ms).

### How well it predicts

All the measurements are at both cores, 300 MHz, from the kernel's job ring times on the
tablet, with our drivers. vk3t is a timed Vulkan clear and store of the sizes given. The
emulator was run with `SGXEMU_TIME=1`, and the second render was taken.

| reference | predicted 3D | measured 3D | error | in the fit |
|---|---|---|---|---|
| jellyfish 2048 x 1536 | 28.08 ms | 29.00 ms | -3% | yes |
| jellyfish 800 x 600 | 5.59 ms | 5.59 ms | 0% | yes |
| fs_dep 2048 x 1536 | 21.30 ms | 20.62 ms | +3% | yes |
| fs_const 2048 x 1536 | 14.51 ms | 14.25 ms | +2% | yes |
| jellyfish 1024 x 600 (older drivers, 2026-12-20) | 6.00 ms | 6.06 ms | -1% | no |
| fs_const, color loaded (`SM_JELLY_CLEAR=depth`) | 25.71 ms | 22.93 ms | +12% | no |
| fs_dep, color loaded | 32.50 ms | 31.2 ms | +4% | no |
| vkcube 2048 x 1536 (87-word program, `SGXV_DEBUG=nosrgbhalf` today) | 33.09 ms | 32.9 ms | +1% | no |
| clear only (`SM_JELLY_DRAW=none`) | 5.57 ms | 5.53 ms | +1% | no |
| vk3t 1024 x 768 / 2048 x 768 / 2048 x 1536 | 1.39 / 2.78 / 5.57 ms | 1.35 / 2.84 / 5.57 ms | +3 / -2 / 0% | the store rate |
| vkcube, draws skipped (`SGXV_DEBUG=nodraw`) | 5.57 ms | 9.1 ms | -39% | no |
| vk3t loaded, not cleared, 2048 x 1536 | 12.71 ms | about 5.57 ms | +128% | no |

| reference | predicted TA | measured TA | error |
|---|---|---|---|
| jellyfish 2048 x 1536 | 2.03 ms | 2.04 ms | 0% |
| jellyfish 800 x 600 | 1.53 ms | 1.52 ms | +1% |
| fs_dep 2048 x 1536 | 1.75 ms | 1.73 ms | +1% |
| vkcube | 0.99 ms | about 1.0 ms | -1% |

The TA has three constants for four references, so its table shows the fit, not a test.

What it can't explain yet:

- vkcube with its draws skipped takes 9.1 ms on the tablet. A clear and store of the
  same size takes 5.57 ms (vk3t) and 5.53 ms (sm_jelly), and that is all the model
  sees.
- A loaded tile costs far less on the tablet than the load program's words. vk3t's
  loaded render takes as long as its cleared one, but sm_jelly's loaded color adds about
  8.7 ms at 2048 x 1536. The model, counting the load's 10 words and its sample, is high
  on both, much more so on vk3t. The two loads may not be the same work on the
  hardware.
- `TIME_FREE_PIXEL_WORDS` stands in for an overlap that wasn't measured on its own. A
  short program costs less a word than the regsweep's marginal cost.
- The long-program and window steps were taken from the cost notes, not checked
  against the references here (no reference has a window past 24 or more than 128
  words).
- A render with no draws still costs the TA its two kicks (0.64 ms). That has not been
  measured.

## QEMU

Use QEMU 8.2.2 (<https://download.qemu.org/qemu-8.2.2.tar.xz>), unpacked anywhere:

    tools/sgxemu/qemu/build-qemu.sh qemu-8.2.2 qemu-build     # JOBS=3 by default

This builds `qemu-system-x86_64`, `-arm` and `-aarch64`, each with two devices:

    -machine q35,accel=kvm -device sgxemu-pci,profile=a31-mp2   # PCI 1b36:5440, BAR 0, INTx
    -machine virt          -device sgxemu,profile=omap4470      # platform bus, DT node

Profiles are listed in `src/profile.c`: `a31-mp2`, `omap4470`, `exynos5410-mp3` (the
GT-I9500's three cores), `virtual-mp1` to `virtual-mp16` (virtual SGX544MPs with that many
cores, whose per-core registers past three are ASSUMPTIONs: docs/porting/sgx544-emulator.md,
"Virtual parts") and `ce5300` (the
SGX545, which `sgxemu-pci` gives the CE5300's own PCI ID, 8086:089b, so the driver binds
it as that part) and `omap3630` (the SGX530: on `sgxemu-pci` it has QEMU's vendor ID and
device 0x5300, which a module built with `CONFIG_DRM_POWERVR_SGX_EMU` binds; there it has
no OCP wrapper, so its interrupt needs no bypass bit), and `ce4100` (the SGX535, with the
CE4100's PCI ID, 8086:2e5b). `cedarview` has identity and registers only.
Each profile says its pipes a core (`sgxemu_profile_pipes()`); the time estimate's pixel
words cost the fitted SGX544's x 4 / pipes. The
`trace=` property takes `SGXEMU_TRACE_*` flags, which go to QEMU's `-d unimp` log: 1
register accesses, 2 tasks (each event's EVENT_STATUS and STATUS2, PDS DOUTU and DOUTD
words, the pixel event's inputs, each PBE store's words, sideband and tile, and a stalled
task's last words and registers), 4 every instruction, 8 page faults, 16 the
microkernel's register writes and its event tasks' memory stores, with their PCs (so the
done word's store shows against the last PBE store).

## A guest

The guest kernel needs DRM. Build powervr_sgx out of tree with the emulated IDs. Copy it
with its symlinks resolved, and run `drm/ci/compat.sh` on the copy for a kernel older than
drm-misc-next (`ci/guest-ci.sh` does all of this for an x86-64 kernel tree):

    cp -rL drm/powervr_sgx /tmp/psgx && sh drm/ci/compat.sh $KSRC /tmp/psgx
    make -C $KBUILD M=/tmp/psgx CONFIG_DRM_POWERVR_SGX=m CONFIG_DRM_POWERVR_SGX_EMU=y modules

Then build the microkernel from `ukernel/` (`ukernel/build.py sgx544 ...`) and pack it
(`drm/tools/mkukfw.py RAW -o sgx544_ukernel.bin --manifest JSON`). Build
`drm/tests/powervr_sgx_test.c` statically for the guest's architecture, and run:

    tools/sgxemu/run-guest.sh --arch x86_64 --profile a31-mp2 --qemu qemu-build \
        --kernel bzImage --modules DIR_WITH_KOS --firmware sgx544_ukernel.bin \
        --test powervr_sgx_test [TEST-PATTERN...]

The exit code is 0 if every test passed, 1 if any failed, and 2 if the guest never got
that far. The module gets `sgx544=1` unless `--module-args` says otherwise, since the
driver leaves the SGX544 off without it. Pass `--arch arm` with a zImage for the virt
guest; its kernel needs `CONFIG_DRM_POWERVR_SGX_OF` too. A dynamically linked busybox
needs `BUSYBOX=` and `--extra DIR` for its loader.

The driver takes the MP profile, `a31-mp2`. The one-core `omap4470` profile boots the
microkernel only with the driver's one-core support, which is not in this tree yet.

On `--profile ce5300` the firmware is the SGX545's (`ukernel/build.py sgx545 ...`, packed
the same way); run-guest.sh installs it as `sgx545.usse` and passes no module options.
`PROFILE=ce5300 ci/guest-ci.sh` does it all. On `--profile omap3630` it is the SGX530's
(`sgx530.usse`), and the module gets `allow_unisolated=1`, since the SGX530 has one memory
context. On `--profile ce4100` it is the SGX535's (`ukernel/build.py sgx535`, installed as
both `sgx535.usse` and `sgx535_ukernel.bin`), and the module gets `sgx535=1`, and for the
bring-up driver `enable_sgx535=1 bringup_gate=6 probe_clkgate=0x00111111`; guest-ci.sh
builds the module with `CONFIG_DRM_POWERVR_SGX_SGX535`. That needs the SGX535 driver and
microkernel, which are not on `dev` yet, so CI doesn't run it. CI runs the other three.

## dEQP-GLES2 in CI

`ci/guest-deqp.sh` runs dEQP-GLES2 on the `ce5300` profile: the real powervr_sgx module
and microkernel in an x86-64 guest, with our Mesa and dEQP from the host's root over 9p
(`--host-root`). `.github/workflows/sgxemu-deqp.yml` runs all 17165 cases in 8 shards on
every change to the driver, the microkernel, Mesa or the emulator.

- A case must end as the board's expectations say
  (`mesa/src/gallium/drivers/sgx/ci/sgx-*.txt`) plus the model's own differences
  (`ci/sgx545-emu-fails.txt`). A case that newly passes fails the shard too, so the list
  stays current.
- A shard retries its cases outside the expectations once, in a fresh guest (50 at most;
  more is a regression), and fails only if they end outside them again.
- The `summary` job adds up the cases that end passing over all shards and fails below
  the floor in `ci/sgx545-emu-floor.txt` (baseline 16053, margin 10). It also reports the
  GPU resets in the guests' logs.
- The model renders a 3D job in one go under QEMU's lock while the guest's clock goes on,
  and a vertex-texture cube render takes up to about 30 s. The guest loads powervr_sgx
  with `job_timeout_ms=120000` (`GUEST_JOB_TIMEOUT_MS`), so the driver doesn't take such
  a job for a hang (#821).
- Each shard keeps `results.csv`, `failures.csv` and the model's notes (what it didn't
  run, its page faults) as an artifact. `DEQP_INCLUDE` narrows a run to a regex.

## Seeing the frames

The SGX only renders into memory. To see its frames, give the guest a display beside it:
`--display MODE` adds a virtio-gpu card in its 2D form, used only for KMS scanout. Mesa's
kmsro pairs that card with the SGX, as it pairs a SoC's display with its GPU. QEMU shows
the card with its display `MODE`: `gtk` or `sdl` opens a window, `vnc=:1` serves it over
VNC, and `none` shows nothing, so frames can only be grabbed.

The guest needs a Mesa built with the SGX544's Gallium driver and GBM. A Mesa with virgl
takes the virtio-gpu card for itself, so build it without virgl, as
`-Dgallium-drivers=sgx` does. Such a Mesa still has to send the card to kmsro, which
needs a small change to Mesa's pipe loader that is not in this tree yet. With
`--host-root` the guest runs the host's programs in a read-only chroot of the host's `/`,
so a Mesa installed on the host works as it is:

    tools/sgxemu/run-guest.sh --arch x86_64 --profile a31-mp2 --qemu qemu-build \
        --kernel bzImage --modules DIR_WITH_KOS --firmware sgx544_ukernel.bin \
        --display none --host-root --keep /tmp/g1 \
        --run "LD_LIBRARY_PATH=$MESA/lib GBM_BACKENDS_PATH=$MESA/lib/gbm XDG_CACHE_HOME=/tmp \
               $PWD/kmscube -c 60"

While it runs, QEMU's monitor listens on `/tmp/g1/monitor.sock` (the `--keep` directory, or
the run's own). Its `screendump` command writes the frame on the screen as a PPM:

    echo "screendump /tmp/g1/frame.ppm" | nc -U -q 1 /tmp/g1/monitor.sock

This is the whole driver stack: the kernel's TA path, the microkernel's 3D kick, the
emulated TA and 3D, then a page flip on the virtio-gpu card. A 1280 x 800 frame of
kmscube takes about a second on a PC. The emulator draws every pixel in C, one tile at a
time.

The bochs display (`-device bochs-display`) can't take the SGX's buffers: its memory
can't be shared with another device. That's why the display is a virtio-gpu card.

## Adding a core

The model is split so that another core of the family can be added without touching the
SGX544's files:

- `src/profile.c` describes each part. A part's entry gives its family, its instruction
  set, its bus, its core count, its register window and its identity registers. It also
  points at its core operations, `ops`.
- `src/core.c`, `src/edm.c` and `src/mmu.c` cover what every core shares: the register
  banks and their reset values, the events and the interrupt, the EDM and its tasks, and
  the two-level MMU. They call a core's own code only through `ops`.
- `struct sgxemu_core_ops` in `src/sgxemu_int.h` is that interface. `write` takes the
  register writes the core acts on (its kicks). `pending` and `run` do the work those
  writes started, between EDM instructions. `destroy` frees what the core holds.
- The SGX544's table is in `src/sgx544.c`. Its TA is in `src/sgx544_ta.c`, its 3D in
  `src/sgx544_3d.c` and its pixel-side PDS in `src/pds_sgx544.c`. The USSE2 decoder and
  executor are `src/usse2.c` and `src/usse2_float.c`. `src/pds.c` is the PDS of the
  older parts.

To add a core, say the SGX545 or the SGX530:

1. Add its profile, or fill in the one that is already there (`ce5300`, `cedarview` and
   `omap3630` have their identity and registers already). Leave `ops` NULL at first. The
   kernel module then loads, and the EDM and the NULL jobs run on the shared code alone.
2. Add `src/sgx545.c` (or a file named for that core) with its own `sgxemu_core_ops`.
   Give it the files for its TA and 3D as they are learned. Use the SGX544's files as the
   pattern, but don't call into them: the register layouts differ.
3. Name every register and field in `src/sgxemu_hw.h` with the core's prefix
   (`SGX545_CR_...`), following docs/NAMING.md.
4. Add the new files to the Makefile's `SRCS`, to the meson list in
   `qemu/qemu-8.2.2-sgxemu.patch`, and to the loop in `qemu/build-qemu.sh` that brings
   an older patched tree up to date.
5. Add unit tests to `tests/sgxemu-test.c`. Check that `powervr_sgx_test`'s device
   queries pass for the new profile in a guest.

Anything the model has to guess is marked in a comment (`model:`) and listed in
docs/porting/sgx544-emulator.md, so a run on real hardware can settle it.

## What the guest runs

The guest's microkernel is built from `ukernel/`; what may go into the emulator follows
docs/CLEANROOM.md.
