# SGX530: the SGX531's native client stream, minus its empty secondary update, ends the TA and renders a frame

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

## The TA runs on the native client stream (C)

`/sys/kernel/debug/dri/<n>/render` after a run shows the TA's work: the free list's entries (a
taken page reads 0x3fff) and the two region-header arrays. One run per fresh module load,
`SGXGEN_NATIVE=1 -P -F fd`, VDM PDS addresses relative, 8-word PDS:

| stream | kernel packing | runs | DPM pages taken | region headers | job |
|---|---|---|---|---|---|
| the 530's own (`R2.env`) | 530 | 3 of 3 | none (entry 0 stays 0xffff0001) | none | timeout, `EVENT_STATUS2` 0x8 |
| native | 530 (`sgx535_native=0`) | 4 of 4 | yes | yes: 12-byte entries, lists at PB offsets 0x1000, 0x1040, 0x1080... | timeout, `EVENT_STATUS2` 0x10 |
| native | native (`sgx535_native=1`) | 5 of 6 | yes | yes | timeout, or a cache-requestor fault at 0 |
| native, `tabase`, `nob24` or both images | 530 | 3 of 3 each (three images, nine runs) | yes | yes | timeout, or the fault at 0 |

So the stream does it. The kernel's native packing, the request-base order, `vdm_ctl` and TA flags
2 bit 24 (`UK530_VAR=nob24`) change nothing. This is the SGX535 result too (its TA takes PB
pages 0-4 and writes the same 12-byte region headers).

What still fails: the pass doesn't end. `EVENT_STATUS` reads 0 at the timeout, `EVENT_STATUS2`
0x10, and TA finished never reaches the microkernel. The SGX535's completes (b13).

## What the TA wrote (C)

With the module's bring-up probes built in, the render dump shows the PB after a run
(`sgx535_native=1`): the region's list at PB offset 0x1000 holds `0x44a8ffff 0x00000009`, a stream
header and an ISP-dword pointer, and PB offset 0 holds the clear's ISP state, its color
(0xff000080, the background) and the triangle's vertices (0x48004000, 0x40004800, 0x40004000 as
floats with their fixed-point offsets). The SGX535 session reads the same format there. So the TA
bins the scene correctly; what's missing is its end.

Read live during a 6 s hang (job timeout raised, sampled each second, four samples): `EVENT_STATUS`
0, `EVENT_STATUS2` 0x10, 0x6a8 0, 0x738 1, and two DPM state registers that the old stream never
moves: 0x700 = 0x10210003 and 0x724 = 0x00030003 (0 on the old stream). Nothing changes over the 4 s.

## The empty secondary update is what kept the pass open (C)

`vdm_end()`'s SGX531 branch ends the stream with an empty secondary update (a state word whose
task emits nothing), the pre-terminate and the terminate. With `SGXGEN_C531_NOEMPTY=1` (the
empty update left out), on the same runs as above (`sgx535_native=0`, 64x64, a fresh load each):

| end of the stream | runs | result |
|---|---|---|
| as the SGX531's | 5 | the TA takes pages, never finishes; `EVENT_STATUS2` 0x10 |
| no pre-terminate | 1 | the same hang, `EVENT_STATUS2` 0x8 |
| a second TA kick (terminate words only) | 1 | cache-requestor fault at 0 |
| **no empty secondary update** | 10 | **7 of 10: TA finished, the 3D ran, the job completed and the frame tool's check reports 0 mismatches over 64x64 (color 0xff000080, guards intact)** |

In the three that didn't complete, the TA had finished (the 3D had begun: `0x700` = 0x10210003,
pages still held, `EVENT_STATUS2` b3) and the 3D stopped part way through the frame: a
partial fill, whole tile rows and then the start of the next. So there are two faults: the
empty update's, gone, and an intermittent 3D stall after the TA. With the kernel's native
packing on (`sgx535_native=1`) the frame renders but one 16x16 tile differs (256 pixels).

## The 3D stall after the TA (C)

With the empty update out, the 3D is what fails. The TA's output is right in a failing run too:
on a 128x128 frame all 64 tile lists hold the clear object and, where the triangle overlaps,
its object, each ended by 0xc0000000.

| frame | completes |
|---|---|
| 16x16 | 3 of 4 |
| 32x32 | 4 of 4 |
| 64x64 | 7 of 10 |
| 128x128 | 0 of 12 |

