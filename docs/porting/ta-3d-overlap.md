# TA/3D overlap on the SGX544

A31 tablet (SGX544MP2), our open stack. Goal: the TA of render N+1 runs
while the 3D of render N runs, as on every tile-based GPU, instead of one
after the other. Today the scheduler takes one job at a time
(`credit_limit = 1`), and a render's run_job does the whole host-driven TA
pass (pvrsgx_ta.c) and then sends the 3D to the microkernel; the next job's
run_job only starts when that 3D has signalled.

Measured before this work (docs/porting/perf-survey.md on `prof`, the job
timing ring): a scene's TA pass is about 3 ms, almost all fixed cost of the
CPU-driven pass and its sleeping polls; the 3D is 1.4 to 2.2 ms for
glmark2's scenes, 16 ms for Weston's 2048x1536 composite. effect2d: TA busy
42 %, 3D busy 57 %, pipeline busy 99 %. So two things are worth doing, in
this order:

- **Stage 0**, shorten the TA pass's fixed cost (its waits spin before they
  sleep), which helps every scene on its own; and
- **stages a to d**, overlap what is left of the TA with the 3D before it.

Everything below is behind module parameters. With every new parameter at
its default the driver does what it did before, byte for byte in register
traffic (the PB, the waits, the order of writes), except the code path
names. Kept as they are: `sgx544_ta_close_flush=1`,
`sgx544_ta_dcu_wait_cores=1`, and the TA wait helpers.

Legend as in the other porting docs: **O** observed on the tablet, **K**
known from our code or docs, **U** unknown, with how it is tested.

## 1. Stage 0: the TA pass's waits

A scene's pass waits about a dozen times: the free list's load (EVENT_STATUS2
b0), the state clear (b6, b9, b20), the DCU (EVENT_STATUS2 b7), the TCU
(b26), the first clear's done (EVENT_STATUS2 b5), each kick's TA finish
(b13), the stores (b4, b7, b10, b19), the move and the hand-over
(EVENT_STATUS2 b1). Each wait was `read_poll_timeout()` with a 50 us
sleep (200 us for a TA finish): one read, then `usleep_range(13, 50)` (or
`(51, 200)`). A handshake that answers in a few microseconds still costs a
timer wake-up, tens to hundreds of microseconds on this CPU with its idle
states; a TA finish costs up to 200 us after the bit sets.

The change (pvrsgx_ta.c, `ta_read_poll()`): every wait first spins for
`sgx544_ta_spin_us` microseconds, reading the register about every
microsecond (`read_poll_timeout_atomic()`, 1 us steps), then falls back to
the old sleeping poll over the whole timeout. The TA finish's sleep is
`sgx544_ta_finish_poll_us` (default 200 as before). Nothing else changes:
the same bits, the same clears, the same timeouts, the same per-core
fallbacks.

| Parameter | Default | Meaning |
|---|---|---|
| `sgx544_ta_spin_us` (0644) | 200 | spin this long before sleeping (0: sleep from the first read) |
| `sgx544_ta_finish_poll_us` (0644) | 20 | sleep between a TA finish's reads (200 before) |

Cost: at most `sgx544_ta_spin_us` of CPU per wait that is not answered in
time; a dozen waits a scene. Spinning reads a register every microsecond,
which the GPU's register bus serves without the GPU's memory.

Not done (yet): an interrupt for the TA's progress. The host IRQ handler
takes only the microkernel's SW_EVENT (pvrsgx_device.c), and the
microkernel's event program is started by the master's event enable
(0x4a58 = 0x0804300f, which includes b13, TA finished). A host interrupt on
b13 would race the microkernel's dispatcher for the same bit (it acks b13
from its snapshot, docs/log/entries/2026-12-17-2230-sgx544-glmark2-resets.md), so it needs the
microkernel's b13 dispatch off first (UK_TA_FINISH_GUARD, or b13 out of
0x4a58 for the host-driven TA). Worth it only if stage 0's spin leaves the
TA finish wait as the large part; the timing ring will say.

Test: the ring's TA column (ta_end - ta_start) at `sgx544_ta_spin_us` = 0,
20, 100 and `sgx544_ta_finish_poll_us` = 200, 50, the same scenes.

**Results (O, 2026-12-17, runs-2026-12-17/overlap/res/s0*)**,
glmark2 effect2d under Weston, mean TA per scene from the ring:

| spin us / finish poll us | Weston composite (64x48 tiles) TA | client (25x19) TA | FPS |
|---|---|---|---|
| 0 / 200 (as before) | 3215 us | 2978 us | 115 |
| 30 / 200 | 2499 us | 1863 us | 144 |
| 100 / 50 | 1928 us | 434 us | 157 |
| 200 / 20 | 654 us | 415 us | 159 |

sgx_quad544 (2048x1536, 64 draws): TA 3336 us at 0, 454 us at 100 for
the small scene. No time-out, reset or fault at any setting. Picked: 200 /
20, now the defaults. The TA is then 2 % (composite) and 7 % (client) of the window, against a
3D of 47 % and 35 %: what overlap can still win is that 2-7 %.

## 2. Mechanism of the overlap

### 2.1 One scheduler, two credits

- `sgx544_overlap >= 2` makes the scheduler with `credit_limit = 2`.
- A render that **may overlap** takes 1 credit: an SGX544 render with a TA
  scene and a 3D (`job_split()`), whose scene runs on every core
  (`pvrsgx_ta_scene_per_core()`: no MASTER_CORE write) and whose PB has
  halves (`sgx544_pb_halves=1`). Every other job (copies, NULL jobs, one-core
  scenes, other cores) takes 2 credits, so it runs alone exactly as today.
- So at most two jobs are in flight, and only as "render N's 3D on the GPU,
  render N+1's TA stage in run_job".

### 2.2 A split render's two stages

`sgx544_overlap >= 1` splits a render's run_job (pvrsgx_job.c
`run_job_split()`; pvrsgx_ta.c `pvrsgx_ta_setup_ta()` and
`pvrsgx_ta_setup_3d()`):

- **TA stage** (run_job): prime flush, the cache invalidate, list 0 on the
  job's VM, then the scene's steps BEGIN, FIRST_CLEAR, LOAD/KICK/STORE
  (pvrsgx_sgx544_ta_run() with a plan whose HANDOVER step only records that
  it is due), with the close_flush store after the last kick as today.
- **3D stage**: the hand-over (`scene_handover()`: the DPM's move to the 3D,
  the 3D's free list loaded from the TA's live counters, EVENT_STATUS2 b1),
  `pvrsgx_transfer_sgx544_setup()` (region arrays, 0x063c = 3, the 3D
  registers), list 0 written again, the command built and sent
  (CMD_RENDER_3D), then the job goes on the active list with its timing.

