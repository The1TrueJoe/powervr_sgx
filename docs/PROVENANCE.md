# Provenance

Where the code and the hardware facts in this repository came from.

## What is here and who wrote it

The kernel DRM driver (`drm/powervr_sgx/`), the microkernel sources (`ukernel/`, `.usasm` and
`.usse`), the Gallium driver and winsys (`mesa/src/gallium/`), the compiler and the tools were
written for this project by Joseph Telaak and contributors. Not everything carries only that
header. These live files carry an Imagination Technologies copyright and GPL-2.0:

- `drm/powervr_sgx/pvrsgx_regs.h`, and `drm/tools/gen_regs.py`, which generates it from
  Imagination's published `sgx545defs.h` (kept in `kernel/src/services4/srvkm/hwdefs/`).
- The 18 header files in `kernel/src/`, from Intel's public GPL release (see History). The
  `libpvr/` client and the bring-up tools in `tools/gen`, `tools/iso`, `tools/replay` and
  `tools/tex` are built against them.

`video/clovertrail/` is a separate component with Intel Corporation copyrights (MIT, from
Intel's libva driver). Patches against Linux files keep their upstream headers. Other files
mention Imagination only by name.

## History

The project began on 2026-08-27 by importing Intel's publicly released GPL-2.0 DDK 1.7
(`1.7.862890`) kernel module and porting it to modern kernels. That tree was later replaced by
the new driver (`drm/powervr_sgx`) and the open microkernel (`ukernel/`). This change removes
the module sources; the 18 headers above stay for the tools that still use them. The full tree
stays in git history. It is Intel's public GPL release, not leaked material.

The dated notes under `docs/log/` (`entries/`, `data/`, `story/`) are the history as written at
the time and are left as they were. They describe work on the old tree and on the stock driver.

## Where hardware facts came from

- Register and behavior reads on our own boards.
- Command streams and data words captured from the stock driver running as a black box.
- Comparing our encodings with the stock compiler's output for the same shaders. These
  comparisons happened and are recorded; the compiler's code was not copied.
- The GPL kernel sources vendors published.
- Open projects, credited where used: [poulsback](https://github.com/ishad0w/poulsback), and
  img-sgx (next section).

## img-sgx

A public SGX535 project, img-sgx, was used as a lead for some SGX530 work in late 2026. It was
later found to cite leaked headers. Every fact taken from it is marked `[L: img-sgx]` in
`docs/STATE.md`. Each is re-confirmed by our own board probes or removed; the work is in
[#804](https://github.com/The1TrueJoe/powervr_sgx/pull/804) and tracked in
[#805](https://github.com/The1TrueJoe/powervr_sgx/issues/805).

## What is not here

No closed binaries, no closed userspace code, no DDK userspace, and no material from the 2014
leak that we know of; the img-sgx audit above is how the one possible path in is being closed. The oracle tools (`tools/usse2/`) run a vendor compiler that the user supplies on their
own machine; nothing of it is shipped.

## Contributing

Don't submit code or values from leaked or closed sources. Say where each fact came from
(a board probe, a capture, a published GPL source) in the commit or the doc that records it.
