# SGX535 board plan: the first probes on the CE4100

What to run, in order, once the CE4100 board runs a kernel we can develop against. The
facts behind each step are in [sgx535.md](sgx535.md). Every step is read-only until step
5, and each has a stop condition. A stop means: write down what was seen, leave the board
as it is, and report. Don't retry a step that hung the board.

## Before anything

- **The board lock.** No GPU access without the board's lock file, created by whoever
  coordinates the board. One session drives the board at a time.
- **A way back.** A serial console or netconsole that shows a kernel log from early boot,
  and a way to power-cycle the board. Boot test kernels from RAM; never write the board's
  flash.
- **After an oops or a GPU wedge:** stop and report. No `reboot -f`, no sysrq. A plain
  `reboot` only on a healthy system.
- **No unit register while its clock is gated.** With `CLKGATECTL` 0, a read of
  `USE_CODE_BASE_0` (0x0a0c) never returned and took the CE4100 off the network
  (2026-12-24). The registers [sgx535.md](sgx535.md#the-vendor-stacks-init-state) lists
  answered in that state; anything else is read through the driver, after it has forced
  the clocks on.
- **What the kernel must provide:** a 32-bit x86 kernel with `CONFIG_PCI`, `CONFIG_DRM`,
  `CONFIG_DEBUG_FS`, module loading, and the GPU's PCI function enumerated with its BAR 0
  assigned and an interrupt routed. `powervr_sgx` is built for it with
  `CONFIG_DRM_POWERVR_SGX_SGX535=y` (by CI or the kernel session, not on a laptop).

## Step 0: the vendor system, before our kernel runs (no GPU access)

The board's stock system gives an unprivileged shell. What it can read answers most of
step 1 before anything else boots: the GPU function's sysfs attributes and `resource`
file (BAR 0's size, so whether gate 2b can use the 2D core), the first 64 bytes of its
configuration header, `/proc/interrupts`, `/proc/iomem`, and which vendor driver binds
the function. The vendor stack's own version report names an SGX revision; record it as
vendor-reported, not as a register read. It is **Board** only once step 3 reads
`CORE_REVISION`.

Never open `/dev/mem` or `/dev/devmem` from this shell, even where it is world-writable:
that is GPU and flash-controller MMIO under a live vendor driver. No module loads, no
writes.

Stop if: the GPU function isn't 8086:2e5b, or BAR 0 is unassigned or under 0x4000.

## Step 1: what the bus says (no GPU access)

Only PCI configuration space and the kernel's own records:

```text
lspci -nn
lspci -nn -vvv -s <the GPU function>
cat /sys/bus/pci/devices/<the GPU function>/resource
cat /proc/interrupts
dmesg | grep -i -e 2e5b -e pci
```

Expect 8086:2e5b, PCI revision 2, class 0x0380, at 01:02.0 (mainline's CE4100 device
tree), a memory BAR 0 of at least 16 KiB, and its interrupt on the second IO-APIC's pin 0. Record the revision ID, every
BAR with its size, the interrupt line, and the capabilities (power management, MSI).

Stop if: the function isn't there, BAR 0 is unassigned or under 16 KiB (0x4000, the
driver's minimum), or no interrupt is routed. Report the output; the kernel session owns
the fix.

## Step 2: the clocks and power, from what is already known (no GPU access)

Before the first register read, find out whether the SGX is clocked and out of reset
when Linux runs. A read of a gated core can hang the bus.

- Does the boot firmware or the kernel session's kernel say anything about the graphics
  clock or the clock and reset controller (8086:2e52)? Record it.
- If the vendor's stack ever ran 3D on this board under this firmware, the core was
  clocked then. That's evidence, not proof, for a cold boot.

Stop if: there is a known clock gate for the SGX that nothing turns on. Report it; the
first read waits until the kernel session can turn the clock on.

## Step 3: the core id and revision (two register reads)

Load the driver with `enable_sgx535=1`. Without it the driver logs that it skipped the
SGX535 and returns before it enables the PCI function. With it, it reads `CORE_ID`
(0x0010) and `CORE_REVISION` (0x0014), logs them, and stops; nothing is written to the
GPU. The PCI core enables the function's memory decoding and bus mastering, which are
configuration-space writes.

```text
modprobe powervr_sgx enable_sgx535=1 bringup_gate=1
dmesg | grep powervr_sgx
```

Expect `SGX535 core id 0x01130000 revision 0x000102xx: this driver can't run an SGX535
yet; not touching it further`. The revision picks the errata:

- 1.2.6 (0x00010206): BRN_22934 only. The SGX545's BIF routing holds.
- 1.2.1 (0x00010201), 1.1.3, 1.1.2: also BRN_23944 (the reset) and BRN_23410 (the TA on
  the EDM's directory list): the design question in [sgx535.md](sgx535.md), "Errata".
- Anything else: a revision the GPL headers don't list. Record it.

Stop if:

- the board hangs or stops answering: power-cycle, and report. The core isn't clocked
  (step 2), and no further reads until that's fixed.
- both values are 0 or 0xffffffff: nothing decodes the window, or the core is off.
  Report; don't retry.
- `CORE_ID` isn't 0x0113xxxx: this isn't the SGX535 the tables describe, or the window
  isn't at BAR 0's start. Report the values.
- the log says "no interrupt": step 1's routing. Report.

## Step 4: the state before a reset (six register reads)

The same module load logs, in the same pass, the registers that are safe to read before
a reset ([kernel.md](../kernel.md), stage 2), at the SGX535's offsets:

```text
SGX535 before reset: CLKGATECTL ... CLKGATESTATUS ... SOFT_RESET ... EVENT_STATUS ... EVENT_HOST_ENABLE ... BIF_CTRL ...
```

| Register | Offset | What to look for |
|---|---|---|
| `CLKGATECTL` | 0x0000 | 2-bit fields at b0 (2D), b4 (ISP), b8 (TSP), b12 (TA), b16 (DPM), b20 (USE), and b24; other bits 0 |
| `CLKGATESTATUS` | 0x0004 | bits only at b0, b4, b8, b12, b16, b20 |
| `SOFT_RESET` | 0x0080 | bits only in b0-6 |
| `EVENT_STATUS` | 0x012c | whatever the firmware left; a set b31 means an event is pending |
| `EVENT_HOST_ENABLE` | 0x0130 | 0 if nothing enabled the GPU's interrupt |
| `BIF_CTRL` | 0x0c00 | MMU bypass bits in b8-16 |

Record every value in [sgx535.md](sgx535.md) with the date and board. A bit set where the
header has no field means a register map we don't understand: stop before any write.

Stop if: a value contradicts the header's layout as above. Nothing else is read, and no
register sweep is ever run on this board.

## Step 5: the first writes (needs code and Joseph's go-ahead)

The driver doesn't run an SGX535. What comes next, each its own gate
([sgx535.md](sgx535.md), "Bring-up gates"):

1. **MMU and BIF** ([sgx535-gate2.md](sgx535-gate2.md)). Gate 2a is in the code: load
   with `powervr_sgx.enable_sgx535=1 bringup_gate=2` and the driver runs the reset sequence (BRN_23944's
   BIF pause and fault clear first), sets list 0 on an empty directory and list 15 on the
   microkernel's, logs them read back, and puts the core back in reset. Gate 2b, one
   mapped page read and one unmapped page faulting with its address in `BIF_FAULT`
   b12-31 and a requestor in `BIF_INT_STAT` b0-13, will drive the 2D core from the host
   (it needs BAR 0 of at least 0x8000: note the size in step 1).
   Stop if: the reset doesn't come back (`SOFT_RESET` stays set), a list doesn't read
   back, or a fault names an address no one mapped or unmapped.
2. **Microkernel load and start.** `sgx535_ukernel.bin` (`ukernel/build.py sgx535`),
   started by `EVENT_KICK` (BRN_22934). `INIT_STATUS` b0 within 500 ms, and the
   heartbeat word (control block +0xa8) rising.
   Stop if: no init status, a BIF fault during init, or a bounded wait times out
   (`WAIT_TIMEOUT_ID`, the manifest names it). Read only debugfs `status` and `ctlblk`.
3. **First transfer**, then the TA, the 3D and Mesa.

## Reporting

For each step: the commands, their full output, the board, the kernel version and the
driver commit. Confirmed facts go into [sgx535.md](sgx535.md) with the **Board** tag
replaced; hardware milestones go into the build log.
