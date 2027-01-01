# SGX530: the SGX531's native frame with absolute VDM PDS addresses faults in the PDS fetch; relative still hangs

**2027-01-01, about 19:00-20:00 UTC. An OMAP3630 board, RAM only, our own frames, under a lab
lease. Firmware file restored and lease released after each session.**

Lead: the SGX535 work started its TA on the SGX531's native frame from minorum's #893 (request
base before the free-list load, 8-word PDS data, 16-wide tiles, screen shift 12, partition
counts, VDM PDS addresses **absolute**). This entry runs that on the SGX530. Code is on the
experiment branch `wip/sgx530-native531` (the SGX535 bring-up branch plus `SGXGEN_NATIVE` and
`SGXGEN_VDM_ABS` in the frame tool, and `powervr_sgx.sgx535_native=1` packing the SGX530 the
native way); it depends on #893 and is not a PR.

## Runs (a fresh module load each, 64x64, 8-word PDS)

| run | stream | VDM PDS | image | vdm_ctl | result |
|---|---|---|---|---|---|
| old module, 530 packing | native | rel | default | 0x1a2 | timeout, no fault, `EVENT_STATUS2` 0x10 |
| M0 | native | rel | default | 0x1a2 | cache-requestor fault at 0 (`BIF_INT_STAT` 0x4002); a repeat times out |
| M2, M3 | native | rel | tabase | 0x1a2 / 0xa2 | timeout, no fault |
| M1, M1b, M1c, M4 | native | abs | default / tabase | 0x1a2 / 0xa2 | TA-side (b2) fault at 0x0f801000 (`BIF_INT_STAT` 0x4004), every run |

## The 0x0f801000 fault is a PDS fetch at the wrong address (C)

It never moved: not with the PB size (three sizes), the free list's first page (`probe_pb_skip`
16, 256), the screen (32x32 to 256x256), the index and vertex data (`SGXGEN_GEN_PAD`), the draw
(none, empty program, skipped clear, `SGXGEN_NAT_FETCH`), or `vdm_ctl`. About 385 registers read
at the fault don't hold it. It is the fetch of the stream's first PDS program, at 0x0e001180,
made at `PDS_EXEC_BASE` (0x0d800000) plus the address masked to 26 bits:
0x0d800000 + (0x0e001180 & 0x03ffffff) = 0x0f801180, page 0x0f801000.

So the SGX530's VDM PDS addresses are offsets from `PDS_EXEC_BASE`, as its relative form
already had them (the address minus the PDS pixel heap's base). The SGX535 takes them absolute
because its exec base is 0. This is not progress past the TA: with the correct form the TA
hangs as it did before (last rows).

## What isn't shown

The SGX535's native TA completes on its first run after a clean load (`EVENT_STATUS` b13, PB
pages taken, region headers written; its 0xbdf5c000 fault is the 3D's). None of that appeared on
the SGX530: the runs above never set `EVENT_STATUS` b13 or changed the free list. The
request-base order and `vdm_ctl` change nothing here.

## Also read at the hang, on the old stream

`CLKGATESTATUS` b12 (the TA) is 0 at the hang and stays 0 with every unit forced on
(`probe_clkgate=0x00333333`): the TA isn't busy. The same job timeout follows.
