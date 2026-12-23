<h1 align="center">powervr_sgx</h1>

<p align="center">
  <strong>Open graphics for the PowerVR SGX.</strong><br>
  A Linux kernel driver, an open GPU microkernel and a Mesa OpenGL driver, with no binary blobs.
</p>

<p align="center">
  <a href="https://github.com/The1TrueJoe/powervr_sgx/releases/latest"><img alt="Latest release" src="https://img.shields.io/github/v/release/The1TrueJoe/powervr_sgx?style=flat-square&color=d24a0f&label=release"></a>
  <a href="https://telaak.dev/powervr_sgx/install/"><img alt="Debian 13 apt repository" src="https://img.shields.io/badge/apt-Debian%2013-1d5fd1?style=flat-square"></a>
  <a href="https://github.com/The1TrueJoe/powervr_sgx/actions/workflows/apt-repo.yml"><img alt="Site and apt repository" src="https://img.shields.io/github/actions/workflow/status/The1TrueJoe/powervr_sgx/apt-repo.yml?style=flat-square&label=pages"></a>
  <a href="#licensing"><img alt="License: MIT and GPL-2.0" src="https://img.shields.io/badge/license-MIT%20%2B%20GPL--2.0-555?style=flat-square"></a>
</p>

<p align="center">
  <a href="https://telaak.dev/powervr_sgx/"><b>Website</b></a> ·
  <a href="https://telaak.dev/powervr_sgx/docs/">Docs</a> ·
  <a href="https://telaak.dev/powervr_sgx/install/">Install</a> ·
  <a href="https://telaak.dev/powervr_sgx/status/">Status</a> ·
  <a href="https://github.com/The1TrueJoe/powervr_sgx/releases">Releases</a> ·
  <a href="https://github.com/The1TrueJoe/powervr_sgx/discussions">Discussions</a>
</p>

<p align="center">
  <img src="docs/log/img/2026-11-02-0700-mc-ours.png" width="49%" alt="Minecraft 1.7.10 drawn by the open stack on a CE5300 board">
  <img src="docs/log/img/2026-11-04-0315-xorg-dri3-glxgears-scanout.png" width="49%" alt="glxgears under Xorg with DRI3, read back from scanout">
</p>
<p align="center"><sub>Frames read back from the GPU: Minecraft on a CE5300 board, and glxgears under Xorg.</sub></p>

This is an out-of-tree driver stack for the PowerVR **SGX** GPUs, all built from this
repository. It brings hardware 3D to old Intel Atom netbooks and nettops with **Cedarview**
graphics (GMA 3600/3650) and to **Intel Atom CE5300** boards. The **SGX530**, **SGX544** and
**SGX535** are being brought up beside it ([the cores](docs/CORES.md)). No Intel or
Imagination binary is needed anywhere: not in the kernel, the firmware or userspace.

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
to remove it all again.

## What works

