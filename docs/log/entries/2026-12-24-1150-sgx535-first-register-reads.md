# SGX535: the first register reads on the CE4100

**2026-12-23 and 2026-12-24 UTC. A CE4100 box. Read-only: PCI configuration space, then eight
named SGX registers. Nothing was written to the GPU, and no SGX driver was loaded.**

## Step 0, the stock system (2026-12-23)

From an unprivileged shell on the box's own system, with its vendor stack running the core:
the GPU function's sysfs attributes and the first 64 bytes of its configuration header.

- 8086:2e5b at 01:02.0, PCI revision 0x02, class 0x038000, subsystem 0000:0000.
- BAR 0: 32-bit memory, 16 MiB, at 0xdc000000. BAR 1: 32-bit memory, 256 bytes.
- No capability list, so no PCI power management and no MSI. INTA, routed by the stock
  kernel to IRQ 24.
- The vendor stack's version file names SGX revision 1.2.1 (vendor-reported, not a read).

## Steps 1 to 4, Linux 4.14 (2026-12-24)

Linux 4.14, i686, handed over in RAM from the stock system after its vendor stack had run
the core. Step 1 read PCI configuration space only: the same function, revision and BARs,
the bridge at 00:01.0, and the command register at 0x0002 (memory decoding on, left by the
stock system). No interrupt is routed until a driver enables the function.

The register reads were busybox `devmem`, 32-bit, at BAR 0 plus the offset, one at a time:
`CORE_ID` alone first, then `CORE_REVISION`, then the six the board plan calls safe before
a reset.

| Register | Value |
|---|---|
| `CORE_ID` (0x0010) | 0x01130000 |
| `CORE_REVISION` (0x0014) | 0x00010201 |
| `CLKGATECTL` (0x0000) | 0x00000000 |
| `CLKGATESTATUS` (0x0004) | 0x00000000 |
| `SOFT_RESET` (0x0080) | 0x00000000 |
| `EVENT_STATUS` (0x012c) | 0x20000000 |
| `EVENT_HOST_ENABLE` (0x0130) | 0x00000000 |
| `BIF_CTRL` (0x0c00) | 0x00000000 |

## What it settles

- The core is the SGX535 at revision 1.2.1, as the vendor stack said. BRN_22934,
  BRN_23944 and BRN_23410 apply. The driver's BRN_23944 handling (the BIF paused and a
  pending fault cleared before a soft reset) is needed here, and the BRN_23410 design
  question in the fact sheet is now live.
- The register interface answers with every unit's clock off and every unit out of reset.
  The vendor stack had gated the units' clocks, not reset them. Gate 2 forces the clocks
  on (`CLKGATECTL` 0x00111111) before the reset, which this state calls for.
- Every value fits the GPL header's layout, so the register map holds for the next gate.

## Next

Gate 2a, the reset and the directory lists, needs a kernel that can host the driver (7.x)
and Joseph's go-ahead for the first writes. The facts are in
[sgx535.md](../../porting/cores/sgx535.md#board-readings).