What the stall is not (each C, no change): the microkernel's 1 kHz timer (period x100); the
objects' PDS task size (1, 2, 4 against 16); the SGX535's end-of-tile form; every clock forced
on; the triangle (a clear-only frame stalls the same way). The SGX530's own end-of-tile and
background programs under this stream fail worse.

Also no change at 128x128 (each C): the macrotile size forced to 4x4 tiles (`mt_n=4`; 2x2 tiles
faults at address 0 instead), the microkernel's 3D start with 0x63c (the DPM register the 545's
render writes 3) at 0, 1 or 2 (at 0 and 1 the 3D's free event b0 never comes, so the job never
signals, yet a 64x64 frame is pixel-right), and the pixel partitions in 0xa74 at 1, 2, 3, 6, 7.
So the DPM's freeing after the first macrotile and the macrotile layout aren't the cause.

More (each C): the render details' partition word (0x13c) at six values (0x05800000, 0x02800000,
0x01000000, 0x03000000, 0x07c00000, 0x04400000) changes nothing; a frame with no clear faults at
address 0 (an empty tile list); the SGX530's own end-of-tile and background programs under this
stream hang the 3D from the first tile (nothing written). At a stall `CLKGATESTATUS` reads
0x00110110: the ISP, TSP, DPM and USE clocks are on, the TA's is off. The pixels written at a
stall vary from none to about 18 tiles, and the ISP's position (`0x4e0`, `0x4e4` = y << 8 | x)
runs a few tiles ahead of them, so the stall is a deadlock in the 3D (the USE is busy), not a
fixed count of tiles or bytes.