| GPU | Hardware | Status |
|---|---|---|
| SGX545 | Intel Cedarview: Atom N2600, N2800, D2500, D2550, D2700 | **Supported.** Debian 13 packages |
| SGX545 | Intel Atom CE5300 / CE5310 | **Supported** |
| SGX545 | Intel Clover Trail: Atom Z2760 | **Works**, tested on an HP ElitePad 900; manual setup ([notes](https://github.com/The1TrueJoe/powervr_sgx/blob/dev/docs/porting/cores/clovertrail.md)) |
| SGX530 | TI OMAP3 (OMAP3430, OMAP3630, DM3730), AM335x, AM3517 | **Experimental**, off by default: OpenGL ES 2.0 in part, on an OMAP3630 board ([notes](docs/porting/cores/sgx530.md)) |
| SGX544 | Allwinner A31, A83T; TI OMAP5, AM57xx | **Experimental**: being ported, not in the packages yet |
| SGX535 | Intel CE4100, Poulsbo (GMA 500) | **In bring-up** on a CE4100 |
| SGX540, SGX543, SGX554 | TI OMAP4, and others | Wanted: see [Contributing](#contributing) |

[docs/CORES.md](docs/CORES.md) has each core's state, what the tiers mean, and how a core
moves up.

On the SGX545:

- **OpenGL 2.1 and OpenGL ES 2.0**, with EGL, GBM, GLX and DRI3, in 64-bit and 32-bit programs.
- **Desktops:** Xorg with glamor and Xfce, on the GPU.
  When one program hangs the GPU, the driver recovers it and the desktop keeps running.
- **Coming:** OpenGL ES 3.0, then OpenGL 3.1 ([docs/GL3.md](https://github.com/The1TrueJoe/powervr_sgx/blob/dev/docs/GL3.md)), and hardware
  H.264 video decoding on Cedarview.

## Results

Measured on a CE5300 board, against Intel's own Linux driver for this GPU:

| | This driver | Intel's driver |
|---|---|---|
| dEQP-GLES2 tests passed (the same Mesa on each kernel driver and microkernel) | **16,587**, with 0 GPU hangs | 16,566 |
| One render job, submit to finish | **315 µs**, one interrupt | 344 µs, three interrupts |
| Minecraft 1.7.10, standing in a world | **12.6 to 13.4 FPS**, 64-bit Java on desktop OpenGL | 12.8 FPS, 32-bit Java through a GL-to-GLES translator |
| Desktop OpenGL and X11 | **Yes** | No: OpenGL ES on a bare framebuffer only |

Minecraft also runs in its world for 15 minutes without a single GPU recovery.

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
| Red Eclipse 1.6 | In dev: draws correctly, 8 FPS with its occlusion queries and 15 to 16 with `oqfrags 0` (#75) |
| SuperTuxKart | 15 to 20 FPS |
| Call of Duty (Wine), PCSX-R with its OpenGL plugin | Run |
| Half-Life: Source | Reaches the menu, then crashes loading a map (#72) |

Something wrong in a game? Open a [bug report](https://github.com/The1TrueJoe/powervr_sgx/issues/new?template=bug.yml).
Results and benchmarks go in [Show and tell](https://github.com/The1TrueJoe/powervr_sgx/discussions/categories/show-and-tell),
and questions in [Q&A](https://github.com/The1TrueJoe/powervr_sgx/discussions/categories/q-a).

## Installing

The packages come from the apt repository above and stay up to date with `apt upgrade`. They
are also on the [Releases page](https://github.com/The1TrueJoe/powervr_sgx/releases) as `.deb`
files. Debian's own kernel and Mesa stay installed, so the boot menu always has a way back.
The whole guide, with checking your GPU first, is [docs/INSTALL.md](docs/INSTALL.md) and
[on the website](https://telaak.dev/powervr_sgx/install/).

## Trying it without installing

[docs/TESTING-CEDARVIEW.md](docs/TESTING-CEDARVIEW.md) walks you through the test USB stick:
write it, boot your Cedarview computer from it, and attach the results file to
[issue #5](https://github.com/The1TrueJoe/powervr_sgx/issues/5). Nothing is installed.

## Known issues

- Some Cedarview panels stay dark with `gma500`, Debian's kernel as well as ours. The test
  stick records why.
- Half-Life: Source and Portal show a black screen, and GTA Vice City doesn't render yet.
- PPSSPP, DuckStation, and GPU acceleration in Firefox and Chrome need OpenGL ES 3.0 or
  OpenGL 3, which are in progress. Minecraft 1.17 and newer need OpenGL 3.2, which isn't
  planned.
- The full list is in [docs/MAIN-MERGE.md](docs/MAIN-MERGE.md#known-issues-to-state-with-the-merge).

## Get involved

Four SGX cores are being worked on here at once, and each one needs people. Every core
has a tracking issue with what works, what's next as a checklist, the skills each item
needs, and how to start:

| Core | Hardware | Tier | Where to start |
|---|---|---|---|
| SGX545 | Cedarview, Clover Trail, CE5300 | Supported | [#559](https://github.com/The1TrueJoe/powervr_sgx/issues/559) |
| SGX530 | TI OMAP3, AM335x, AM3517 | Experimental | [#560](https://github.com/The1TrueJoe/powervr_sgx/issues/560) |
| SGX544 | Allwinner A31 and A83T, TI OMAP5 and AM57xx | Experimental | [#561](https://github.com/The1TrueJoe/powervr_sgx/issues/561) |
| SGX535 | Intel CE4100, Poulsbo (GMA 500) | Bring-up | [#562](https://github.com/The1TrueJoe/powervr_sgx/issues/562) |

No driver experience is needed to help: running the test stick, or a test on a board
nobody has tried, is just as useful. Talk to us in Discussions, in your core's category
([SGX545](https://github.com/The1TrueJoe/powervr_sgx/discussions/categories/sgx545),
[SGX530](https://github.com/The1TrueJoe/powervr_sgx/discussions/categories/sgx530),
[SGX544](https://github.com/The1TrueJoe/powervr_sgx/discussions/categories/sgx544),
[SGX535](https://github.com/The1TrueJoe/powervr_sgx/discussions/categories/sgx535)),
in [Show your hardware](https://github.com/The1TrueJoe/powervr_sgx/discussions/categories/show-your-hardware)
for a device you'd like to see supported, or in
[Testing reports](https://github.com/The1TrueJoe/powervr_sgx/discussions/categories/testing-reports)
for results. [docs/CORES.md](docs/CORES.md) says where each core stands and how it moves up.

## Contributing

Contributions are welcome, including support for other PowerVR SGX cores. Start with
[CONTRIBUTING.md](CONTRIBUTING.md), the cores and their tiers in [docs/CORES.md](docs/CORES.md),
and the porting guide, [docs/porting/](docs/porting/README.md).

## For developers

| Part | Where | What it is |
|---|---|---|
| Kernel driver | [`drm/`](drm/) | `powervr_sgx`, a new DRM driver (GEM, VM, a `drm_sched` job queue, runtime PM, devcoredump). On Cedarview it takes the GPU over from `gma500` through an auxiliary device. |
| Firmware | [`ukernel/`](ukernel/) | An open microkernel for the GPU's embedded processor, written in USSE assembly and built with our own assembler. It replaces Imagination's microkernel. |
| GL driver | [`mesa/`](mesa/) | `sgx`, a Mesa gallium driver with a NIR to USSE compiler, kept as a patch series on Mesa 26.2.5. |
| Packages | [`.github/workflows/`](.github/workflows/) | Debian 13 packages built in CI: `mesa-sgx`, `sgx545-firmware`, and a kernel for Cedarview. |
| Test sticks | [`kit/`](kit/) | The live Debian USB image for Cedarview testers. |
| Tools | [`tools/`](tools/) | The ISA assembler and disassembler, the offline microkernel emulator, decoders, frame and blit generators, and hardware tests. |
| Website | [`site/`](site/) | The project website, built with Astro from this README and `docs/`, and published with the apt repository. |
| Documentation | [`docs/`](docs/) | The hardware as we understand it ([ISA](docs/ISA.md), [state](docs/STATE.md), [microkernel](docs/UKERNEL.md), [uAPI](docs/UAPI.md)), [performance](docs/PERF.md), and the [build log](docs/log/BUILDLOG.md). |

The cores marked USSE in [docs/porting/](docs/porting/README.md) share an instruction set with
the SGX545, so most of a port is that core's facts and its platform glue. One kernel driver,
one Mesa driver and one microkernel source cover the family: a new core is added as data, not
as a copy of the code.

`kernel/` and `libpvr/` are the earlier path: Intel's GPL DDK kernel driver (`pvrsrvkm`)
ported to modern Linux, and our own client library. The current stack doesn't use them.

## Licensing

- `drm/` (the `powervr_sgx` kernel driver): GPL-2.0-only; its uAPI header is
  GPL-2.0-only WITH Linux-syscall-note, or MIT.
- `kernel/src/`: GPL-2.0, Imagination Technologies, as published by Intel.
- `libpvr/`: GPL-2.0-only (built against and generated from `kernel/src`'s headers).
- Everything else here (the microkernel, the Mesa driver, the tools, the test sticks): MIT.

Compatibility patches under `video/patches/` retain their upstream licenses.

## Cedarview H.264 decoding

The optional [VAAPI driver and broker](video/README.md) use the separately
proposed gma500 MSVDX host. They support CPU-copy playback; direct import
additionally needs NV12 SGX sampling and the player compatibility change.
Firmware is supplied separately and the private kernel interface is opt-in.
