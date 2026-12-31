# SGX535: gate 1 through the driver on the CE4100

**2026-12-24 15:34 UTC. A CE4100 box on Linux 7.3.3. Read-only: the driver's gate-1 probe,
two identity registers and six state registers. Nothing was written to the GPU.**

## The run

Linux 7.3.3, i686, in RAM, with powervr_sgx (branch `sgx535-bringup`, commit d22cf078) as
a module. Step 1 first, PCI only: 8086:2e5b at 01:02.0, revision 0x02, BAR 0 16 MiB at
0xdc000000, BAR 1 256 bytes, function disabled, nothing bound. Then:

```text
modprobe powervr_sgx enable_sgx535=1 bringup_gate=1
```

The probe enabled the function, which mapped its interrupt (the second IO-APIC's pin 0,
GSI 24, level, active high), read the registers and returned `-ENODEV`:

```text
SGX535 core id 0x01130000 revision 0x00010201: this driver can't run an SGX535 yet; not touching it further
SGX535 before reset: CLKGATECTL 0x00000000 CLKGATESTATUS 0x00000000 SOFT_RESET 0x00000000 EVENT_STATUS 0x20000000 EVENT_HOST_ENABLE 0x00000000 BIF_CTRL 0x00000000
```

## What it settles

- Gate 1 is passed: the driver finds the core, identifies it as the SGX535 at 1.2.1 and
  reads the safe registers without a hang.
- The values match the earlier `devmem` reads under Linux 4.14 exactly, so the driver's
  register offsets and its BAR mapping are right for this part.
- The function goes back to disabled when the probe fails, and the module unloads cleanly.
- The last open part of gap 1, the interrupt under our driver, is answered.

## Next

Gate 2a (`bringup_gate=2`): the first GPU writes, the reset with BRN_23944's BIF pause and
the directory lists, then the core back in reset. It needs Joseph's go-ahead. The facts are
in [sgx535.md](../../porting/cores/sgx535.md#gate-1-through-the-driver).