A live sweep of 0x800-0x97c, 0xa00-0xafc, 0xb00-0xbfc and 0xc00-0xc7c (three samples a second apart,
then after the reset; the USE clock on) finds only two registers that differ from idle:
`0xa74` (the microkernel's own DMS write, 0x07e08200 while a job runs) and 0xb08-0xb18. In
0xb08-0xb18, 0xb08 and 0xb14 hold the same value: 0x23 at a stall with about one tile written, 0x131
at 16 tiles, 0x155 at 18, and 0x128 after a complete, correct 64x64 frame (16 tiles), where 0xb0c,
0xb10 and 0xb18 read 6, 5 and 4 (4, 3 and 2 at every stall, so two more events come in at the
end). They don't move between samples, so the 3D is waiting, not looping; 0xb2c blinks through
0x49c-0x510 (the SGX535's header names 0xb2c `PDS_PC_BASE`). An earlier reading of the count as
17 + 18 per tile doesn't hold (16 tiles complete read 0x128). Nothing changes in them for the
client's non-native path on this core, which draws nothing, so there is no host-tiled baseline.
Sampled 400 times at two 128x128 stalls, 0xb2c reads 0 in about 90% of samples and otherwise
0x00200510 (both runs) or a second value that differs per run (0x00501140, 0x000004b0), with 0xb0c,
0xb10 and 0xb18 steady (6, 3, 4) and 0xb08, 0xb14 at 0x121/0x11b and 0x135/0x135. So the PDS still
runs small programs at the stall, and the counters don't mean a fixed address or tile count. The
pixel event program sits at heap offset 0x1280, 0x128 in 16-byte units, which is also what 0xb08
reads after a complete 64x64 frame; that may be chance. With the microkernel's own wait log (`UK_WAITLOG=1`) the stalls (EVENT_STATUS2 0x8, four runs) read
stage 3 ("reached do_3d", the 3D started), never 4 ("free_done") or the pixel-done stage, three
events in its heartbeat (init, the TA kick, the TA finish) and no timer tick. So the 3D starts and
then neither of its two end events, the DPM's pages freed (b0) or the pixel back-end (b18), ever
arrives, and the microkernel isn't busy in a wait. The fault mode (EVENT_STATUS2 0x10, four runs)
reads heartbeat 0 and stage 0 when sampled 3 s in: no event task got as far as its first memory
access, and the module idle for 5 s after load (six tries) never faults. So that fault is in, or
before, the first event task after the first kick, not in the 3D. No USE program counter register
turned up. The pixel event PDS, end-of-tile and ptoff programs of a passing 64x64 frame were dumped
(`SGXGEN_DUMP_PROGS`); they are static, so a stalled frame has the same ones. They are not yet
diffed word by word against the host-tiled path.

The pixel PDS task size (`SGXGEN_PDSTASK`, three runs each at 128x128) moves the stall tile but not
the ceiling: 11 tiles written at 1 and 3, 1 to 16 at 8, 17 to 18 at 12, 12 to 18 at 16, and 1 at
20, 24 and 31 (every run). No run has written more than 18 tiles. The end-of-tile task's temporaries
(4, 8, 16, 32) and its DOUTU word 1's b28 (0, 0x18000000, 0x30000000) change nothing (12 to 18
tiles or none); the host-tiled end of tile (PBE words by LIMM, no DMA, `SGXGEN_EOT_LIMM`) under
this stream hangs from the first tile, so the DMA form is the only one that renders at all. The
stall is not a per-task USE temporaries or attributes pool that the task size resizes.

The end-of-tile DMA (DOUTD, five dwords a tile) isn't the cause. Its control word at 128x128, two
runs each: 0x80000004 (ours), 0x00000004, 0x40000004, 0xc0000004, 0x80000003, 0x82000004,
0x80400004 and 0x80000804 all stall or fault at 0 to 18 tiles. A form with no DMA at all, the five
PBE words loaded by LIMM into pa0-pa4 inside the end-of-tile task and the DOUTD dropped from the
pixel PDS (`SGXGEN_EOT_NODMA`), renders a 16x16 frame pixel-right (so that LIMM encoding is
right) and stalls at 128x128 (0 to 18 tiles).

A 128x128 target with the clear's region clip cut to n x n tiles (`SGXGEN_CLIP_T`, clear only) renders
exactly those n x n tiles for n = 1, 2, 3 and 4 (1, 4, 9 and 16 tiles, every run) and then the render
never ends (EVENT_STATUS2 0x8, no end events). The TE still writes all 64 region headers; the tiles
outside the clip get headers with b27 set and no list pointer, and the last one (tile 63) carries
b31 and b28, so that last "empty" tile may never raise the end of render. This test is therefore
confounded and doesn't show that a one-macrotile frame stalls.

Two whole macro blocks in header order (a clip of 4 x 8 tiles, 32 tiles, no empty header before
the second b28) render 16 or 17 tiles in three runs and then stop (`render NOT done`); 8 x 4 (blocks
0 and 2) and 4 x 5 stop at 16 too, once each; one 4 x 6 run rendered nothing and completed. So
the clipped stops are not the empty headers: they are at the first b28, the end of the first macro
block, as full frames are (12 to 18 tiles). `mt_n=4` on the 128x128 target gives the same 4 x 4
tile blocks in the region headers as the default, so the earlier "macrotile size" test did not
change the layout this core's TE writes.

The SGX531's values where the two cores' setups differ, on the 530 at 128x128 (clear only): the
pixel event word (0xa64) of the render details at 0x4ffe (ours 0x100ffe) writes 22, 23 and 20 tiles
against 16 to 19; clearing single bits of it, and 0x8ffe, 0xcffe and 0x6ffe, stay within 0 to 24
(the spread between runs is large), so it moves the stall a little, not away. The VDM control
0xa2 (ours 0x1a2): 16, 16 and one fault. The DMS pixel-task field of 0xa74 at 63 (the 530's
own 0x3f0) instead of 32: 17 and 16 tiles; at 16 tasks, 3 tiles. None of these lifts the limit.

The 3D start's DPM state, against the SGX545's path (microkernel variants, 128x128 clear only, three
runs each): the 3D free list loaded at TA time instead of at the 3D start (16, 16, 16 tiles); the
3D start without the TA page-counter stash (16, 16, 17); without the 0x660 write (0, 17, 18);
without the 0x64c write (16, 16, 16); the unchanged image (0, 17, 19). None moves the stall.

A live sweep of 0x200-0x7fc (32 registers at a time, a stalled 128x128 frame against a complete
64x64 one): apart from values that follow the frame size (0x210 0x3003 against 0x7007, 0x248, the
ISP position 0x4e0/0x4e4) and what look like signature or scratch words (0x26c, 0x270, 0x308,
0x30c, 0x4cc-0x4d8), the only real difference is the DPM: after a complete 64x64 frame 0x700 = 2,
0x710 = 1, 0x724 = 0, 0x72c = 0 and 0x738 = 1 (all pages back); at the stall 0x700 = 0x00010005,
0x710 = 0x1021, 0x724 = 0x00040004, 0x72c = 0x00010001, 0x730 = 1 and 0x738 = 0: four pages
still held, 0x604/0x660 at 5 (the head) against 2, 0x644 0x10 lower. The TE's 0x208/0x20c are
0x01004004 at both sizes (the padded count is 4 for both). Nothing here names a missing write.

The TE's macrotile words (0x208/0x20c, ours 0x01004004 = 4 in each of the three fields, the same
at 64x64 and 128x128), forced to other values at 128x128, clear only, two runs each (tiles
written): 0x01004008 17; 0x02004004 17, 18; 0x01008004 16, 16; 0x04010010 16, 16; 0x81004004
16; 0x81008008 16, 17; 0x02008008 2; 0x00802002 2; 0x00401001 1, 1. So the stall sits at a
macrotile end and the count follows the words: with 1 in each field it stops after one tile,
with 2 after two, with 4 or 16 after 16. No value lets a second block start.

