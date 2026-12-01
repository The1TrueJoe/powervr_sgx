<!-- SPDX-License-Identifier: MIT -->
# msvdx: the Clover Trail MSVDX decoder as a DRM render node

`msvdx.ko` (GPL-2.0-only) drives the MSVDX video decoder of Intel Clover Trail
(Atom Z2760). It is a separate module, not part of `powervr_sgx`: the decoder
lives in the same PCI function (`00:02.0`, `BAR0 + 0x90000`) but has its own
register window, firmware, MMU, storage and interrupt bit (19 of the display
interrupt latch; the SGX's is 18, and the single MSI is shared with it).

What it does:

- powers the video island (the P-Unit's APM block; ACPI does not do it) and
  enables the decoder clocks;
- has the SCU start the firmware (`0xDF` with a physically contiguous signed
  image once per boot, `0xDE` to restart) and waits for its signature;
- owns the two-level page tables and the RENDEC pages below 16 MiB, one
  directory per client;
- exposes a render node: create BOs (cached shmem, fixed device address),
  mmap them, submit firmware messages with the BOs they reach, wait with
  dma-fence semantics, export dma-buf;
- takes the decoder interrupt, clears the source and then the latch bit, and
  keeps a 10 ms poll as a safety net that counts what it rescues;
- on a firmware panic, restarts the decoder and fails the job.

The uAPI is in [`msvdx_drm.h`](msvdx_drm.h) (dual `GPL-2.0 WITH
Linux-syscall-note OR MIT`). It is a downstream interface for the VA driver in
[`video/clovertrail/`](../../video/clovertrail/), not a mainline media ABI:
V4L2 stateless is the shape a kernel submission would take.

## Build

```
make                                  # against /lib/modules/$(uname -r)/build
make KDIR=/path/to/linux-7.3.4        # against a specific tree
```

## Load

`powervr_sgx` first (the module checks that `00:02.0` is a bus master and takes
a runtime-PM reference on it), then `msvdx`, which probes `CORE_ID` and refuses
to touch the block if it is not the Clover Trail decoder.

Parameters: `fw_path` (default `msvdx/ved_ctp_signed.bin`), `use_irq`,
`rendec0_pages`/`rendec1_pages`. The firmware is Intel's signed image and is
not in this repository; see
[docs/MSVDX-CLOVERTRAIL.md](../../docs/MSVDX-CLOVERTRAIL.md) for where it comes
from, its hash, and what the module does without it.

## Provenance

Written for this port from scratch; no vendor code, binary or decompiler output
is copied in. The start-up sequence and the register behaviour were established
by watching the Windows driver on this tablet and confirming each step on the
hardware. The page above says how each fact was established; the register map
and the sequences are repeated in the module's comments.