Where the 3D stage runs: at the end of run_job, under `done_lock`, if no job
is on the GPU (`sdev->active` empty) it runs there, at once. Otherwise the
job is left in `sdev->ovl.pending` and run_job returns its hardware fence;
the completion path (`pvrsgx_job_process_done()`, under `done_lock` and
`reset_lock`) runs the stage (`job_kick_pending()`) as soon as the active
list empties, after the SLC write-back and **before** it signals the
finished fences.

With `sgx544_overlap=1` (stage b) the split runs, but with one credit the
GPU is always idle when the TA stage ends, so the 3D stage always runs in
run_job: the same register traffic as today in a different code path.

### 2.3 Ordering rules

1. A TA stage starts only after the previous render's 3D was kicked
   (the previous job's 3D stage is done). Why: the scheduler gives the
   next job its credit only when a fence signals, and the completion path
   kicks the waiting 3D before it signals anything.
2. A 3D stage runs only when no 3D is on the GPU (active list empty, under
   done_lock). So the microkernel never sees a second CMD_RENDER_3D while
   one is in flight (the queued-3D kick bug of docs/UKERNEL.md §11 is never
   reached).
3. At a 3D stage the TA is idle: its own TA stage has finished, and the
   next TA stage can't start (rule 1, and run_job is single-threaded).
4. Host register traffic has one writer at a time: run_job's TA stage and the
   completion path's 3D stage never run together (pending is set only at the
   end of the TA stage, under done_lock). The completion path's other
   accesses that can run beside a TA stage are the SLC write-back (0x4d2c),
   the timer reads of the timing ring, the BIF fault read, and none else: the
   idle list-0 write is held off by `dir_list0_hold` (set for the whole TA
   stage) and by `ovl.pending`.
5. Fences complete in order: N's fence signals after N+1's 3D is kicked and
   before N+1's; N+1's TA failure faults the scheduler and resets as today.

### 2.4 Same VM, any VM

- `sgx544_overlap=2` (`PVRSGX_OVL_SAME_VM`): the backend's `prepare_job`
  (called in the run_job work just before run_job, so it sees run_job's own
  `last_fence` and `ovl.last_vm`) returns the last fence when the job before
  is still running in another VM: then the job waits and runs alone. Same-VM
  overlap needs no BIF change: TA N+1 and 3D N translate through the same
  directory (list 0 for the TA as today; the microkernel's list 1 for the
  3D, the same PD).
