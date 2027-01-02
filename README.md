<p align="center">
  <img src="docs/assets/logo.svg" width="112" alt="powervr_sgx logo">
</p>

<h1 align="center">powervr_sgx</h1>

<p align="center">
  <strong>Open graphics for PowerVR SGX GPUs.</strong><br>
  A Linux DRM driver, an open GPU microkernel and a Mesa driver for OpenGL 3.1 and OpenGL ES 3.0.<br>
  No binary blobs: not in the kernel, the firmware or userspace.
</p>

<!-- cores.json:headline -->
<h2 align="center">GMA 3600 netbooks get OpenGL 3.1</h2>

<p align="center">
  <b>Intel Cedarview with GMA 3600 and 3650 graphics: Atom N2600 and N2800 netbooks and D2500, D2550 and D2700 nettops.</b><br>
  OpenGL 3.1 and OpenGL ES 3.0 on open drivers since v0.3.0, from Debian 13 packages.<br>
  OpenGL 3.2 is coming in 0.4.0.
</p>
<!-- /cores.json:headline -->

<p align="center">
  <a href="https://github.com/The1TrueJoe/powervr_sgx/releases/latest"><img alt="Latest release" src="https://img.shields.io/github/v/release/The1TrueJoe/powervr_sgx?style=flat-square&color=d24a0f&label=release"></a>
  <a href="https://github.com/The1TrueJoe/powervr_sgx/actions/workflows/mesa-debian.yml"><img alt="Mesa build" src="https://img.shields.io/github/actions/workflow/status/The1TrueJoe/powervr_sgx/mesa-debian.yml?branch=dev&style=flat-square&label=mesa"></a>
  <a href="https://github.com/The1TrueJoe/powervr_sgx/actions/workflows/powervr-sgx.yml"><img alt="Kernel driver build" src="https://img.shields.io/github/actions/workflow/status/The1TrueJoe/powervr_sgx/powervr-sgx.yml?branch=dev&style=flat-square&label=kernel"></a>
  <a href="https://telaak.dev/powervr_sgx/install/"><img alt="Debian 13 apt repository" src="https://img.shields.io/badge/apt-Debian%2013-1d5fd1?style=flat-square"></a>
  <a href="#licensing"><img alt="License: MIT and GPL-2.0" src="https://img.shields.io/badge/license-MIT%20%2B%20GPL--2.0-555?style=flat-square"></a>
  <a href="https://github.com/The1TrueJoe/powervr_sgx/discussions"><img alt="Discussions" src="https://img.shields.io/github/discussions/The1TrueJoe/powervr_sgx?style=flat-square&label=discussions"></a>
</p>

<p align="center">
  <a href="https://telaak.dev/powervr_sgx/"><b>Website</b></a> ·
  <a href="https://telaak.dev/powervr_sgx/install/">Install</a> ·
  <a href="https://telaak.dev/powervr_sgx/docs/">Docs</a> ·
  <a href="https://telaak.dev/powervr_sgx/status/">Status</a> ·
  <a href="https://github.com/The1TrueJoe/powervr_sgx/releases">Releases</a> ·
  <a href="#get-involved">Get involved</a> ·
  <a href="https://github.com/The1TrueJoe/powervr_sgx/discussions">Discussions</a>
</p>

<p align="center">
  <img src="docs/assets/media/openarena.webp" width="49%" alt="OpenArena with five bots at 1280x720, drawn by the open stack on a CE5300 board">
  <img src="docs/assets/media/firefox-webgl2.webp" width="49%" alt="A WebGL 2.0 page in Firefox reporting WebGL GLSL ES 3.00 on PowerVR SGX545, with 216 instanced cubes in one draw call">
  <img src="docs/assets/media/supertuxkart.png" width="49%" alt="SuperTuxKart racing on the lighthouse track with its OpenGL 3.1 renderer">
  <img src="docs/assets/media/glmark2-jellyfish.webp" width="49%" alt="The jellyfish scene from glmark2 at 1280x720">
