---
name: New SGX core
about: Propose support for another PowerVR SGX core
title: "Core: SGX"
labels: new-core
---

**Hardware**
- Device or board:
- SoC or chipset:
- SGX core and revision (from `dmesg`, a register read, or documentation; say which):

**What you can already run on it**
<!-- For example: the display works with an upstream driver; you can read the GPU's
core ID register; another driver ran on it. -->

**Which parts you'd like to work on**
- [ ] Kernel (core table, platform glue)
- [ ] Microkernel configuration
- [ ] Mesa
- [ ] Testing only

**Anything else we should know**

Please read [CONTRIBUTING.md](https://github.com/The1TrueJoe/powervr_sgx/blob/dev/CONTRIBUTING.md)
first, especially the rule about vendor code and binaries.
[docs/CORES.md](https://github.com/The1TrueJoe/powervr_sgx/blob/dev/docs/CORES.md) says how a
core lands on `dev` (gated, as a bring-up core) and the bars it passes to become experimental
and then supported. The stages are in
[docs/porting/](https://github.com/The1TrueJoe/powervr_sgx/blob/dev/docs/porting/README.md).
