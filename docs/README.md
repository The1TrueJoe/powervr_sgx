# docs

What the SGX545 does, as learned from the stock driver running as a black box and proving each finding on a CE5300 board.
Each document tags its claims by evidence: the stock compiler's output, capture diffs, or hardware.
Where the code and the facts came from: [PROVENANCE.md](PROVENANCE.md).
The project site renders these same files: https://telaak.dev/powervr_sgx/docs/

## Using it

| Document | Covers |
|---|---|
| [INSTALL.md](INSTALL.md) | Installing on Debian 13: `apt install powervr-sgx`, the apt repository, upgrading, removing it again, and the pieces one by one |
| [CHIPS.md](CHIPS.md) | Which chip do I have? Every chip with an SGX that we know, its PCI ID or device tree name, and the detection tool |
| [devices/cedarview.md](devices/cedarview.md) | Installing on a Cedarview netbook or nettop |
| [devices/ce5300.md](devices/ce5300.md) | Installing on a CE5300 board, with DKMS |
| [devices/clovertrail.md](devices/clovertrail.md) | Installing on a Clover Trail tablet |
| [devices/omap3.md](devices/omap3.md) | The SGX530 of TI OMAP3 boards, experimental |
| [devices/allwinner.md](devices/allwinner.md) | The SGX544 of Allwinner A31 and A83T boards, experimental |
| [devices/ce4100.md](devices/ce4100.md) | The SGX535 of the CE4100 (Logitech Revue), in bring-up |
| [TESTING-CEDARVIEW.md](TESTING-CEDARVIEW.md) | The test USB stick for Cedarview computers: nothing to install, one results file to send |
| [PERF.md](PERF.md) | The performance suite, the new stack against the old, and every result so far |
| [PIGLIT.md](PIGLIT.md) | Building and running piglit for desktop GL, and what setting it up taught us |
| [MAIN-MERGE.md](MAIN-MERGE.md) | The checklist for merging the open stack into `main`, with the known issues |
| [CORES.md](CORES.md) | The cores: where each stands (generated from [data/cores.json](data/cores.json)), what its tier means, and the rules for changes to shared code |

## The hardware

| Document | Covers |
|---|---|
| [CLEANROOM.md](CLEANROOM.md) | How spec and implementation are kept apart, and which roles may read what |
| [CLEANROOM-COVERAGE.md](CLEANROOM-COVERAGE.md) | Which doc section states each hardware fact the shipped code uses, and the facts the docs still need |
| [NOTES.md](NOTES.md) | Services bridge, heaps, the two kicks per frame, capture and replay |
| [STATE.md](STATE.md) | TA/3D render state: VDM stream, ISP/TSP words, PBE, textures, ZLS |
| [PDS.md](PDS.md) | The PDS instruction set and the DOUT words that start USSE tasks |
| [ISA.md](ISA.md) | The USSE shader instruction set, hardware constants, the USP container; a summary of USSE2 (SGX544), whose fact sheet is [porting/cores/usse2-isa.md](porting/cores/usse2-isa.md) |
| [SRVINIT.md](SRVINIT.md) | Microkernel bring-up without `libsrv_init` |
| [TEX.md](TEX.md) | Texture memory layout, uploads, render to texture, depth/stencil (ZLS), presentation to fb0 |
| [GEN.md](GEN.md) | Generating a whole frame from code (`tools/gen`) |
| [GL3.md](GL3.md) | OpenGL 3.0-3.2 feature by feature: what the hardware does, what the driver emulates, the tests still to run |
| [UAPI.md](UAPI.md) | Draft of the `powervr_sgx` DRM driver's uAPI: ioctls, client commands, heaps, threat model ([header](uapi/powervr_sgx_drm.h), [commands](uapi/powervr_sgx_cmd.xml), [rev 3](uapi/rev3-commands.md)) |
| [VIDEO.md](VIDEO.md) | Hardware H.264 decoding on Cedarview, for users: install, firmware, turn it on, check, play |
| [MSVDX.md](MSVDX.md) | Cedarview MSVDX host and its VA-API userspace: provenance, trust boundary, presentation |
| [MSVDX-CLOVERTRAIL.md](MSVDX-CLOVERTRAIL.md) | Clover Trail MSVDX: `drm/msvdx/`, the psb_video port, start-up and how each step was established, what is measured, firmware |
| [porting/kernel.md](porting/kernel.md) | Bringing `powervr_sgx` up on a new SGX core or board: the stages, the tests that show each, the traps |
| [log/](log/BUILDLOG.md) | The build log: how all of the above was found, with frames and data |

## The drivers and the microkernel

| Document | Covers |
|---|---|
| [DRM-DRIVER.md](DRM-DRIVER.md) | `powervr_sgx`, the DRM render driver: how it boots the GPU and runs submitted jobs |
| [KERNELS.md](KERNELS.md) | The kernels the driver runs on (Linux 6.8 or newer), the API changes the out-of-tree build bridges, and why Cedarview needs our kernel |
| [WINSYS.md](WINSYS.md) | The Mesa winsys: one frame recorder over two kernel drivers |
| [UKERNEL.md](UKERNEL.md) | The open USSE microkernel: what it does on the GPU and how the host talks to it |
| [USSE-FORMAT.md](USSE-FORMAT.md) | The `.usse` firmware file the driver loads: format 1, its header, tables, checks and versioning |
| [UKERNEL-DECISIONS.md](UKERNEL-DECISIONS.md) | The microkernel's recorded decisions: license, build, host interface |
| [UKERNEL-TOOLING.md](UKERNEL-TOOLING.md) | Microkernel tooling for the whole SGX family: core configs and the assembler |
| [UKFW-FEATURES-MIGRATION.md](UKFW-FEATURES-MIGRATION.md) | Moving the shipped microkernel to per-job completion interrupts |
| [COMPILER-GL3.md](COMPILER-GL3.md) | What the shader compiler needs past GLES 2.0, feature by feature |
| [MESA-LAYOUT.md](MESA-LAYOUT.md) | Where the Mesa driver's code lives per core and per instruction set, how a new core plugs in, and the steps to get there |
| [MSVDX-USERSPACE.md](MSVDX-USERSPACE.md) | The Cedarview MSVDX host and how decoded video reaches the screen |

## Upstream and releases

| Document | Covers |
|---|---|
| [PROVENANCE.md](PROVENANCE.md) | Who wrote what, where the hardware facts came from, and what is not here |
| [UPSTREAM-READINESS.md](UPSTREAM-READINESS.md) | What has to be true before the stack goes to upstream review |
| [COMPILER-UPSTREAM.md](COMPILER-UPSTREAM.md) | The shader compiler checked against Mesa's expectations |
| [DRIVER-UPSTREAM.md](DRIVER-UPSTREAM.md) | The gallium driver and winsys checked the same way |
| [RELEASING.md](RELEASING.md) | Making a release: the tag, the packages, the apt repository and the site |
| [releases/](releases/) | The notes for each release |