</p>
<p align="center"><sub>Recorded with v0.3.0 on a CE5300 board, SGX545 at 400 MHz, read back from the GPU. OpenArena at 1280x720:
39 FPS, about 22 while recording, as its counter shows. WebGL 2 in Firefox: 9 FPS. SuperTuxKart's
OpenGL 3.1 renderer at 854x480: 3 to 7 FPS. glmark2 jellyfish at 1280x720: 23 FPS.</sub></p>

## Why powervr_sgx

The PowerVR SGX is in millions of netbooks, nettops, tablets and boards: Intel's Cedarview
Atoms, the Atom CE5300, Clover Trail tablets, TI's OMAP3 and OMAP5, and Allwinner's A31.
Its only drivers were closed, and they stopped at old kernels and OpenGL ES 2.0. This project
replaces all of it with open code, written from scratch:

- **Modern OpenGL on old hardware.** OpenGL 3.1 and OpenGL ES 3.0 on the SGX545, with EGL,
  GLX, GBM and DRI3, in 64-bit and 32-bit programs. The vendor driver never went past
  OpenGL ES 2.0.
- **A current kernel.** `powervr_sgx` is a DRM driver for today's Linux, with GEM, a GPU VM,
  a `drm_sched` job queue, runtime PM, devcoredump and hang recovery that keeps your desktop
  running.
- **Open firmware.** The GPU's own microkernel is rewritten in our own assembly, built with
  our own assembler. No Imagination firmware is loaded.
- **Packages that just work.** Signed Debian 13 packages in an apt repository, updated with
  `apt upgrade`, with Debian's own kernel and Mesa kept as a way back.
- **One stack for every SGX core.** The SGX545 is supported. The SGX530, SGX531, SGX535 and
  SGX544 are being brought up in the same tree, by the same driver, as data, not as copies.

## Quick start

On Debian 13 with a Cedarview computer, add the apt repository and install the kernel, the
firmware and Mesa:

```bash
sudo curl -fsSLo /usr/share/keyrings/powervr-sgx.gpg https://telaak.dev/powervr_sgx/powervr-sgx.gpg
printf 'Types: deb\nURIs: https://telaak.dev/powervr_sgx\nSuites: trixie\nComponents: main\nSigned-By: /usr/share/keyrings/powervr-sgx.gpg\n' | sudo tee /etc/apt/sources.list.d/powervr-sgx.sources
sudo apt update && sudo apt install linux-image-7.3.3-sgx sgx545-firmware mesa-sgx
```

Check the key first: `gpg --show-keys /usr/share/keyrings/powervr-sgx.gpg` must show
`5C26DC64CAEC63910424E220E0DD2B7AD794C167`. Restart, and Debian's own kernel stays in the boot
menu as a way back. [docs/INSTALL.md](docs/INSTALL.md) has every step, the CE5300 steps, and how
to remove it all again. To try it without installing anything, boot the
[test USB stick](docs/TESTING-CEDARVIEW.md).

## What works