Against the host-tiled path on this core (a dEQP colour clear at 128x128 through Mesa completes; the
probe registers read after it, and after a native stall):
- The region headers the TE writes are the host's format. 64 contiguous 12-byte entries in four
  16-tile blocks, each block's last with b28, the frame's last with b31, lists at 0x40 steps, each
  list `0x44a8ffff`, the object's dword offset, `0xc0000000` (all four list pages dumped and valid).
  The TE numbers the blocks 0, 1, 2, 3 (b12, b13); the host layout numbers them 0, 3, 12, 15.
- 3D registers that differ, host against native: 0x410 (render box last tile) 0x00070007 against 0;
  0x414 0x000f0100 against 0x000f0000; 0x418 0 against 1; 0x48c/0x490 0 against 0x80000000; 0x4c4
  0x02000000 against 0x02106400; 0x50c 0 against the other array. The TE registers 0x208-0x248 are
  all 0 on the host path (no TA).
- Writing the host's values into the native render after the state table (new microkernel options
  UK530_Wn_REG/VAL), 0x410, 0x414, 0x418, 0x48c/0x490, 0x4c4 and all of 0x410, 0x414, 0x4c4 together:
  16 to 17 tiles, as before.
- The 3D's 0x63c at 0, 1 or 2 at 128x128: 16 to 19 tiles.

**Alternate route (labelled as one; the root cause stays open).** The host binner lays out
region headers the same way (up to four macrotiles, b28 on each block's last header, b31 on
the frame's last, one 3D job), so the stall is not a layout the ISP can't take. Setting b31 on the
last header of the first block (done by the microkernel before the 3D start, `UK530_HDRLAST`) makes
the native render complete at 16 tiles, 3 of 3 runs. Rendering one macrotile per 3D pass
(`UK530_BLOCKS`: the pass's region base at the block's first header, b31 on its last header,
`pixel_done` starting the next pass) runs the first pass to the end and stalls in the second, with
nothing between the passes. A soft reset of the ISP between passes (`UK530_BLKRST` = 0x20): 16 and 2
tiles, stalled; of the USE (0x10): a page fault at the second pass, and the board then rebooted by
itself (the lease was released with an attention note). imae's first factor is 16 bits (a header
address in it keeps only its low half: the first version of the scan faulted at 0x5000).

**Renumbering the blocks (not the cause).** The TE numbers its four blocks 0, 1, 2, 3 (b12, b13: a
2x2 grid), the host binner 0, 3, 12, 15 (a 4x4 grid). `UK530_HDRNUM` rewrites the numbers in every
header between the TA and the 3D start (1: the TE's block order with the 4x4 numbers 0, 12, 3, 15;
2: and blocks 1 and 2 swapped to the host's order). A header dump confirms the rewrite; the render
still stops at 16 to 18 tiles with the same event status (six runs of each, a third of them a
page fault at address 0 with no tiles, as without the patch). Not the numbering.

**Per-pass variants (all labelled as alternate routes, none works).** Second pass after waiting for
the DPM 3D free event, with an ISP reset, with 0x63c = 2 for the partial pass, with only the region
base and the block end changed for the later passes: pass 1 ends at 16 tiles every time and the
second pass never starts (the event status stays at 0x8), or the run ends in a page fault at address
0 without a tile. No variant reached 64 tiles. The root cause stays open.

**Setup leads that change nothing.** At the stall the event status is 0 and event status 2 reads
only the 3D trigger (the core's layout follows the SGX540's: b3 is TRIG_3D, not a DPM event), so
no event is waiting for the host. Against the SGX535's lead list for the step between the TA and
the 3D: the free-list selector (0x664 = 3 before the TA load, 5 before the 3D load, built in as a
variant: the TA still completes), 0x658 = 0 and 0x65c = 0, the selector written right before the
3D start (1, 2, 3), the DPM dealloc (0x63c = 3) and context (0x630 b1) words (already written), and
the TA-side words 0x24c, 0x274 and 0x224 all leave the stall at 16 to 18 tiles (the single TE words
draw no tile at all). Acking the event status 2 bit from the host does not lift it either. After the
stall the DPM still holds the first macroblock's pages (0x724 = 0x00040004, against 0 after a
completed frame).

