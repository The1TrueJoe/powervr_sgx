# The cores

Five SGX cores are being worked on in this repository at the same time. They all live on
`dev`, in one kernel driver, one Mesa driver and one microkernel source: each core is a set
of table entries plus its own files, never a fork of the code. This page says where each
core stands, what its tier means, and the rules that keep work on one core from breaking
another.

## Support matrix

This table is generated from [data/cores.json](data/cores.json) by `tools/cores/gen.py`: edit
the data file, then run the script. The site and `powervr-sgx-detect` read the same file.

<!-- cores.json:matrix -->
| Core | Platforms | Tier | Kernel | Microkernel | Mesa, GL/ES level | Gating | Tests and expectations |
|---|---|---|---|---|---|---|---|
| SGX545 | A CE5300 board (rev 1.0.14); Cedarview, Atom N2600/N2800/D2500/D2550/D2700 (rev 1.0.13); Clover Trail, Atom Z2760 | **Supported** | Full: GEM, VM, scheduler, recovery, runtime PM | Ships in the firmware package | OpenGL 3.1, OpenGL ES 3.0 ([GL3.md](GL3.md)) | None: binds by default (Cedarview with `DRM_POWERVR_SGX_GMA500`) | `ukernel/golden/sgx545.sha256`; `drm/powervr_sgx/tests/` (KUnit, `pvrsgx_equiv_545.txt`); `mesa/src/gallium/drivers/sgx/ci/` (dEQP and piglit expectations) |
| SGX530 | An OMAP3630 board (rev 1.2.5); other TI OMAP3, AM335x and AM3517 untried | **Experimental** | Powers, identifies and runs the core; one memory context, so clients aren't isolated | Boots and runs jobs; image in the same source | OpenGL ES 2.0 subset through a host-tiled path (no TA yet); dEQP-GLES2 partly | `DRM_POWERVR_SGX_OF`, then `powervr_sgx.allow_unisolated=1` | `ukernel/golden/sgx530.sha256`; `ukernel/test_sgx530.py`; `mesa/tests/sgx_hwt530.c`; `tools/isa/hwt_out/sgx530/`; the `powervr-sgx-omap3630` build |
| SGX544 | Allwinner A31 (the port's board); TI OMAP5, AM57xx and Allwinner A83T untried | **Experimental** | Runs the A31's SGX544MP2 behind `powervr_sgx.sgx544=1` (#695); the OMAP4470's single core comes with #698 | Image in the same source, lowered to USSE2 (`ukernel/cores/sgx544`): the one-list TA/3D overlap build the board runs; the in-tree driver doesn't load it yet | OpenGL ES 2.0: the Gallium driver and winsys build the core's frames (`sgx_draw544.c`, `sgx_frame544*.c`) through the compiler's USSE2 backend (#610, #666); OpenGL ES 3.0 pieces behind `SGX_ES3=1`, not reported | `powervr_sgx.sgx544=1`, off by default | `ukernel/golden/sgx544.sha256`; `ukernel/test_usse2.py`; `meson test --suite sgx` (`sgx2_compiler`, `sgx_tex544`, `sgx_frame544`, `sgx_fprint`, `sgx_drawbench` on a fake device); `mesa/tests/sgx_tri544.c` and the other `*544.c` programs on the board |
| SGX535 | A CE4100 box (rev 1.2.1); Intel Poulsbo (GMA 500) and Oak Trail (GMA 600) untried | **Experimental** | Runs the core with a directory per client: renders and host-tiled transfers on a CE4100; GPU faults recovered | Boots and runs renders and transfers on a CE4100 | OpenGL ES 2.0 through the SGX530's host-tiled path: dEQP-GLES2 16,676 of 17,165 on a CE4100 | `DRM_POWERVR_SGX_SGX535`, then `powervr_sgx.sgx535=1` | `ukernel/golden/sgx535.sha256`; `drm/powervr_sgx/tests/` (KUnit, the core table); `mesa/tests/sgx_gles2_tri.c` and `sgx_gles2_fs.c` on the board; the x86 builds |
| SGX531 | An MT8377 tablet (rev 1.1.0); MT6513, MT6573, MT6575 and MT6577 untried | **Bring-up** | Powers, identifies and runs the core; one memory context, so clients aren't isolated | Runs 3D transfers and native TA and 3D jobs with the open image | OpenGL ES 2.0 with CPU vertex processing. Host tiling by default. Opt-in hardware tiling on MT8377 rev 1.1.0 | `DRM_POWERVR_SGX_OF`, then `powervr_sgx.allow_unisolated=1` and `powervr_sgx.sgx531=1`. Mesa `SGX_DEBUG=bringup,ta531` for hardware tiling | `ukernel/golden/sgx531.sha256`, `ukernel/test_sgx531.py`, `mesa/tests/sgx_hwt530.c`, host-tiled dEQP-GLES2, [native pixel readback](porting/cores/sgx531.md#native-render-jobs-c-2026-12-30) and [glmark2](porting/cores/sgx531.md#bringing-the-same-stream-to-mesa) |
<!-- /cores.json:matrix -->

The rest of Series5 and Series5XT is wanted: the SGX520 and SGX540 (USSE1), and the
SGX543 and SGX554, USSE2 cores like the SGX544 that will share its backend.
[CHIPS.md](CHIPS.md) lists the chips each one is in. A new board of a core that is already here is platform
glue and gets a note under [porting/cores/](porting/cores/), not a row.

## What the tiers mean

- **Supported.** Releases are about this core. Its packages are tested on real hardware
  before every release, a regression on it blocks the release, and every change to shared
  code passes its hardware gate before it merges. Today that is the SGX545 only.
- **Experimental.** Its code is on `dev` and ships in the same packages, off by default.
  It works for some things and is being built out. A regression on it is a bug to fix, but
  it never holds up a release. Release notes list it as experimental.
- **Bring-up.** The core is being identified and brought up. Whatever of it is on `dev`
  does nothing unless asked for, and nothing about it is promised.

A core that isn't supported is **gated**: the driver doesn't touch it unless a module
option asks for it. Where the core adds a PCI ID or a device tree match, that also sits
behind a Kconfig option that defaults to `n`. A user who installs the packages and sets
nothing gets the supported core and nothing else.

## Moving up a tier

### Bring-up to experimental

All of these, each with its evidence in the pull request:

1. A fact sheet, `docs/porting/cores/<core>.md`, with the core ID and revision read on the
   hardware (tagged as confirmed, with the date).
2. The kernel's core-table entry on `dev`, gated, with the KUnit core-table test updated,
   and a CI workflow that builds the module for the platform.
3. `ukernel/cores/<core>/`, an image that builds reproducibly, and its golden hash in
   `ukernel/golden/<core>.sha256`.
4. The microkernel booting on the hardware and answering a kick.
5. A first frame rendered by the GPU, read back from memory and compared, with a build log
   entry in [log/](log/BUILDLOG.md).
6. Someone with the hardware who tests changes to the core.

### Experimental to supported

All of these, and Joseph's agreement, recorded on this page and in the release notes:

1. **Conformance.** A full dEQP-GLES2 run completes with no GPU hang, and its
   expectation files (fails, flakes, skips) for the core are in the tree. Every GL or GL ES
   version the core claims has its suite triaged the same way.
2. **Isolation.** Clients are isolated from the firmware and from each other, as
   [AGENTS.md](../AGENTS.md) section 3.3 requires, with no opt-out module option.
3. **Robustness.** Recovery from a hung job, runtime PM, and a clean unbind, each tested
   on the hardware.
4. **Packages.** The core works from the release packages, and
   [INSTALL.md](INSTALL.md) says how to set it up.
5. **A hardware gate.** A documented gate (the tests and the board) that its tester runs
   on shared-code pull requests, kept up for a full release cycle.

A supported core that can't be gated through a release cycle (no hardware, no tester)
moves back to experimental.

## The shared-code rule

Shared code is the code every core runs: the core-independent parts of the kernel driver
(`drm/powervr_sgx/`), the Mesa driver and compiler (`mesa/src/`, `mesa/patches/`), the
microkernel (`ukernel/` apart from `ukernel/cores/<core>/` and the golden hashes), the
uAPI (`docs/uapi/`) and the ISA tools (`tools/isa/`). A core's own files are the ones
named for it (`sgx_draw530.c`, `ukernel/cores/sgx530/`, `drm/ci/omap3630*`) and its
entries in the tables. `.github/labeler.yml` holds the full list of paths, and labels each
pull request `core: <core>` or `core: shared` from it. CI follows the same list
(`tools/ci/cores_touched.py`): a pull request that touches only one core's files runs that
core's platform builds (x86 for the SGX545 and SGX535, ARM for the SGX530 and SGX544), and
one that touches anything shared runs them all.

**A change to shared code must not change any other core's output.**

- **Microkernel.** Every core's golden hash in `ukernel/golden/` stays identical. The
  `pr-gate` check rebuilds every image on every pull request. A pull request that
  changes a golden on purpose regenerates it (`python3 ukernel/golden/check.py <core>
  --write`) and says why in its description.
- **Kernel.** The SGX545's register and firmware-structure record
  (`drm/powervr_sgx/tests/pvrsgx_equiv_545.txt`) stays as it is, unless the pull request
  explains the change.
- **Mesa.** A compiler change that moves another core's shader output gives before and
  after instruction counts (`tools/usc/count.py`) and passes `meson test --suite sgx`.
- **Supported cores get a hardware gate.** A shared change runs on SGX545 hardware (a
  CE5300 board or a Cedarview machine) against the dEQP expectations in
  `mesa/src/gallium/drivers/sgx/ci/` before it merges. The pull request says whether it
  has been run. If you don't have the hardware, say so, and the maintainer runs it.
- **Experimental and bring-up cores** need no hardware gate from other contributors, but a
  shared change must still keep their builds and goldens passing.

## Releases and the roadmap

Releases are about the SGX545. The other cores ship in the same packages, marked
experimental, and never hold one up. [RELEASING.md](RELEASING.md) has the steps.

| Version | What it brings |
|---|---|
| v0.3.0 | OpenGL 3.1 and OpenGL ES 3.0 on the SGX545 |
| v0.3.x | Fixes |
| v0.4.0 | The new `.usse` firmware format, and cleanup, including splitting the Mesa driver per core |
| v1.0.0 | Once that settles |

## Adding a core

1. Open a "New SGX core" issue with your hardware and what you can already run on it.
2. Follow [porting/](porting/README.md): the stages, the test that shows each is done, and
   the traps.
3. Land the work on `dev` as you go, gated, as a bring-up core: short topic branches
   named `core/<core>/<topic>`, as [CONTRIBUTING.md](../CONTRIBUTING.md) describes.
4. Add the core's row to the matrix above, its paths to `.github/labeler.yml` and
   `.github/CODEOWNERS`, and its golden to `ukernel/golden/`.