- `sgx544_overlap=3` (`PVRSGX_OVL_ANY_VM`): no hold. The host routes the 3D
  to its own list in every bank at each 3D stage
  (`pvrsgx_probe_list3d(sdev, 1, pd, true)`: DIR_LIST_BASE1 = the 3D's PD,
  BIF_BANK0's 3D index = 1, TA index 0, EDM index kept), and writes the same
  again at a TA stage that starts beside a 3D (the microkernel's kick writes
  BANK0 = 0x1010 | EDM in the bank it reaches, which points the TA at list
  1 too). The idle path puts the reset values back as for `probe_list_3d`.
  Weston and a client are two VMs, so only mode 3 overlaps a composite with
  a client frame.

### 2.5 Parameter buffer (stage a)

Today one device-wide PB; every scene reloads the TA's free list over all of
it (`pvrsgx_pb_freelist_reset()`), and the 3D returns pages to it
(0x063c = 3, "the 3D's deallocate"; the microkernel commits it at the end of
the render). If TA N+1 took pages while 3D N still read its own from the
same pages, the 3D would read the next frame's data.

`sgx544_pb_halves=1` (0444, read at the PB's creation): the PB is made twice
the size the first context asks for, and render scenes alternate halves by
the scene counter (`ta->half`). Each scene's load names its half's first and
last page (0x061c, 0x0648), its thresholds computed for the half
(`pvrsgx_pb_range()`: TA = pages + 0x10, ZLS = pages - 0x22, PDS = the
lower - 0x100) and relinks only its half's entries
(`pvrsgx_pb_freelist_reset_range()`), so the 3D's page returns into the
other half's entries are left alone. Later requests are compared with the
size asked for (`pb->req_pages`), not the doubled one. If twice the size is
past the heap's `pb_max_pages`, one PB as before, with a warning.

Memory: the default PB 0x1022 pages (16 MiB) becomes 0x2044 (32 MiB).

### 2.6 Caches

- Before a TA stage that starts beside a 3D: `sgx544_ovl_ta_inval=1`
  (default) does the full `pvrsgx_cache_invalidate()` as every job does
  (SLC 0x4d34 b4-b7, each core's PDS_INV0/1/3/CSC); 0 does the TA's side
  alone (SLC vertex b5, each core's PDS_INV0). The scene's first clear then
  does its own invalidates as always (DCU 0x0810, TCU 0x0808, PDS_INV0/CSC,
  0x0a08, SLC 0x4d34 = 0x22).
- At a deferred 3D stage: `sgx544_ovl_3d_inval=1` (default) invalidates
  the whole set again, as the start of a serial job would just before its 3D
  (the 3D's own invalidates ride its CCB command and the microkernel's kick
  as always).

## 3. Who touches what, when

B = bank 0 (master), C = each core's bank (0x8000, 0xc000), all = both.

| Register(s) | Host TA stage (run_job) | Host 3D stage | Microkernel | Note |
|---|---|---|---|---|
| DIR_LIST_BASE0 0xc84 | all banks, job's PD, + BIF inval | all banks again | - | idle PD put back by the completion path when nothing is left |
| DIR_LIST_BASE1 0xc38, BIF_BANK0 0xc78 | mode 3 beside a 3D: list 1 = 3D's PD, 3D idx 1, TA idx 0, all banks | mode 3: same, new 3D's PD | at each 3D kick, in the bank its stores reach (U4) | |
| BIF_CTRL_INVAL | with each list write | with each list write | at 3D kick (PD inval) | U4: inval under a live 3D |
| DPM TA free list 0x0614-0x0648, 0x0664, 0x0684 | load, per half | - | - | U1 |
| DPM 3D free list 0x0600/0x0604/0x064c/0x0660/0x0664=5/0x0680 | - | hand-over | - | U1 |
| DPM slot/state 0x0630, 0x062c, 0x0694/0x0698, 0x024c, 0x0750, 0x0274 | first clear | move (0x065c), commit (0x06a4 when asked) | - | U2 |
| 0x063c, 0x06a4, 0x0658, 0x4a58 b0 | - | 0x063c = 3 (`sgx544_ovl_dealloc`) | at 3D end: mask 0x4a58 b0, 0x06a4 = 1, wait b0, 0x063c = 0, 0x0658 = 0 | U5: runs while the next TA does |
| 0x0a04, 0x0aa0, 0x0388, 0x0a74 field, 0x0c74 b9 | scene start (`sgx544_ovl_begin_late=1`: at the 3D stage instead) | - | 0x0a74 field at 3D kick | U2 |
| TA tile/region regs 0x0218-0x0248, MT regs | scene start, kicks | - | - | TA's own |
| MASTER_CORE 0x4000 | never for a per-core scene | never for a per-core scene | - | U7, avoided |
| 3D regs 0x0408, 0x050c/0x0510, 0x4510/0x451c, 0x051c, 0x048c... | - | `pvrsgx_transfer_sgx544_setup()` | T3 command regs at kick | 3D's own |
| 0x0810 DCU / EVENT_STATUS2 b7 | first clear, waits on master or every core | - | every event task: inval, wait, ack b7 in bank 0 | handled (dcu_wait_cores) |
| 0x0808 TCU / EVENT_STATUS b26 | first clear | - | at 3D kick | U3 |
| PDS_INV0/1/3/CSC, 0x0138/0x0140 | start of job, first clear (0x138 & 3, clear 0x140) | deferred: full set | at 3D kick (PDS_INV1; 0x138 & 5, clear 0x140) | U3 |
| SLC 0x4d34, 0x4d10, 0x4d14 | start of job; first clear (0x22, b2, ack 4) | deferred: full set | - | U3 |
| SLC write-back 0x4d2c | - | - | - | completion path, beside a TA stage (U6) |
| EVENT_STATUS b13 | per-core finish wait | - | dispatcher acks it if set at a task | handled (per-core scenes) |
| EVENT_STATUS SW_EVENT, host IRQ | - | - | at render end | host IRQ clears SW_EVENT only |

## 4. Race analysis

- **Microkernel event tasks during a TA stage.** The 1 kHz timer and the
  previous 3D's end (pixel back-end 0x40000, ISP end 0x800000, DPM free 0x1)
  run the shared dispatcher beside the host's TA. Each task does a DCU
  invalidate and acks EVENT_STATUS2 b7 in bank 0, and acks from its
  snapshot the bits it dispatches (0x2000, 0x40000, 0x800000, the timer).
  ukernel/test_emu.py `test_overlap_event_acks` sets every bit the host's TA
  polls and runs a timer task and a 3D-end task: none is acked but b13
  (TA finished). b13 was already handled for per-core scenes (the finish
  wait accepts every core's b13), and only per-core scenes overlap. b7 is
  handled by `sgx544_ta_dcu_wait_cores=1`. Serial runs already have the
  timer task beside the TA; overlap adds the 3D-end task.
- **The end-of-render DPM commit during a TA stage (U5).** At 3D N's end the
  microkernel masks master 0x4a58 b0, writes 0x06a4 = 1, waits EVENT_STATUS
  b0, restores, writes 0x063c = 0 and 0x0658 = 0. TA N+1 is then mid-scene
  on the other half. Whether the commit touches the TA's live free-list
  state is U1/U5.
- **The 3D's page returns (U1).** 3D N returns its half's pages through the
  free list's entries and, unknown, maybe through the TA-side counters
  (0x0700 head, 0x0724/0x072c taken) that TA N+1 is using and that N+1's
  hand-over reads. With halves the entries are disjoint; the counters are
  not known. A/B: `sgx544_ovl_dealloc=0` (no 0x063c = 3 with halves: the
  scene's half is reloaded fresh at its next use anyway), and
  `sgx544_ovl_load_sel` (0x0664 at an overlapped TA load: 0 = the serial
  value; 5 = b0|b2, the "TA PB differs from the 3D PB" mask, docs/UKERNEL.md).
- **The TA's DPM clear and slot writes (U2).** FIRST_CLEAR writes 0x0630 = 8,
  0x0694/0x0698 = 2 (clear), 0x024c = 1, 0x0750, 0x0274 per core, and
  master 0x4804/0x435c/0x4368 while 3D N reads the state moved for it. If
  these clear the 3D's slot too, 3D N renders garbage or hangs. A/B: the
  stage plan (overlap off/on, the same scenes); `sgx544_ovl_begin_late` for
  the five scene-start writes that the 3D kick also writes.
- **Invalidates under a live 3D (U3).** The SLC invalidate at the start of a
  job and the first clear's SLC 0x22 could drop the 3D's lines if they
  invalidate without writing back; PDS_INV1 and CSC are the 3D's. A/B:
  `sgx544_ovl_ta_inval=0`.
- **BIF (U4).** List 0's write and a directory-cache invalidate in every bank
  while the 3D translates: mode 2 writes the same PD (the cache refill is the
  only effect, if the 3D's bank uses list 0 at all); mode 3 moves the 3D to
  list 1 in every bank first.
- **SLC write-back beside a TA stage (U6).** The completion path writes
  0x4d2c b4 and polls while TA N+1 runs; the write-back is a flush, not an
  invalidate, so the TA's data is not lost; whether it stalls the TA is a
  timing question only.
- **Resets.** A TA stage that times out: the job goes on the active list
  `ta_failed`, the scheduler is faulted, the reset fails it (as today). A
  waiting 3D stage that fails: the same from the completion path. The
  timeout handler and unplug fail `ovl.pending`'s fence (-ECANCELED, -ETIME
  if it is the bad job, -ENODEV) under done_lock and fence_lock. Quiesce
  waits for `last_fence`, which run_job sets to the waiting job's fence too;
  the completion path keeps polling while a job waits (it reschedules the
  poll when it couldn't take the reset lock).
- **Locks.** New: the completion path sends a CCB command under done_lock
  (done_lock -> ccb_lock). Nothing takes done_lock under ccb_lock. run_job
  takes done_lock around the decision and the inline 3D stage; the timeout
  handler stops the run_job work before it takes done_lock, as before.

## 5. Unknowns, tests, and the questions for a capture

| U | What | Param / A/B | Capture question |
|---|---|---|---|
| U1 | DPM free-list state during a 3D's page return; 0x0664 at a TA load beside a 3D | `sgx544_ovl_dealloc`, `sgx544_ovl_load_sel` | Q1, Q2 |
| U2 | TA's clear/slot writes vs a running 3D | `sgx544_ovl_begin_late`; stage c on/off | Q3 |
| U3 | invalidates under a live 3D | `sgx544_ovl_ta_inval`, `sgx544_ovl_3d_inval` | Q4 |
| U4 | BIF lists and banks during overlap | mode 2 vs 3 | Q5 |
| U5 | end-of-render commit during a TA | stage c on/off | Q6 |
| U6 | SLC write-back beside a TA | timing only | - |
| U7 | MASTER_CORE | avoided: per-core scenes only | - |

Questions for the original driver on the A31 (one capture session; prose
facts and field descriptions back). Scenario for all: one GLES2 process
drawing frames back to back (e.g. a spinning cube or glmark2 build) so the
original driver overlaps a frame's TA with the previous frame's 3D; a second
run with two processes (two VMs) at different sizes.

- **Q1 PB and free lists.** Does the original driver give the TA of frame
  N+1 a separate PB (or a separate part of one) from the 3D of frame N, or
  one shared PB with pages returned by the 3D? At each TA kick and each 3D
  start: the values of 0x0614, 0x0618, 0x061c, 0x0620, 0x0624, 0x0628,
  0x0638, 0x0648, 0x0664, 0x0684 (TA side) and 0x0600, 0x0604, 0x064c,
  0x0660, 0x0664, 0x0680 (3D side), and whether the TA's free list is
  reloaded every scene or only once. Does the 3D's page return (0x063c)
  run while a TA is running, and which of 0x0700, 0x070c, 0x0710, 0x0724,
  0x072c change during it?
- **Q2 0x0664.** Which values are written to 0x0664 at a TA load and a 3D
  load, in a frame where the TA of N+1 and the 3D of N overlap, and in a
  frame where they don't?
- **Q3 DPM slots.** The values of 0x0630, 0x062c, 0x0674, 0x0694, 0x0698,
  0x024c at a TA kick made while a 3D runs; which slot (b1 3D, b2 TA, b0
  first kick, per docs/UKERNEL.md) each side uses, and whether the TA's state
  clear (0x0694/0x0698 = 2) is issued while a 3D runs. Also 0x0a04, 0x0aa0,
  0x0388, 0x0a74, 0x0c74 at a TA kick beside a 3D: written then, or only at
  the 3D's start?
- **Q4 invalidates.** At a TA kick made while a 3D is running, which of
  0x0810, 0x0808, 0x0ad0, 0x0ad4, 0x0ae0, 0x0a08, 0x4d34 (which bits) and
  0x4d2c are written, and in which order relative to the TA kick?
- **Q5 BIF.** At a TA kick while a 3D runs, in each bank (0x0000, 0x8000,
  0xc000): BIF_BANK0 (0x0c78) and DIR_LIST_BASE0/1/2 (0x0c84, 0x0c38, and
  the third): which list the TA and the 3D use, same VM and two VMs.
- **Q6 the render's end.** At the 3D's end while a TA is mid-scene: the
  writes to 0x06a4, 0x063c, 0x0658, 0x4a58, and anything else the DPM gets
  then; and whether the original driver waits for the TA before it, or not.

## 6. Staged plan

Each stage runs alone, its parameter switchable; each is measured with the
job timing ring (`job_timing=1`) before the next.

| Stage | Params | Expectation |
|---|---|---|
| 0 | `sgx544_ta_spin_us=20..100`, `sgx544_ta_finish_poll_us=50` | TA busy down, nothing else changes |
| a | `sgx544_pb_halves=1` | identical pixels, no resets; PB 32 MiB |
| b | `sgx544_overlap=1` (+ halves) | identical; the same register traffic through the split path |
| c | `sgx544_overlap=2`, then `=3` (+ halves) | overlap seen in the ring (ta_start of N+1 before end of N); FPS up |
| d | flip the defaults (spin, halves, overlap) once c passes | as c |

Stages a and b (O, 2026-12-17, spin 200 / finish poll 20, 6 runs each):
every quad drawn (one process and two at once), weston-simple-egl, the six
glmark2 scenes under Weston (Score 74 / 75), 8 of 8 dEQP cases, glmark2-es2-drm
off-screen (Score 42 / 42); no time-out, reset or fault. The ring shows no
overlap, as it should. Stage b's split path adds about 25 us between the
TA's end and the kick (the done_lock, list 0 again).

Stage c's A/B order if it breaks: `sgx544_ovl_ta_inval=0`,
`sgx544_ovl_begin_late=1`, `sgx544_ovl_dealloc=0`, `sgx544_ovl_load_sel=5`;
then the capture.

Counters: `sgx544_ovl_log=1` logs, every 256 overlapped TA stages, how many
TA stages started beside a 3D, how many 3D stages were deferred and how
many jobs were held back (another VM's 3D in flight, mode 2).

Measuring overlap from the ring: for consecutive jobs N, N+1 (by `id`),
overlap = max(0, min(end_N, ta_end_N+1) - max(kick_N, ta_start_N+1)).
The stage scripts sum it over the window with the busy columns.

## 7. Parameters

| Parameter | Mode | Default | Stage |
|---|---|---|---|
| `sgx544_ta_spin_us` | 0644 | 200 | 0 |
| `sgx544_ta_finish_poll_us` | 0644 | 20 | 0 |
| `sgx544_pb_halves` | 0444 | 0 | a |
| `sgx544_overlap` | 0444 | -1: by the image (§13) | b, c |
| `sgx544_ovl_ta_inval` | 0644 | 1 | c |
| `sgx544_ovl_3d_inval` | 0644 | 1 | c |
| `sgx544_ovl_load_sel` | 0644 | 0 | c |
| `sgx544_ovl_begin_late` | 0644 | 0 | c |
| `sgx544_ovl_dealloc` | 0644 | 1 | c |
| `sgx544_ovl_log` | 0644 | 0 | c |
| `sgx544_ovl_one_list` | 0444 | -1: as `sgx544_overlap`'s pick (§13) | §12 |
| `sgx544_ovl_list_check` | 0644 | 0 | §12 |
| `sgx544_ovl_load_wait_us` | 0644 | 0 | §12 |

The microkernel image picks the default (§13): mode 2 on the one list needs one that leaves the
3D's pages and the TA's events to the host (features 0x600); with any other image the default is mode 0.

## 8. Page faults with list 0 idle (cmb5's full glmark2 run)

Two job page faults (runs-2026-12-17/cmb5/full-dmesg.txt): at
0x40052000 and 0x3e282000, `BIF_INT_STAT` 0x000d0100 (type 5, requestor b8),
bank 0's BIF_BANK0 0x7 (the EDM's index alone, so TA and 3D go through list 0
there; 0x0bb4 = 0 sends the 3D through list 0 anyway), and **list 0 holding
the idle directory** when the fault was logged, with the faulting job's own
directory elsewhere. The first came at the switch from glmark2's effect2d to
pulsar (the client log's reset line opens pulsar: "a new context"); the second
about 130 s later, also in the stretch of scene changes. No fault in this
work's 21 stage-0/a/b runs.

What the code does (K): when the last job on the active list finishes,
`pvrsgx_job_process_done()` writes the idle directory to list 0 in every bank
and invalidates the directory cache **before** the SLC write-back (0x4d2c b4,
no done bit) and before the fences signal; the reap of the job's objects
(its TA state, tail pointers and region arrays, in the general heap from
0x3e000000) is queued after. Nothing waits for the 3D's units to stop: the
done signal is the microkernel's, at the pixel back-end's end of render.

Requestor b8 is the unit that walks the region array (0x0510 / 0x4510, 12-byte
entries) and fetches the streams (sgx544-a31.md, the S/V rounds: G). A walk, or
its tail, after the done signal reads the array through list 0; with the idle
directory there that is a type-5 fault at the array's page, and both faulting
addresses are in the general heap where the per-job tail object (which holds
the region array at `frame_off`) lives. Scene changes make it likelier: the
previous scene's objects are reaped and a new context's first frame follows at
once, so the gap between one job's end and the next job's list-0 write is short
and the freed pages are new.

Not proven: the race analysis in the code finds no path where the completion
path writes idle under a job still on the active list (`dir_list0_hold`
covers run_job; the idle write is under done_lock, before the signal that
frees the next run_job). So the access is either the finished job's own tail
(late) or a unit restarted by something after it (the walk enable 0x051c stays
0xcc).

Changes (all behind `sgx544_idle_dir`, default 0, as before):
- b0: the idle directory after the SLC write-back, not before.
- b1: first wait up to `sgx544_idle_dir_wait_us` (200) for the pixel pipe's
  clocks (CLKGATESTATUS ISP b0, ISP2 b1, TSP b2, PBE b8) off in bank 0 and
  both cores, and no outstanding BIF read; if they don't go off, log what was
  busy (a direct test of "the 3D is still at work after its done signal").
- b2: first write the walk enable 0x051c = 0 in both cores.
- b3: don't restore it at completion at all (the next job writes its own; a
  reset or power-up writes idle). Untested assumption: the finished job's
  directory stays valid while list 0 still names it.

Always on now: a job page fault's report says how long ago list 0 went idle
and after which directory, and which of the last 16 render scenes' TA objects
(state page, tail pointers and region array, areas) hold the fault page.

Test: the full glmark2 run (or its scene changes: effect2d, pulsar,
desktop, buffer, ideas, jellyfish, with Weston) at `sgx544_idle_dir` = 0,
then 2 (the wait and its log), then 3 or 7. With 0 the new report names the
scene and the gap; with 2 the log says whether the pixel pipe was still busy.

**O, 2026-12-17, module cmb6 (`cmb3`), Weston, 5 runs, no
fault** (runs-2026-12-17/pagefault/): the scene-change list
(effect2d, pulsar, desktop, buffer, ideas, jellyfish, then effect2d, pulsar,
desktop, effect2d and pulsar again) at `sgx544_idle_dir=0`; the full default
list at 0, at 2 and at 0 again; and the full list at 0 with cmb5's TA waits
(`sgx544_ta_spin_us=0 sgx544_ta_finish_poll_us=200`). No time-out, reset or
fault in any of them, and at 2 not one "still busy" line: at every
completion the pixel pipe's clocks and the BIF's reads were off within
200 us. cmb5's two faults came in one full run, so the fault is rare; that
it didn't come back in four full runs doesn't show it is gone. The default
stays 0. 2 costs nothing measurable (Score 51 on the full list, as at 0)
and is the first setting to try once a fault is caught at 0.

**Cause found, 2026-12-18 (K, then O): a race in the driver, not the 3D
after its done signal.** The done path read the active list under the fence
lock, let the lock go, and only then read `dir_list0_hold`. The next job's
run_job, waiting on that same fence lock to put its job on the active list,
could take it at once, add the job and clear the hold in between, so the done
path saw an empty list and no hold and wrote the idle directory under the
running job. The job's first read through list 0 then faulted, and nothing
raised an event: the 100 ms poll found it, as in "list 0 last went idle
105484 us ago" (cmb4's two had 111724 and 109742). The faulting page is any
page the job reads in its own VM (the general heap's client buffers), which
is why it was in none of the TA objects. `cmb4` (module cmb7) faulted in 2
of 3 build, pulsar, bump runs; with a debug build (`pfdbg`) the fault came
in 1 of 9, and the run that faulted logged the idle write with one job on the
active list just before it.

The fix (pvrsgx_job.c, `dir_list0_lock`): run_job sets the hold and writes
the job's directory under a mutex, and clears the hold under it only after
the job is on the active list; the done path looks at the active list and the
hold again under it before it writes the idle directory. **O, module cmb8,
2026-12-18** (runs-2026-12-18/pfdbg/): a build with the fix and a log
line where the second look declines caught the race once in 3 runs (one job
active, hold clear) with no fault; then cmb8 itself ran build, pulsar, bump 6
times with no fault, the full default list windowed (Score 65, as cmb7) and
the 42 float dEQP cases (42 passes), with no time-out, reset or fault.
`sgx544_idle_dir` b0-b3 stay as bring-up switches.

## 9. Queue efficiency: where the GPU sits idle

From the job ring of the stage 0, a and b runs (runs-2026-12-17/
overlap/res/, spin 200 and finish poll 20 unless said) and `prof`'s runs
(prof/res2/, before stage 0). The scripts are in the overlap directory:
`gaps.awk` sorts the jobs by run_job and puts each idle gap before a job into
one of two kinds:

- **ready**: the job was queued before the previous one ended, so the gap
  is the driver's and the scheduler's latency;
- **starved**: it was queued later, so there was no work: the gap is the
  clients'. Its only kernel part is queue to run_job on an idle scheduler.

`client.awk` tells, per client, whether its next submit comes before its
last job's end (it keeps the GPU fed) or after (it waited). `pairs.awk`
counts the TA time that overlap could hide.

| run | span | busy (TA, 3D) | ready gaps: share, median | starved: share, of it queue->run median | submit->queue median |
|---|---|---|---|---|---|
| effect2d, Weston, spin 0 (s0e0) | 7.5 s | 98.7% (41.3, 57.0) | 1.0%, 62 us | 0.3%, 30 us | 152 us |
| effect2d, Weston (s0e200) | 5.4 s | 91.7% (8.6, 82.5) | 0.9%, 56 us | 7.5%, 39 us | 288 us |
| six scenes, Weston, stage a (sag6) | 12.7 s | 65.7% (7.5, 57.9) | 0.4%, 120 us | 33.9%, 76 us | 364 us |
| six scenes, Weston, stage b (sbg6) | 12.6 s | 65.6% (7.1, 58.1) | 0.4%, 121 us | 34.0%, 74 us | 360 us |
| drm off-screen, three scenes (sad) | 29.2 s | 44.3% (4.7, 39.5) | 0 | 55.7%, 43 us | 240 us |
| `prof`, spin 0: pulsar / texture / build | | 77.0 / 87.9 / 57.6% | 0.4 / 0.5 / 0.1%, 111 / 90 / 165 us | | |

Host set-up inside run_job is under 0.4% everywhere: 0.1-0.2% before the TA
and 0.2-0.4% from the TA's end to the kick.

**What the numbers say (O):**

1. **The kernel's queue costs about 1%.** A ready gap goes from the
   completion (the ring's `end`) through the SLC write-back, the import
   flushes and the signal, then drm_sched's free_job work and its run_job
   work, to the next run_job. That is 56-62 us in effect2d, and it grows
   with the client's CPU load: 90 us in texture, 111 in pulsar, 165 in
   build. At 162 jobs a second in effect2d it is 0.9% of the time. Queue to
   run_job on an idle scheduler is 30-80 us, but that is latency inside a
   gap that is idle anyway.
2. **Submit is 150-400 us of the client's CPU per job.** That includes
   making and mapping the TA objects every job (`pvrsgx_ta_job_init()`).
   It counts only where a client waits for each frame (glFinish): 240 us of
   a 21 ms frame off-screen, about 1%.
3. **Most idle is "no work", and it comes from the clients:**
   - *Weston's pacing.* Weston (client 34 in s0e200) submits a composite
     16.1 ms (median) after its last one ended, every 33.5 ms, every time.
     The composite (TA 0.65 ms, 3D 16.4 ms at 64x48 tiles) is longer than
     the 7 ms repaint window Weston leaves before the vblank, so each frame
     takes two vblanks. Weston then waits for the flip and for the next
     repaint point. The composite alone is 82.5% of the GPU in effect2d. No
     queue change helps here. A smaller composite (damage, `damage`)
     does, and a repaint window that fits it (`WESTON_REPAINT_WINDOW`) once
     it is short enough.
   - *The client's throttle.* glmark2 in effect2d keeps the GPU fed: 657 of
     its 869 submits come before its previous job ended. Its "fence waits"
     (1.5 s of every 2 s, Mesa's stats) are the GL frontend's one-frame
     throttle at swap (`fence_finish` on the last swap's fence). That is
     the right wait for a GPU-bound client. The 211 late submits (4.7 ms
     median) are the frames that waited behind a 16 ms composite. Mesa
     itself waits nowhere else: slot wait, sync wait and scanout latency
     are 0. Shared buffers already carry implicit fences (dma-buf
     export/import of sync files in `shared_wait()`/`shared_signal()`).
     Weston logs that it runs without EGL_ANDROID_native_fence_sync, so it
     uses implicit sync for its flips. That is not a wait in Mesa: the
     atomic commit waits on the buffer's fence in the kernel.
   - *Client CPU.* In build, pulsar and shading, the client's Gallium
     vertex path keeps it at 87% of a CPU (perf-survey §6 item 3). The
     six-scene runs are 34% idle for this reason.
   - *glmark2-es2-drm off-screen is serial by design.* Every submit comes
     after the previous job's end (1023 of 1023): the benchmark waits for
     each frame. Nothing in the queue can overlap it.
4. **What overlap can still win is small now:** `pairs.awk` on s0e200 finds
   back-to-back pairs of the same client (mode 2) whose TA could hide under
   the previous 3D. Together that is 4.8% of the time, plus 1.2% for pairs
   of two clients (mode 3 only), plus the 0.9% of ready gaps, which overlap
   also removes: about 7% in effect2d. It is 2% in the six-scene mix, where
   few jobs come back to back. Stage 0 already took the TA from 41% to 9%.

**Changes, all off by default (sched_highpri has since been turned on by default):**

- `sched_highpri` (0444): drm_sched's work goes on an ordered WQ_HIGHPRI
  queue of the driver's own (`args.submit_wq`), so the two work hops of a
  ready gap don't wait behind the busy client. Target: the ready gaps that
  grow with client load, 90-165 us down toward effect2d's 56 us.
- The job ring has two new last columns: `init_ns` (submit has made the
  job's objects) and `signal_ns` (the completion path signalled the fence).
  `gaps.awk` splits submit to queue into "objects" and "the rest", and
  splits a ready gap into "completion to signal" and "signal to run_job".
  That shows whether reusing the per-job TA objects (perf-survey item 7)
  is worth its risk. It touches the objects' lifetime, which §8's faults
  also touch, so it is not done blind.
- `WESTON_REPAINT_WINDOW=N` (tools/tablet/weston-run.sh, a script deploy):
  Weston's `[core] repaint-window`. With a composite under about 9 ms, a
  window of 12-15 ms lets Weston make every vblank.
- Kicking the next job's 3D straight from the completion path, and a
  second job queued behind the running one, are what stage c does
  (`job_kick_pending()`, credit 2): with `sgx544_overlap>=2` a back-to-back
  job's TA stage runs during the 3D before it, and the completion path
  kicks its 3D before it signals. Nothing in serial mode can kick from the
  completion path, because the host must run the TA between two 3Ds.
- No CPU wait on the TA before the 3D is queued is possible in serial mode
  either. The TA is driven by the host, and its finish has no interrupt we
  know of (EVENT_STATUS b13 is acked by the microkernel's dispatcher,
  §4). In stage c the wait is hidden under the 3D before it.

## 10. Stage c against the capture questions

Stage c (modes 2 and 3) is built (§2). It needs no answer before its first
run: every unknown is a parameter and the run order is in §6. What each
question can and cannot learn from our own driver:

| Q | Our driver, safely | Needs the capture |
|---|---|---|
| Q1 PB and free lists | Halves make the TA's and the 3D's pages disjoint (stage a passed). `sgx544_ta_dpm_log=3` (b1, new) logs the TA's five DPM counters (0x0700, 0x070c, 0x0710, 0x0724, 0x072c) after the hand-over and again once the render has ended, in serial runs. If the 3D's page return and the end commit leave them alone, TA N+1 can't be disturbed through them. `sgx544_ovl_dealloc=0` then removes the page return from overlapped renders altogether | Whether the original driver shares one PB, if halves cost too much memory or partial renders |
| Q2 0x0664 | A/B `sgx544_ovl_load_sel` 0 against 5 in mode 2, with every quad checked. Only matters if Q1's log shows shared counters | Its meaning |
| Q3 DPM slots, the state clear beside a 3D | Not without overlap: the first mode-2 run is the test (a broken 3D times out and resets, as in the stage runs), then `sgx544_ovl_begin_late=1` for the five scene-start writes | The slot numbers, if mode 2 fails and begin_late doesn't fix it |
| Q4 invalidates | A/B `sgx544_ovl_ta_inval` 1 against 0, every quad checked (a dropped 3D line is a wrong pixel). 1, the full set, is the safe side | Which bits the original driver uses, only to drop work |
| Q5 BIF lists | Mode 2 needs none: one VM, one directory. Mode 3 is A/B against mode 2 with two processes, every quad checked | Only if mode 3 fails |
| Q6 the render's end during a TA | The Q1 log (after the hand-over against after the render) shows what the end commit writes to the TA's side in serial runs. In mode 2 it then runs beside a TA, on the other half | Whether the original driver holds the TA during it, if mode 2 fails |

So the capture is needed only if a mode-2 run fails and the A/B parameters
don't fix it. Expected gain (§9): up to about 7% in a GPU-bound scene
(effect2d under Weston), about 2% in the six-scene mix.

**Tablet plan, 6 GPU runs** (`runs-2026-12-17/overlap/run.sh`, with
`KOF=overlap2`, which is `out/powervr_sgx/powervr_sgx-overlap2.ko`: the `overlap`
build, job_timing=1, the render microkernel, the merged Weston libs from
`L`, then `R`):

| # | part | what | answers |
|---|---|---|---|
| 1 | `qh` | sched_highpri=1, six scenes, Weston | ready gaps against sbg6 (121 us median); the split by the new columns |
| 2 | `dpm` | sgx_quad544 serial, `sgx544_ta_dpm_log=3` | Q1, Q6 on our own driver |
| 3-4 | `c2` | mode 2: quads checked, then six scenes under Weston | stage c's first run: overlap in the ring, FPS, no resets |
| 5-6 | `c3` | mode 3: six scenes under Weston, then two processes at once | cross-VM overlap (Q5) |

If run 3 fails: `sgx544_ovl_ta_inval=0`, then `sgx544_ovl_begin_late=1`,
then `sgx544_ovl_dealloc=0` (§6), each as one more run in place of 5-6.

## 11. Stage c and d on `ovl2`: overlap on by default

**O, 2026-12-19, `ovl2` (from `dr`), the render microkernel unchanged**
(runs-2026-12-19/ovl2/). On `overlap` (2026-12-17) mode 2 under Weston ended in TA
finish time-outs (the TA pass never finished beside a 3D, `c2g6`), and every A/B of §6 failed
the same way. On `dr`'s code, with no change to the overlap path, mode 2 runs clean. What
changed between the two is `dr`'s own work, among it the idle-directory race of §8
(`dir_list0_lock`); which change it was is not proven.

sm_jelly has a `pipelined` mode for this (tools/stock-mini/bench/sm_jelly.c): `glFlush` a
frame and no wait, so the winsys queues frames ahead (its six slots), and one `glFinish` and
readback at the end. Its `CHECK` lines then come from the same last frame as `serialized`
mode. The job ring's frame period (completion to completion) is the measure; the client's
own median also shows the GPU's pace. `wall_ms` includes a client-side stall that every
mode has (about 0.75 s near the 24th job, the client's CPU, also in serialized runs with the
serial module).

Medians from the job ring, ms:

| run | frames | client | module | TA | 3D | period | TA inside the 3D before it | CHECK |
|---|---|---|---|---|---|---|---|---|
| 2048x1536 | 100 | serialized | serial | 3.48 | 37.82 | 43.21 | 0% | as serial |
| 2048x1536 | 100 | pipelined | serial | 3.57 | 37.86 | 41.56 | 0% | as serial |
| 2048x1536 | 100 | pipelined | mode 2 (default) | 4.79 | 39.67 | 39.72 | 100% | as serial |
| 2048x1536 | 1000 | pipelined | mode 2 | 3.68 | 37.81 | 37.86 | 100% | as serial (1000 frames) |
| 2048x1536 | 1200 | pipelined | mode 2 (default) | 4.87 | 37.29 | 37.34 | 100% | - |
| 800x600 | 100 | serialized | serial | 2.99 | 8.04 | 12.12 | 0% | as serial |
| 800x600 | 100 | pipelined | serial | 3.00 | 8.14 | 11.19 | 0% | as serial |
| 800x600 | 1000 | pipelined | mode 2 | 4.08 | 9.19 | 9.24 | 98% | as serial (1000 frames) |
| 800x600, two processes | 2x300 | pipelined | mode 2 (default) | 4.13 | 9.34 | 9.39 | 97% | as serial, both |

- The TA hides under the 3D: the period comes down to the 3D's time (2048x1536: 43.2 ms with
  a serialized client, 41.6 pipelined, 37.3-39.7 with overlap; 800x600: 12.1, 11.2, 9.2-9.5).
- The 3D slows when a TA runs beside it: 800x600 8.0 to 9.2-9.5 ms, 2048x1536 about 0 to
  1.9 ms. `sgx544_ovl_ta_inval=0` (the TA's own invalidates, as the original driver does,
  overlap-spec FINDINGS.md §4.1) changes nothing (300 frames each: 3D 9.30 against 9.31 ms,
  38.72 against 38.71 ms; same CHECK), so it is the two sharing the cores and memory, not
  the invalidates. The TA also takes longer beside a 3D (3.0 to 4.1 ms), which it can afford.
- A serialized client (glFinish every frame) gets nothing: it never queues a second job.
- glmark2 under Weston (the dr Weston libs): jellyfish fullscreen 23 FPS (serial) to 25
  (mode 2) and 24 (mode 3); desktop blur 28 to 32 (mode 2) and 25 (mode 3).
- **Mode 3 hung one 3D** (desktop blur under Weston: "job timed out", one reset, recovered).
  Its cross-VM routing (§2.4) differs from the original driver's list choice (FINDINGS §4.3:
  each unit picks a list holding its directory or an empty one, never the list the other
  unit's nibble points at). Mode 3 stays a switch; mode 2 holds a job from another VM while
  the 3D before it runs.

**Stage d (done):** `sgx544_overlap` defaults to 2 and `sgx544_pb_halves` to 1 (the PB
32 MiB). `sgx544_overlap=0 sgx544_pb_halves=0` gives the serial path back for A/B. With the defaults
(module ovl2b, no parameters): the dEQP lists float42 42/42, tex50p 49/50 (one not supported, as
before), tex50m 50/50, smp48 48/48, nothing new against the baselines; glmark2 jellyfish 25 FPS
and desktop blur 32; sm_jelly 1200 frames at 2048x1536 and two processes at 800x600; no time-out,
reset or fault in any of them.

Not done, from overlap-spec FINDINGS.md §7 (each a risky register change that today's
working path doesn't need): one shared PB with the free list reloaded only on a PB change
(step 2, halves stay instead), the page release moved from the 3D's start to its end
(step 3: ours writes 0x063c = 3 at the 3D's set-up and the microkernel commits it at the
end, which already gives the release at the end), the slot pick opposite the 3D's
(step 4), stock's directory-list choice for mode 3 (step 6), the TPC flush at the scene's
end (step 7) and OOM beside a 3D (step 9). Step 6 is the one that would make mode 3 safe.

## 12. The hangs of mode 2, the held job's turn and the page count

**The held job.** A job held for another VM's 3D (§2.4) waited for the last job sent, and by
the time that ended the running VM had sent the next, so a compositor's frame waited up to
2.4 s. The held job's scheduled fence is now the turn (`ovl.turn`): every other job waits for
it, one that takes all the credits too. It can't deadlock. The scheduler calls `prepare_job`
only when a job's own dependencies have signalled, so the held job waits for the job on the
GPU alone; the others wait for the held one alone; a killed job's scheduled fence signals too.

**The geometry hang.** The TA stage beside a 3D never finishes. In the logs of 2026-12-17 and
2026-12-19, 21 of the 23 first hangs after a start have a live page count (0x0724's high half)
below 0, with the free list's head still at the half's first page: the TA has not had one
page. The scene's load had set the count to 0 while the 3D still returned the last scene's
pages. The halves (§2.5) keep the pages apart, but there is one count.

**It can be made on purpose.** `sgx544_ovl_load_wait_us` (bring-up, default 0) waits between
the load and the kick, so that the 3D's returns come first. With 15 ms the first overlapped
scene hangs, its count at -148 to -151 and no page taken.

**The 3D hang.** The 3D's job never completes. The render has ended, but the microkernel lost
its end event, which came together with the next scene's TA_FINISHED (ta-3d-single-list.md §10).
Whether `clear` hangs the same way is open.

`pvrsgx_ta_hang_log()` logs at either time-out: the free lists, thresholds, counts and slots;
which of the render's two events the microkernel waits for, and how many pages-freed events
it had; and how long ago the last scene was loaded and kicked and the last job ended.

### What was tried

**A start count for each scene** (the pages the scene before took; removed again). The first
hang then had a positive count, but the scenes still hung, so the count isn't the only
trouble. A scene was seen to end in the other half. A return linked into the half just
relinked would explain that, but no such link has been seen: in the two runs that logged the
links, the count hung every pair first.

**One list, loaded only when the GPU is idle** (`sgx544_ovl_one_list`, default 0;
ta-3d-single-list.md §8). jellyfish, 800x600, 65 frames, each frame's hash against overlap off,
the list walked in memory at the hand-overs (`sgx544_ovl_list_check`):

| wait before the TA | hangs | wrong frames | the list |
|---|---|---|---|
| none | 0 | 0 | about 149 pages gone from it every second scene, the count right |
| none, counters logged (slower) | 0 | 0 | list and count agree, but both lose pages: 152 to 299 in use |
| 15 ms: the 3D has returned its pages | 0 | 0 | right |
| 5 ms: in the middle of the returns | 1 (the 3D) | 6 | the end marker in the middle, the count climbing |

So the TA may not take pages while the 3D returns them. Returning them all at the render's end
isn't enough either, when that falls in the next scene's kicks. They are returned between the
TA and the next 3D instead (ta-3d-single-list.md §9 and §10).

## 13. Overlap by default: the image picks, and the check list

The kernel's defaults are now `sgx544_overlap=-1` and `sgx544_ovl_one_list=-1`: the module
picks by the microkernel image it loads. An image whose features have both the host's release
(bit 9) and the host's events (bit 10), `PVRSGX_UKFW_FEATURES_FOR_ONE_LIST`, gets mode 2 on the
one free list, the form of ta-3d-single-list.md §10-12, which ran its 54 long comparisons with no
hang, fault or wrong frame. Any other image gets mode 0, the serial path, untouched: the
installed image (md5 8136e31a, features 0x182) keeps today's behavior with the new module. An
explicit value of either parameter is taken as before; `sgx544_ovl_one_list=1` with an image
that lacks the two bits warns once, since a TA beside a 3D can then break the list (§12).

The halves (`sgx544_pb_halves=1`) stay opt-in. Their scenes share one page count, and that hangs
a TA beside a 3D now and then (§12); nothing picks them by default.

**The image.** `ukernel/build.py` builds the one-list image from this tree byte for byte as the
one that ran those tests (md5 a310122f, features 0x682): the options of 8136e31a
(`UK_XFER_CONST_DROP=0x63c,0x480 UK_TA_FINISH_GUARD=1 UK_USSE2_GUESS=idf`) with
`UK_XR_RELEASE_BY_HOST=1 UK_HOST_EVENTS=1` in place of `UK_HOST_TA_EVENTS=1`, packed with
features 0x682. With the same tree and assembler, 8136e31a comes out byte for byte too. Making
overlap the tablet's default is then a matter of installing that image, with a module that has
this change; a module without it would run the image serially.

**The check list.** Each item says how it is shown, and whether it has been.

| | check | how | shown |
|---|---|---|---|
| 1 | the installed image keeps the serial path | the module with no parameters: no "overlap mode" line, one PB of the size asked for | job-ovl1 |
| 2 | the one-list image turns it on | the same module and parameters, image a310122f: "mode 2, one free list", the PB twice the size | job-ovl1 |
| 3 | frames are right | sm_jelly's CHECK lines at 800x600 and 2048x1536, and vkcube's saved frames at the same frame numbers, the same as with overlap off | job-ovl1 |
| 4 | no time-out, reset, fault or lost device | every run's kernel log | job-ovl1 |
| 5 | the list stays right | `sgx544_ovl_list_check=1` in one sm_jelly run: no list found wrong | job-ovl1; §12 of the single list (54 runs) |
| 6 | two processes (two VMs) | two sm_jelly at once: the held job's turn (§12) | job-ovl1; the single list's nine two-client runs |
| 7 | the GL and dEQP results | pass50 and fbo50 against the baselines | job-ovl1 |
| 8 | Vulkan and GL presenting on the panel | vkcube, glcube: frame times, the job ring's TA beside the 3D | job-ovl1 |
| 9 | out of pages beside a 3D | 200 pages asked for, the jellyfish twice | the single list §11 (21 times in each of three runs) |
| 10 | Weston between a client's frames | glmark2 under Weston, the scanout checked | job-ovl2: jellyfish 25 -> 27, desktop blur 23 -> 24 (scores), 0 wrong, 0 late |
| 11 | a reset while both run; a client killed mid-scene | a scene larger than the buffer beside a 3D (12); a killed sm_jelly | killed client: job-ovl2 (the next client right); the reset: job-ovl3 |
| 12 | a scene larger than the whole buffer | `SGX_PB_PAGES` small, every fifth scene twelve jellyfish: times out and resets, as with overlap off (no partial render); the next client right | job-ovl3 |
| 13 | a long soak | glmark2 jellyfish under Weston for 25 minutes; hours with the dEQP GLES2 lists still to do | job-ovl3 |
| 14 | other core counts | three cores (SGX544MP3), one core (only per-core scenes overlap; Mesa makes no others now) | not yet |

Items 10 to 13 are what to show before the image is installed as the default; 14 before another
board gets an image with the two bits.

**Results.** job-ovl1 and job-ovl2 (2026-12-24): every check of items 1 to 8, 10 and the killed client
held, with no time-out, reset, fault or lost device. sm_jelly pipelined, ms a frame, installed image
against the one-list image: 800x600 7.21 -> 6.80, 1024x768 10.03 -> 9.63, 2048x1536 31.21 -> 30.28.
vkcube unpaced 38.8 -> 40.4 FPS, glcube 39.7 -> 41.2; paced vkcube still holds two vblanks (292 of
298). The TA beside a 3D takes 1.5 -> 2.2-2.9 ms and the 3D 5.6 -> 6.7 ms at 800x600, and the frame
still gains, so the module needs no pick by render size. `sgx544_ovl_list_check=1` costs about 2 ms
a frame here (8.75 ms): it walks the whole one list, uncached, at each scene's start and hand-over, so
runs that time overlap leave it off.
