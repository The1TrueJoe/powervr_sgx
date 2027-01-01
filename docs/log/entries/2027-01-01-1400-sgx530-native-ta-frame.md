# SGX530: the SGX531's native TA frame, with absolute VDM PDS addresses, reaches a TA memory request

**2027-01-01, about 19:00 UTC. An OMAP3630 board, RAM only, our own frames, under a lab lease.
Module and firmware file as found afterward: firmware restored, lease released.**

Lead: the SGX535 work started its TA on the SGX531's native frame from minorum's #893 (request
base before the free-list load, 8-word PDS data, 16-wide tiles, screen shift 12, partition
counts, and VDM PDS addresses **absolute**, not heap-relative). This entry runs that on the
SGX530. Code is on the experiment branch `wip/sgx530-native531` (the SGX535 bring-up branch
plus `SGXGEN_NATIVE` and `SGXGEN_VDM_ABS` in the frame tool, and `powervr_sgx.sgx535_native=1`
packing the SGX530 the native way); it depends on #893 and is not a PR.

## What the switches do on the SGX530

- `SGXGEN_NATIVE=1`: the client builds the one-phase native stream (`-P -F fd`, a retained render
  file).
- `powervr_sgx.sgx535_native=1`: the kernel packs the render as the SGX531's native one (partition
  words in the render details, 0x4ffe pixel events, the three-vertex background, the TA control
  word).
- `SGXGEN_VDM_ABS=1`: VDM PDS addresses absolute.
- `UK530_VAR=tabase`: the request base before the free-list load (the default image's table is
  empty).

## Runs (a fresh module load each, 64x64, 8-word PDS)

| run | stream | VDM PDS | image | vdm_ctl | result |
|---|---|---|---|---|---|
| old module, 530 packing | native | rel | default | 0x1a2 | timeout, no fault, `EVENT_STATUS2` 0x10 |
| M0 | native | rel | default | 0x1a2 | cache-requestor fault at 0 (b1); a repeat times out instead |
| M1, M1b | native | **abs** | default | 0x1a2 | **TA-requestor fault at 0x0f801000** (`BIF_INT_STAT` 0x4004), both runs |
| M1c | native | abs | default | 0xa2 | the same fault |
| M4 | native | abs | tabase | 0xa2 | the same fault |
| M2, M3 | native | rel | tabase | 0x1a2 / 0xa2 | timeout, no fault |

**C:** the SGX530 now makes a TA memory request, which it never did on its own stream (nine
runs of 2026-12-31 and every earlier one: a timeout with no fault and no requestor activity).
It needs the native packing, the native client stream and absolute VDM PDS addresses; the request
base order and `vdm_ctl` don't change it. The fault address 0x0f801000 isn't in any heap the
client maps and isn't a page the free list names (its pages are 0 to 0x1021).
This is the SGX535's result too: the TA stores off-heap, and the PB/DPM state is next.

**Not explained:** where 0x0f801000 comes from (it is 0x02000000 above the PDS pixel heap's
first page, 0x0d801000). The frame's VDM stream and the register reads at the fault are in the
run directories, not in the repo.

## Also read at the hang, on the old stream

`CLKGATESTATUS` b12 (the TA) is 0 at the hang and stays 0 with every unit forced on
(`probe_clkgate=0x00333333`): the TA isn't busy. The same job timeout follows.