The TE's grid words already follow the SGX535 lead's formula for a 128x128 frame (8x8 tiles, so
gx = gy = 4): 0x208 and 0x20c read 0x01004004, 0x210 = 0x7007, 0x214 = 0x10, 0x248 = 0x0007f07f.
The grid the TA fills (four blocks of 16 tiles) matches them, so a mismatch between the words and
the TA's grid is not the stall.

Where it stops: live ISP registers at a 128x128 stall (0x4e0, 0x4e4) read 0x3180, 0x31c0 or
0x3200 and a tile position near (3, 5): the second macrotile, in parameter-buffer page 3, with
16 to 18 tiles' pixels written. The free list shows the macro-tile before it done: its page
(1) was freed back, and the DPM had taken pages 0-4 (the head at 5) for the four macrotiles'
lists. 64x64 takes pages 0-2, 16x16 takes 0-1.

## What isn't shown

Why the 3D stops after the first macrotile's page is freed, and what makes the last tile differ
with the kernel's native packing.

## Also read at the hang, on the old stream

`CLKGATESTATUS` b12 (the TA) is 0 at the hang and stays 0 with every unit forced on
(`probe_clkgate=0x00333333`): the TA isn't busy. The same job timeout follows.

## The objects' PDS control word ends the 128x128 stall (C)

The SGX535 work found that its multi-tile frames need the objects' PDS control word the host
path uses, PDSTASK 2 with b15 (0x04038001), in place of the SGX531 stream's 0x20030001. The
frame tool takes the whole word in `SGXGEN_PIXCTL`. On the SGX530 (`sgx535_native=0`,
`SGXGEN_C531_NOEMPTY=1`, 8-word PDS, a fresh module load per run, clear-only 128x128, default
image):

| object control word | EOT535 PBE words | runs | result |
|---|---|---|---|
| 0x20030001 (before) | no | 12 | stall, 0 to 18 tiles of 64 |
| **0x04038001** | no | 3 | **64 of 64 tiles, 0 mismatches, every run** |
| 0x04038001 | yes | 3 | 64 of 64, every run |
| 0x08038001 (PDSTASK 4, b15) | no | 3 | 1 complete; the others a fault at address 0 |
| 0x08038001 | yes | 3 | 2 complete; one fault at address 0 |

With the triangle, 128x128, 0x04038001: 2 of 3 pixel-right (the third a fault at address 0).
256x256 clear-only, 0x04038001: the first run is pixel-right (256 tiles, 0 mismatches); the next
two are faults at address 0, the fault a reset leaves (the earlier entries' cluster), not a stall.
The PBE words change nothing, so the control word is the fix. So the stall at the end of the
first macroblock was the objects' PDS task setup: the SGX531's word 0x20030001 (PDSTASK 16, no b15) and a
3D that runs more than one macroblock don't work together on this core either. The register
probes above were looking at the consequence, not the cause. Credit: the SGX535 session found
the word.

## TA_KICK_LAST clears the fault at address 0 (C)

With 0x04038001 about one run in three still faulted at address 0 in the first event task (heartbeat 0),
at 15 s and 60 s between runs alike. The SGX535 session found the cause on its core: `do_ta`'s event task
keeps running after the TA kick, and the TA's vertex tasks write the same working registers, so it
loads through a vertex word. `TA_KICK_LAST` (the kick handler advances the CCB and starts the TA as its last
act, then ends) is the fix there. On the SGX530 as `UK530_VAR=kicklast`, with `SGXGEN_PIXCTL=0x04038001`,
a fresh module load per run, the default flow otherwise:

| frame | runs | result |
|---|---|---|
| 128x128 clear-only | 9 | 64 of 64 tiles, 0 mismatches, no fault, every run |
| 128x128 with the triangle | 3 | 0 mismatches, every run |
| 256x256 clear-only | 3 | 256 of 256 tiles, 0 mismatches, every run |

So 15 of 15 without a fault, where the image without it faulted in about a third. Credit: the SGX535 session.

