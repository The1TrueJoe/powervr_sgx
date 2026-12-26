# SGX535: gate 2a, the first writes, on the CE4100

**2026-12-24 19:17 UTC. A CE4100 box on Linux 7.3.3, the boot that passed gate 1. The first
writes to the GPU: clocks, the reset, the BIF directory lists, then the core back in reset.**

## The run

```text
modprobe powervr_sgx enable_sgx535=1 bringup_gate=2
```

powervr_sgx from `sgx535-bringup` at d22cf078. After gate 1's identity and state lines,
`bif_bringup()` saved `CLKGATECTL`, forced every unit's clock on, and ran `pvrsgx_reset()`:
BRN_23944's BIF pause, the soft reset, every list cleared, list 0 on the scratch directory
with the fault loop, `BANK0`'s EDM index at 15, list 15 on the firmware directory, list 0 on
the idle directory, an invalidate, and the units out of reset. It logged:

```text
SGX535 after reset: CLKGATESTATUS 0x00111111 SOFT_RESET 0x00000000 BIF_CTRL 0x00000000 BANK0 0x0000000f list 0 0x01bbc000 list 15 0x01bc5000 BIF_INT_STAT 0x00000000 BIF_FAULT 0x00000000 MEM_REQ_STAT 0x00000000
```

Then it paused the BIF, reset everything, cleared `BIF_CTRL`, `BANK0` and every list, and put
`CLKGATECTL` back. The probe returned `-ENODEV`, the function went back to disabled, and the
module unloaded. No warning, no oops.

## What it settles

- Gate 2a is passed: every pass condition in
  [sgx535-gate2.md](../../porting/cores/sgx535-gate2.md) held.
- The host's `CLKGATECTL` is enough to start every unit's clock: `CLKGATESTATUS` came up
  0x00111111. Nothing at the CE4100's clock controller held the core off after the stock
  system had run.
- The SGX545's sixteen-list BIF set-up is right for the SGX535: `BANK0` and lists 0 and 15
  read back as written.
- BRN_23944's pause runs without trouble. No fault was pending, so its clear-fault branch
  and the reset's fault loop didn't run.

## Decided the same day

BRN_23410's fallback is option 1: gate 5 tries the SGX545's TA routing first, and if the
TA trips the erratum, the EDM's list follows the client during the TA with the firmware
heaps shared and EDM-protected, as on the SGX530.

## Next

Gate 2b, the first translation: the 2D core as the requestor, a deliberate fault on an
unmapped window, then a fill through a page mapped on list 15, then the EDM-protect test.
It needs the 2D's registers in the driver behind `bringup_gate=3`.
