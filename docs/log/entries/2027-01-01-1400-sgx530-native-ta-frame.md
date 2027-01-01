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

**The address is a constant of the setup.** 0x0f801000 (BIF requestor TA, a write) doesn't move with any of:
the PB size (0x1022, 0x822, 0x422 pages), the free list's first page (`probe_pb_skip` 16, 256),
the screen (32x32 to 256x256), the index and vertex data (`SGXGEN_GEN_PAD` moved the index list
from 0x018011a0 to 0x018031a0 and 0x018111a0), the draw (none, empty vertex program, skipped clear,
`SGXGEN_NAT_FETCH` 0-2), or the state program's address (`SGXGEN_VDM_PDS_ADD`). A read sweep of
0x200-0x37f, 0x600-0x77f, 0x800-0x87f, 0xa00-0xb7f and 0xc80-0xd7f at the fault holds no register
with 0xf801, 0x7401, 0x3401 or 0xf8010 in it, so it doesn't come from a register either; it comes
from memory the kernel or microkernel sets up. Two sums fit it: the PDS vertex heap's base
0x0e000000 plus the general heap's 0x01801000, and the TA data heap's base 0x0c400000 plus
0x3401000 (page 0x3401, the low 14 bits of 0x7401). Neither is confirmed.

**Not explained:** where 0x0f801000 comes from, beyond the two sums above. The frame's VDM stream and the register reads at
the fault are in the run directories, not in the repo.

## Also read at the hang, on the old stream

`CLKGATESTATUS` b12 (the TA) is 0 at the hang and stays 0 with every unit forced on
(`probe_clkgate=0x00333333`): the TA isn't busy. The same job timeout follows.
