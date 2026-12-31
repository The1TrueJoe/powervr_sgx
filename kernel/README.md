# kernel/src

Headers from Intel's public GPL-2.0 release of the Cedarview PowerVR SGX545 DDK 1.7
(`1.7.862890`), as published by Intel (Imagination Technologies copyright). Eighteen files,
the ones `libpvr/` and the tools built on it include, and the one `drm/tools/gen_regs.py`
generates `drm/powervr_sgx/pvrsgx_regs.h` from.

The kernel module this release contained was the project's first driver. It was replaced by
`drm/powervr_sgx` and `ukernel/` and its sources are no longer in the tree; they stay in git
history. See `docs/PROVENANCE.md`.