<!-- cores.json:what-works -->
| GPU | Hardware | Status |
|---|---|---|
| SGX545 | Intel Cedarview: Atom N2100, N2600, N2800, D2500, D2550, D2560, D2700 (GMA 3600/3650) | 🟢 **Supported**: Debian 13 packages, OpenGL 3.1 and ES 3.0 |
| SGX545 | Intel Atom CE5300 series (CE5310 to CE5348) | 🟢 **Supported**: OpenGL 3.1 and ES 3.0 |
| SGX545 | Intel Clover Trail: Atom Z2760 | 🟢 **Works**: tested on an HP ElitePad 900; manual setup ([notes](docs/porting/cores/clovertrail.md)) |
| SGX530 | TI OMAP3 (OMAP3430, OMAP3530, OMAP3630, DM3730), AM335x, AM3517 | 🟡 **Experimental**: off by default; OpenGL ES 2.0 in part, on an OMAP3630 board ([notes](docs/porting/cores/sgx530.md), [help wanted](https://github.com/The1TrueJoe/powervr_sgx/issues/560)) |
| SGX544 (5XT) | Allwinner A31, A83T; TI OMAP4470, OMAP5, AM57xx; MediaTek MT6589, MT8125 | 🟡 **Experimental**: being ported, not in the packages yet ([help wanted](https://github.com/The1TrueJoe/powervr_sgx/issues/561)) |
| SGX535 | Intel CE4100 (Logitech Revue), CE3100, CE4200; Poulsbo (GMA 500), Oak Trail (GMA 600) | 🟡 **Experimental**: off by default; OpenGL ES 2.0 on a CE4100 ([help wanted](https://github.com/The1TrueJoe/powervr_sgx/issues/562)) |
| SGX540 | TI OMAP4430, OMAP4460; Samsung Exynos 3110 (S5PV210); Ingenic JZ4780; Intel Atom Z2420, Z2460 | ⚪ **Not started**: [have one? tell us](https://github.com/The1TrueJoe/powervr_sgx/discussions/categories/show-your-hardware) |
| SGX531 | MediaTek MT8377, MT6513, MT6573, MT6575, MT6577 | 🟠 **In bring-up**: off by default; host-tiled OpenGL ES 2.0 in part on an MT8377 tablet ([notes](docs/porting/cores/sgx531.md)) |
| SGX543 (5XT) | Apple A5, A5X, A6; Sony PlayStation Vita; Renesas R-Car H1 | ⚪ **Not started**: [have one? tell us](https://github.com/The1TrueJoe/powervr_sgx/discussions/categories/show-your-hardware) |
| SGX554 (5XT) | Apple A6X | ⚪ **Not started**: [have one? tell us](https://github.com/The1TrueJoe/powervr_sgx/discussions/categories/show-your-hardware) |
| SGX520 | No widely sold chips | ⚪ **Not started** |
<!-- /cores.json:what-works -->

🟢 supported or works &nbsp;·&nbsp; 🟡 experimental, behind an option &nbsp;·&nbsp; 🟠 in bring-up &nbsp;·&nbsp; ⚪ not started: hardware and help wanted ([Get involved](#get-involved)). Every PowerVR Series5 (SGX) and Series5XT core is listed; 5XT cores are marked.

[docs/CORES.md](docs/CORES.md) has each core's state, what the tiers mean, and how a core
moves up.

On the SGX545:

- **OpenGL 3.1 and OpenGL ES 3.0 by default:** transform feedback, uniform buffers, integer
  and float render targets, 3D textures and texture arrays, 8 draw buffers, 8 clip distances
  and seamless cube maps. `SGX_DEBUG=noglsl130` turns it back to OpenGL 2.1.
- **Desktops on the GPU:** Xorg with glamor and Xfce. When one program hangs the GPU, the
  driver recovers it and the desktop keeps running.
- **Hardware occlusion queries**, `EXT_clip_control`, multisampled render to texture, and
  4x sample coverage and alpha to coverage.

## Results

Measured on a CE5300 board, against Intel's own Linux driver for this GPU:

| | This driver | Intel's driver |
|---|---|---|
| Highest API | **OpenGL 3.1 and OpenGL ES 3.0** | OpenGL ES 2.0 |
| dEQP-GLES2 tests passed (the same Mesa on each kernel driver and microkernel) | **16,587**, with 0 GPU hangs | 16,566 |
| One render job, submit to finish | **315 µs**, one interrupt | 344 µs, three interrupts |
| Minecraft 1.7.10, standing in a world | **12.6 to 13.4 FPS**, 64-bit Java on desktop OpenGL | 12.8 FPS, 32-bit Java through a GL-to-GLES translator |
| Desktop OpenGL and X11 | **Yes** | No: OpenGL ES on a bare framebuffer only |

Minecraft also runs in its world for 15 minutes without a single GPU recovery.

### Conformance

v0.3.0 on a CE5300 board, with no GPU timeouts, faults or oopses. Every remaining failure is
classified in the [release notes](docs/releases/v0.3.0.md#known-failures).

| Suite | Passed | Failed |
|---|---:|---:|
| dEQP-GLES2 | 17,145 | 0 |
| dEQP-GLES3 | 43,872 | 3, intermittent |
| Khronos CTS, OpenGL ES 3.0 | 6,262 | 2 |
| Khronos CTS, OpenGL 3.1 | 860 | 7 |
| piglit, OpenGL 3.0 and 3.1 | 3,597 | 3 |

### Games

On Atom N2600 netbooks:

| Game | Result |
|---|---|
| Doom 3 (dhewm3) | About 30 FPS, and smoother than Intel's Windows driver on the same netbook |
| ioquake3, `opengl1` renderer | 60 to 65 FPS with vsync, about 100 without |
| OpenArena, `opengl1` renderer | 53 FPS in the timedemo (oa_dm4, 5 bots, 1024x600), about 100 in play |
| Counter-Strike 1.6 | 37 to 40 FPS on de_dust2, 25 to 40 in busier matches |
| Urban Terror | 30 to 40 FPS |
| Quake (QuakeSpasm) | 37 to 40 FPS |
| Yamagi Quake II | 40 to 70 FPS, 130 in a 640x480 window |
| Geometry Dash (Wine) | 58 to 60 FPS |
| Super Mario 64 PC port | A steady 30 FPS, the game's own cap, at 1024x600 |
| Minecraft 1.12.2 | 25 to 30 FPS |
| Minecraft 1.14.4 and 1.16.5 with OptiFine, and with Sodium | Run |
| Minecraft 1.8.9 with OptiFine | Runs, but using the fishing rod hangs the GPU (#71) |
| Luanti | Plays with a longer GPU time limit (#74) |
| Red Eclipse 1.6 | Draws correctly, 8 FPS with its occlusion queries and 15 to 16 with `oqfrags 0` (#75) |
| SuperTuxKart | 15 to 20 FPS |
| Call of Duty (Wine), PCSX-R with its OpenGL plugin | Run |
| Half-Life: Source | Reaches the menu, then crashes loading a map (#72) |

Tried a game? Post the result in
[Show and tell](https://github.com/The1TrueJoe/powervr_sgx/discussions/categories/show-and-tell),
or open a [bug report](https://github.com/The1TrueJoe/powervr_sgx/issues/new?template=bug.yml)
if something is wrong.

## How it fits together

```mermaid
flowchart TB
    app["Programs and games<br/>OpenGL 3.1 · OpenGL ES 3.0 · EGL · GLX · GBM"]
    mesa["Mesa <b>sgx</b> driver · mesa/<br/>gallium driver, NIR → USSE compiler"]
    drm["<b>powervr_sgx</b> DRM driver · drm/<br/>GEM · GPU VM · drm_sched · runtime PM · hang recovery"]
    uk["Open microkernel · ukernel/<br/>runs on the GPU's own processor"]
    gpu[("PowerVR SGX")]
    app --> mesa --> drm --> uk --> gpu
```

| Part | Where | What it is |
|---|---|---|
| Kernel driver | [`drm/`](drm/) | `powervr_sgx`, a new DRM driver. On Cedarview it takes the GPU over from `gma500` through an auxiliary device. |
| Firmware | [`ukernel/`](ukernel/) | The open microkernel for the GPU's embedded processor, in USSE assembly, built with our own assembler. |
| GL driver | [`mesa/`](mesa/) | `sgx`, a Mesa gallium driver with a NIR to USSE compiler, kept as a patch series on Mesa 26.2.5. |
| Tools | [`tools/`](tools/) | The ISA assemblers and disassemblers, the offline microkernel emulator, decoders and hardware tests. |
| Emulator | [`tools/sgxemu/`](tools/sgxemu/) | An emulated SGX, by [Andrew Haines](https://github.com/andrewd207), as a QEMU device or a library. CI runs the real kernel driver, microkernel and GL driver on it with no board. The SGX544 is done. On the SGX545 the microkernel and the kernel tests run, and drawing is in progress; the SGX530 is in progress. |
| Packages | [`.github/workflows/`](.github/workflows/) | The Debian 13 packages, built and tested in CI on every release. |
| Test stick | [`kit/`](kit/) | The live Debian USB image for Cedarview testers. |
| Website | [`site/`](site/) | The project website, built from this README and `docs/`, published with the apt repository. |
| Documentation | [`docs/`](docs/) | The hardware as we understand it ([ISA](docs/ISA.md), [state](docs/STATE.md), [microkernel](docs/UKERNEL.md), [uAPI](docs/UAPI.md)), [performance](docs/PERF.md) and the [build log](docs/log/BUILDLOG.md). |

Every hardware fact behind the code is written down first, with how it was established, and
the code is written from those notes: [docs/CLEANROOM.md](docs/CLEANROOM.md) describes the
process, and [docs/PROVENANCE.md](docs/PROVENANCE.md) says where the code and the hardware
facts came from. `kernel/src/` and `libpvr/` are what is left of the earlier path (a few of
Intel's published GPL headers and a small client built on them), kept for the bring-up tools in
`tools/gen`, `tools/iso`, `tools/replay` and `tools/tex`; the current stack doesn't use them.

## Roadmap

| Release | What |
|---|---|
| v0.3.0 | OpenGL 3.1 and OpenGL ES 3.0 on the SGX545 ([released](https://github.com/The1TrueJoe/powervr_sgx/releases/tag/v0.3.0)) |
| v0.3.x | Fixes |
| v0.4.0 | The `.usse` firmware format with an assembler and a `usse` developer toolset ([#588](https://github.com/The1TrueJoe/powervr_sgx/issues/588)), one-command install for every core ([#589](https://github.com/The1TrueJoe/powervr_sgx/issues/589)), and the Mesa driver split per core |
| v1.0.0 | Once that settles, for the SGX545 |

Other cores come along as they reach each tier. [docs/CORES.md](docs/CORES.md) tracks them.

## Known issues

- Some Cedarview panels stay dark with `gma500`, Debian's kernel as well as ours. The test
  stick records why.
- Half-Life: Source and Portal show a black screen. GTA Vice City (reVC) runs at about 17 FPS, but
  its sun glare is far too bright ([#693](https://github.com/The1TrueJoe/powervr_sgx/issues/693)).
- On a Cedarview, PPSSPP runs at about 50 FPS and DuckStation draws correctly. Chromium is fully
  GPU-accelerated through ANGLE. Firefox runs WebGL on the GPU but blocklists WebRender, taking the
  GPU for an old Intel one. Setting `gfx.webrender.all` in `about:config` overrides that, but
  scrolling is slower than Firefox's software renderer for now
  ([#635](https://github.com/The1TrueJoe/powervr_sgx/issues/635)). Minecraft 1.17 and newer need
  OpenGL 3.2, which is in progress.
- The conformance failures still open are in the
  [v0.3.0 notes](docs/releases/v0.3.0.md#known-failures).

## Get involved

Four SGX cores are being worked on here at once, and each one needs people. Every core has a
tracking issue with what works, what's next as a checklist, the skills each item needs, and
how to start:

| Core | Hardware | Tier | Where to start |
|---|---|---|---|
| SGX545 | Cedarview, Clover Trail, CE5300 | Supported | [#559](https://github.com/The1TrueJoe/powervr_sgx/issues/559) |
| SGX530 | TI OMAP3, AM335x, AM3517 | Experimental | [#560](https://github.com/The1TrueJoe/powervr_sgx/issues/560) |
| SGX544 | Allwinner A31 and A83T, TI OMAP5 and AM57xx | Experimental | [#561](https://github.com/The1TrueJoe/powervr_sgx/issues/561) |
| SGX535 | Intel CE4100, Poulsbo (GMA 500) | Experimental | [#562](https://github.com/The1TrueJoe/powervr_sgx/issues/562) |
| SGX531 | MediaTek MT8377, MT6573, MT6575, MT6577 | Bring-up | [notes](docs/porting/cores/sgx531.md) |

No driver experience is needed to help. Running the test stick, trying a game, or testing a
board nobody has tried is just as useful as code.

- **Talk to us** in Discussions: in your core's category
  ([SGX545](https://github.com/The1TrueJoe/powervr_sgx/discussions/categories/sgx545),
  [SGX530](https://github.com/The1TrueJoe/powervr_sgx/discussions/categories/sgx530),
  [SGX544](https://github.com/The1TrueJoe/powervr_sgx/discussions/categories/sgx544),
  [SGX535](https://github.com/The1TrueJoe/powervr_sgx/discussions/categories/sgx535)),
  in [Show your hardware](https://github.com/The1TrueJoe/powervr_sgx/discussions/categories/show-your-hardware)
  for a device you'd like supported, or in
  [Testing reports](https://github.com/The1TrueJoe/powervr_sgx/discussions/categories/testing-reports).
- **Send code:** start with [CONTRIBUTING.md](CONTRIBUTING.md), the tiers in
  [docs/CORES.md](docs/CORES.md) and the porting guide, [docs/porting/](docs/porting/README.md).
  The SGX cores marked USSE there share the SGX545's instruction set, so most of a port is
  that core's facts and its platform glue.
- **No board?** Run the stack on the emulator, [tools/sgxemu](tools/sgxemu/README.md): the
  kernel driver and microkernel in a QEMU guest, or our GL driver and dEQP on a PC.
- **Report a bug** with the [bug template](https://github.com/The1TrueJoe/powervr_sgx/issues/new?template=bug.yml),
  and a security problem as [SECURITY.md](SECURITY.md) describes.

Everyone here follows the [code of conduct](CODE_OF_CONDUCT.md).

## Video decoding

Cedarview can decode H.264 in hardware for mpv, ffmpeg and other VA-API programs: install
`powervr-sgx-video` beside the driver, add Intel's decoder firmware, which you get yourself,
and boot with `gma500_gfx.msvdx=1`. It is experimental and off by default, plays through CPU
copies of the frames, and serves one program at a time: [docs/VIDEO.md](docs/VIDEO.md) has the
install, the firmware, the checks and the limits. The [VA-API driver and broker](video/README.md)
are in `video/`; Clover Trail's is in the source too
([#162](https://github.com/The1TrueJoe/powervr_sgx/issues/162)).

## Licensing

- `drm/` (the `powervr_sgx` kernel driver): GPL-2.0-only; its uAPI header is
  GPL-2.0-only WITH Linux-syscall-note, or MIT.
- `kernel/src/`: 18 header files, GPL-2.0, Imagination Technologies, as published by Intel.
- `libpvr/`: GPL-2.0-only (built against and generated from `kernel/src`'s headers).
- Everything else here (the microkernel, the Mesa driver, the tools, the test sticks): MIT.

Where the code and the hardware facts came from: [docs/PROVENANCE.md](docs/PROVENANCE.md).

Compatibility patches under `video/patches/` keep their upstream licenses. Each file carries
an SPDX line; the full texts are in [LICENSES/](LICENSES/).

## Thanks

To everyone who has tested, reported and contributed, and in particular to
[@servidorjarvis1-svg](https://github.com/servidorjarvis1-svg) for transform feedback, the
OpenGL ES 3.0 limits and occlusion counters, [@andrewd207](https://github.com/andrewd207) for
the SGX544 port and its instruction set, [@danilolc](https://github.com/danilolc) for the Wine,
page-flip and depth-buffer finds, and [@canteroman](https://github.com/canteroman) and the
testers on #72 for the game logs behind the speed work.

<a href="https://github.com/The1TrueJoe/powervr_sgx/graphs/contributors">
  <img src="https://contrib.rocks/image?repo=The1TrueJoe/powervr_sgx" alt="Contributors">
</a>

If this project brings an old machine of yours back to life, a star helps others find it.

<a href="https://star-history.com/#The1TrueJoe/powervr_sgx&Date">
  <img src="https://api.star-history.com/svg?repos=The1TrueJoe/powervr_sgx&type=Date" width="560" alt="Star history">
</a>
