<!-- SPDX-License-Identifier: MIT -->
<!-- Copyright © 2026 Andrew Haines -->

# SGX544 timing: measured costs, the counters, and the model

This page holds what the shader core (USSE2) costs in GPU cycles on the A31's SGX544MP2
(two cores at 300 MHz), as our own probes measured it. The compiler can use it to trade
registers, spills and instruction choices, and the emulator to estimate time. Tags: **C**
means confirmed on the hardware (with the date), **U** means unknown, and **ASSUMPTION**
marks a guess the model makes until a run settles it.

The runs are in the runs repository, `runs-2026-12-26/timing` (README there). The probe is
`mesa/tests/sgx_regpress544.c`, group `occ`. Each point draws a full-screen quad at
1024 x 768 for 60 frames, and its time is the bank 0 timer over the timed 3D jobs (the
job ring, `job_timing=2`). The one-task probes are our own probe generator on the `timing` build
(the edm_task harness in bring-up mode).

The probes:

- `ad`: a dependent chain of vec4 multiply-adds on one value;
- `ai`: four independent chains of the same kind;
- `m1`/`m4`: the chain, then 1 or 4 dependent reads scattered over a 4 MiB texture (misses);
- `h1`/`h4`: the same reads with their coordinates inside a texel or two (hits).

The coefficients are uniforms, so NIR folds no steps, and the window stays 8 to 20.
`steps=K` sets the length. The emulator counted each program's words (`emu-words.txt`):
`ad` takes 2K + 7 words, and `ai` takes 8K + 15.

## The window: why 40 or more registers run slower

**The hardware sizes a pixel task by the pixel control word's window field (b27-31), not by
the DOUTU word's temporaries count (C 2026-12-26).** `ad` at steps 32 ran 26.98 ms a frame
with DOUTU's count padded by anything from 0 to 96 (13 points, within 0.03 ms), and 21.68 ms
for `m4` from 0 to 48. Padding the window alone (SGX_FS_WINDOW_EXTRA), or the compiler's own
count (SGX_FS_TEMPS_EXTRA, which pads the window too), gives the steps below.

**Time against the window, the program unchanged (C 2026-12-26):**

| window | 8-28 | 32 | 36-48 | 52-60 | 64 | 68-92 | 96 |
|---|---|---|---|---|---|---|---|
| `ad` 32 steps, 71 words (ms) | 26.1-28.4 | 44.9 | 26.2-28.2 | 53.5-53.7 | 87.3 | 55.4-61.1 | 92.0 |
| `ai` 8 steps, 79 words (ms) | 29.4-31.2 | 47.0 | 29.5-31.5 | 59.9-61.4 | 86.6 | 63.1-67.1 | n/a |
| `m1` 8 steps, 1 read (ms) | 10.4-11.3 | 17.4 | 10.7-11.2 | 27.8-29.8 | 41.1 | 26.2-31.2 | 37.4 |
| `m4` 8 steps, 4 reads (ms) | 21.7-21.9 | n/a | 22.0-22.4 | 59.9-66.1 | n/a | 48.7-59.8 | 64.7 |
| `h4` 8 steps, 4 hits (ms) | 21.2-21.4 | n/a | 21.4-22.0 | 64.4 | n/a | n/a | n/a |

What the table shows:

- **Full speed up to a window of 48, then a step between 48 and 52.** Past the step, ALU
  words cost 1.89 times as much. `ad`'s slope is 0.736 ms a word at 52, against 0.390 at 8.
  The dependent and the independent chains step alike (2.04 and 2.09 at 52), so a task gets
  no help from its own independent work. With today's pctl table (the `unified` build),
  windows 36 to 48 are as fast as 8 (C 2026-12-26). So the 40-or-more slowdown seen
  before belongs to an older table or to a program that also samples. Which one is **U**,
  since the old runs were not repeated.
- **Samples are hidden below the step and exposed above it.** At a window of 48 or less, a
  dependent read costs nothing beyond its words: `h1` at 31 words ran 11.18 ms, and the ALU
  slope gives 11.4. Above the step each read costs about 4.0 ms a frame (3.85-4.2 ms, from
  `m1`, `h1` and `m4` against `ad` at 52). That is about 10 words at full speed, and **hits
  cost as much as misses**, so the cost is the sampler's latency, not memory (C 2026-12-26).
- **A window that is a multiple of 32 costs about 1.65 times again**: 1.70 at 32, 1.63 at 64
  and 1.64 at 96, against their neighbors (C 2026-12-26). The pctl bits are the same at 32
  as at 36 and 40, which run at full speed. Why is **U**. It looks like a register-bank
  stride, **guess**. So the driver never declares 32 or 64: it declares 36 or 68 instead
  (below, "What the compiler and the driver do with it").
- **A long program past the step costs more again.** At 52, `ad` at 135 words took 165.7 ms
  where the slope gives 100.8, and `ai` at 143 words is the same (×1.64). At windows 8-16
  nothing extra was seen up to 143 words (C 2026-12-26). ASSUMPTION: the threshold is the
  cost notes' 128; nothing between 79 and 135 words was run. Probable cause: instruction
  fetch is no longer hidden.

**Which hypothesis holds.** It is (1): above the step, fewer tasks interleave, so latency
(the pipe's own, and the sampler's) is no longer hidden. It is not (2): registers are not
paged to memory. The memory-request counter (0x0eb4, below) reads the same at 52 as at 48:
4821 against about 4750 a job for `ad`, and 11059 against 10756 for `m4`. Exactly what fills
up at 52 is **U**. The simple form "pool / window tasks resident" does not fit both the step
and the one-task cost below with a single pool size. A task here is one quad (below), so a
resident task needs 4 × window registers, and the step at 52 fits a pool of about 2 × 4 × 48
= 384 to 4 × 4 × 52 = 832 registers a pipe depending on how many tasks full speed needs.
**U**: settle it with a counter that counts resident tasks, if one exists, or with windows
48/52 at several b22-24 values (risky past 48: two-DOUTI tasks hung there before).

**Pool step positions for the compiler (C 2026-12-26):** full speed to 48; slow (×1.89 ALU,
plus about 10 words a sample) from 52 to 96; ×1.65 at 32, 64 and 96.

## Shader-core costs

| what | cost | how measured |
|---|---|---|
| a pixel word at full occupancy | 0.390 ms a word over 1024 x 768 on both cores = 0.298 core-cycles a pixel-word, about 1.19 pipe-cycles a pixel-word over four pipes | `ad` 8-64 steps at window 8 (C 2026-12-26) |
| the same, four independent chains | 0.405 ms a word | `ai` 2-16 steps at window 16 (C 2026-12-26) |
| a pixel word above the step (window 52-96) | 0.736 ms a word = 2.25 pipe-cycles a pixel-word | `ad` at 52 (C 2026-12-26) |
| a dependent read, window ≤ 48 | 0 beyond its words, hit or miss | `h1`, `m1`, `h4`, `m4` (C 2026-12-26) |
| a dependent read, window 52-96 | about 4.0 ms a frame = 12 pipe-cycles a pixel, about 47 cycles a task | the same at 52 (C 2026-12-26) |
| any word in a lone event task | 18.5 ± 0.6 cycles (fma, fmul, fadd, frcp, frsq, fexp2, flog2, imae, or; one chain or 2, 4 or 8 interleaved) | edm one-task probes, slope over 112 words, TIMER is the clock / 16 (C 2026-12-26) |
| a dword load and its wdf in a lone task | about 49 cycles a pair (16 pairs: 51 ticks) | `ld-d1-16` (C 2026-12-26); the 128-pair run and four loads under one wdf wrote nothing back (**U**) |
| an sa (secondary) operand read, full occupancy | extra issue time, in words (destination r; fma is a * b + c): fma r, r, sa, sa +0.22; fma r, r, sa, r +0.06; fma r, r, r, sa +0.17; fma r, pa, sa, sa +0.13; fma r, pa, sa, r +0.07; fma r, pa, r, sa +0.29; fmul/fadd/fmax r, r, sa +0.22; fmul r, pa, sa +0.13; sa and r words alternating: half; pa and r operands free; sa16-sa31 cost the same as sa0-sa15 | superopt6 satime w1/w2: 96-word bodies, Fire pinned, A31 and S4; the three agree within 0.01 word (C 2026-12-28) |
| the secondary's size (16 against 23 values written) | 0 (within 0.1%) | satime w4, the same words under both, Fire pinned (C 2026-12-28) |
| fdual (class 0x04) dp3.rsq or mul.rcp | one word: the same as fdp3, frsq or frcp alone, so its second op is free | satime w3, Fire pinned (C 2026-12-28) |
| a limm | one word, like an fma | satime lim3 (C 2026-12-28) |
| an sa operand read into a pa destination, window 44 | the destination alone +0.02 of a word; fma pa, r, sa, r +0.045; fmax pa, r, sa +0.22: what the same read costs into r. A dependent chain of such words (fmax pa then fmin pa reading it, each with sa) costs no more than independent ones; limm r, #k then fma pa, pa, sa, r is 2.18 words, two limms and fma pa, pa, r, r 2.99 | superopt7 satime w5, the A31 (C 2026-12-28) |
| the same at a window of 56 | fma r, r, sa, sa +0.31; fma r, r, sa, r +0.06; fmax pa, r, sa +0.23; the fmax/fmin pa chain with sa +0.07; fma r with sa where r reads sa +0.32; the limm + fma form 2.32 words against 3.0 | superopt7 satime w5x (SGX_FS_TEMPS_EXTRA=12), the A31 (C 2026-12-28) |
| the secondary's size, A31 | 0: three more padded rows (SGX_SEC_PAD_ROWS=3) on bump_normals, terrain and y_u_v | superopt7 s1b (C 2026-12-28) |
| SGX_SEC_SA_WIDE=23 on glmark2 terrain (windows 52 and 56) | +1.3% A31, +1.5 to 1.7% S4, +1.3% Fire, every run, while bump_normals (-6.4%) and y_u_v (-12%) gain on all three. The words terrain's wide form moves to sa are cheaper alone at both windows (the rows above), so what costs terrain is **U** | superopt7 s1w, s1x2 (C 2026-12-28) |
| a dependent read's wait sunk past the words that need nothing of it, window 56 | glmark2 terrain (five reads, each waited for at once): 430.7 -> 387.5 ms A31, 269.8 -> 243.4 S4 with every read's wait sunk; 431.2 -> 400.4, 269.9 -> 250.4 and 1331.6 -> 1222.4 (Fire) sinking only the reads of pa and sa (four of the five: the default since superopt7). At small windows nothing or worse: ideas_logo_shadow +2.4% S4, jellyfish (window 32) -1% | superopt7 s4w, s4b, r2sink (C 2026-12-28) |
| a texel times a uniform as one four-lane F16 word (fmul16 pa, pa, sa) and the pack, against the F32 multiply per channel | glmark2 terrain_overlay 7 words -> 2: 8.46 -> 3.62 ms A31, 5.28 -> 2.20 S4 (8 blended draws of 512x512): the program was word-bound | superopt7 r2f16 (C 2026-12-28) |
| SGX_SEC_SA_WIDE=23 on terrain, measured again | the program and its secondary are the same as the narrow ones (salitwindow selects the narrow form). The 1% was the compile of terrain's blended variant, which salitwindow selects twice, inside the timed frames. With one blended frame drawn before the clock starts: -0.0% on the A31, S4 and Fire. Timed with that compile again (CORPUS_NOWARM): +1.3% A31, +0.8% S4. bump_normals -6.3/-6.2/-6.4%, y_u_v -12.1% on all three, rgba_matrix -2.6/-1.6/-2.6% | superopt8 s1n, s1c (C 2026-12-28) |
| a dependent read's texel and coordinate in temporaries in a program past the pa window (eagertemps), terrain | the window falls from 60 to 48, under the 52 step; 150 -> 145 words. 366.8 -> 135.2 ms on the A31, 231.0 -> 85.2 on the S4 and 1144.8 -> 422.4 on the Fire (-63% on all three). These are the step's 4 ms a read and 2.25 against 1.19 cycles a word | superopt8 s3e (C 2026-12-28) |
| two copies fewer a read, the coordinate read from r (coordprop), terrain at window 60 | 150 -> 140 words: -5.2% A31, -4.9% S4, -5.2% Fire; with nowdfsinkpa -6.0%, -6.1%, -6.2% | superopt8 s7a (C 2026-12-28) |
| wdfsink without the words that read or write pa, terrain | -1.1% A31, -1.0% S4, -1.1% Fire (the same words, fewer under the read) | superopt8 s4p2 (C 2026-12-28) |
| a 103-word program at a window of 92 against the same function as 157 words at 28 (c3-lp_brk: an unrolled loop with a break, its select chain made front to back, selfold) | 142.0 -> 106.8 ms on the S4 (-24.8%): past the step a word costs about twice, and the longer program under the step wins. The reverse, c2-loop_v 55 words at 44 -> 77 at 28, costs +38.6%: under the step the words count. The cost model's x3 for programs over 128 words below the step (S2_COST_FAST_LONG_MUL) would have refused the first; selfold's choice leaves it out | superopt10 sf A/B, S4 (C 2026-12-29) |
| two words fewer in a 43-word program (glmark2 bump_normals 43 -> 41, an fma's factors swapped so the uniform column needs no copy; fmaswap) | 25.10 -> 24.34 ms S4 (-3.0%); ideas_logo 69 -> 65 words -2.6%, ideas_lamp_lit 194 -> 189 -2.7% | superopt10 fs1, S4 (C 2026-12-29) |
| the coordinate from r for a 2D bias read too (coordpropx: 2 copies fewer) | c1-tex_bias, tx_nd_bias 7 -> 5 words: -26.9% S4, -27.8% Fire, the same pixels and checksums. The cube form (3 copies fewer) timed -4.4% S4 / -4.5% Fire on a seamless textureCube (215 -> 209 words), tx_dep_cube -3.5/-3.6%, tx_dep_cubeb -2.7/-2.3%, but it is wrong on mipmapped seamless cubes (usse2-isa.md), so it is not used. The glmark2/Weston bench list has no such read: within 0.8% (S4) | superopt9 cx1, vm1 (C 2026-12-28) |
| a fifth dependent read's state in sa16-19 (depquad5), why it was slower | with round 8's rules depquad5 makes the fifth read a wdfsink candidate (its state no longer in r): 6 words go under it, against 0 without. Terrain's 8.6-10.7% is that read with words under it and its state in sa16+ (**U** on the hardware: no probe run). Under round 9's defaults depquad5 gives terrain 128 words but 26 temporaries (window 52, over the step), so it stays opt-in | superopt9 PC listings (C 2026-12-28) |
| the draw's secondary placed again for every draw against once while its words are the same (s544_place_pixel's last_sec) | 8 blended 512x512 draws of one program and uniforms: y_u_v +5.2% A31 and S4 every round; bump_normals +0.5/+0.6%, terrain +0.3/+0.5%, rgba -0.1% S4 (A31 noise). So the reuse that exists pays, on the GPU | superopt9 m5, lib-meas (C 2026-12-28) |
| the host's time for a draw whose program and uniforms are the last draw's (200 draws of 16x16) | A31: 91-124 µs a draw, of which the program lookup (draw_programs) 42-77 µs, the record 16-23, textures 3-10, sgx_usse2_hoist_values 0.9-3.5, the sa values and the secondary's words and place 1.8-5.4 µs. S4 (1.2 GHz cap): 55-75 µs, programs 22-38, record 13-17, hoist 1.5-2.7, the secondary 3.1-5.6. The secondary is 2-9% of a draw; skipping it would save at most that | superopt9 m5 cpu (C 2026-12-28) |
| the host's time for a draw of `sgx_apibench544 gl draws` (1024x768, 400 frames; each draw's uniforms change, so it is specialized again from the memo) | Before superopt12: A31 96 µs a draw (38.4 ms of CPU a frame), S4 50 µs (20.2 ms), Fire 63 µs (25.2 ms). A SIGPROF sample of the A31 (2657 samples) put 25% of it in memcpy, memset and musl's byte-at-a-time memcmp: the specialization cleared and copied its 4.9 KiB value table about five times a draw and compared its keys byte by byte, and two clock_gettime calls a draw (system calls on the A31) timed its stats. Without them (superopt12): A31 72 µs (28.6 ms, -25%), S4 36 µs (14.5 ms, -28%), Fire 51 µs (20.4 ms, -19%). What is left at the top of the A31 profile: the submit ioctl, the program fingerprint, the TA state task's literal loads and the code cache | superopt12 s2 (C 2026-12-29) |
| a fifth read's state in sa16-19 (depquad5), terrain | 4 words and 4 temporaries fewer, window 60 -> 56, yet +10.3% A31 and +10.7% S4. With nowdfsinkpa: +8.6%, +8.8%, Fire +8.6%. With no wdfsink at all: +0.2% and +0.5%. The fifth read's wait sunk past the words after it costs, and why is **U** | superopt8 s4q, s4p1, s4r (C 2026-12-28) |
| two independent reads under one wdf (waitgroup), with one frame drawn before the clock | y_uv +3.6%, y_u_v +1.1%, logo_shadow -0.4% on the A31: slower again, as in superopt2 | superopt8 s5w (C 2026-12-28) |

What these say:

- **One task alone issues a word only every 18-19 cycles, whatever the word and whatever its
  dependences.** So the pipe interleaves tasks, and full speed needs several resident. At
  full occupancy a pipe does about one pixel-word a cycle. In a lone task the pipe shows no
  class differences (scalar functions, integer and float all alike) and no dependent-result
  stall beyond that turnaround (C 2026-12-26). The cost of the forms against each other at
  full occupancy is **U**, except fmad (`ad`/`ai`); the F16 forms, efo and smp variants are
  not run yet.
- **Two cores together:** every run used both cores, as the rules require, so the scaling
  is **U**. The task counts below show the two cores' share of each render as even.

## The counters (Phase C)

The counters need no setup on the A31: they counted from module load. pvrsgx_perf_ctl (the
debugfs write of 0x0e80) was not used. job_timing=2 now samples them per job
(pvrsgx_perf_counters, the `timing` build). The bit layout of 0x0e80 itself is **U**.
Per job, per core (C 2026-12-26, all probes):

| register | counts | evidence |
|---|---|---|
| 0x0b08, 0x0b14, 0x0b88, 0x0b94 (b0-15) | pixel tasks started on pipes 0, 1, 2 and 3 (b16 flags the pipe empty at the read, so a delta's b16-31 are noise) | 25,400 a pipe a frame with pctl b22-24 = 1, 13,095 with 2, 6,935 with 4 (window 8). 393,216 pixels a core = 98,304 quads, so one task is one quad at 1, two at 2 and four at 4 |
| 0x0b10 | event tasks on pipe 0 (the microkernel's) | grows with the job's time, one every 2,370-2,460 cycles |
| 0x0e88 | 1 a render | every job |
| 0x0e90 | cycles from the kick to the end | 0.99-1.00 times the bank 0 timer × 16 |
| 0x0e98 | the same less 252 | |
| 0x0eb8 | the same less 1,260 (cycles some unit was busy, **guess**) | |
| 0x0ebc | quads shaded by the core | 98,312 for 1024 x 768, two cores (98,304 a core) |
| 0x0ec0 | 16 × 0x0ebc: bytes the pixel back end wrote, **guess** (4 pixels × 4 bytes) | always exactly 16× |
| 0x0eb4 | memory read requests (texture misses and others) | about 4,700 for every ALU probe (the frame's own traffic); 10,756 for `m4`, 4,706 for `h4`; 425,610 for `m1` at 2 steps (the most scattered) |
| 0x0ec4 | memory stall cycles, **guess** | 3.8 M with `m1` at 2 steps; hundreds to tens of thousands elsewhere |
| 0x0b40-0x0b7c | not counters: they step by 0x1000 × n a job, the same in every word | as in sgx544-a31.md |

Pctl b22-24 thus settles as **the quads in a pixel task** (C 2026-12-26). It had no effect
on time at windows 8 and 40 (26.8-27.2 ms for 1, 2 and 4).

## The model

The emulator (`SGXEMU_TIME_OCC=1` with `SGXEMU_TIME`, the `emu-timing` build) and
`tools/usc/usse_sim.py` (`cost_occ`) carry the window rule above. The emulator's is opt-in:
without the variable, and in usse_sim's `cost()`, the old cost notes stay as they were. The
compiler's `s2_cost` takes the rule since the `occcost` build (below). See
the emulator's README ("The measured window") for how it fits the rest of the estimate.

How far off it is, per workload (the mean of |predicted / measured - 1| over the
2026-12-26 points, emulator 3D time against the bank 0 timer):

| workload | points | old cost notes | `SGXEMU_TIME_OCC=1` |
|---|---|---|---|
| ALU and read slopes at the program's own window (b1) | 14 | 14.1% | 13.0% |
| window sweep, ALU (a1) | 23 | 23.3% | 5.8% |
| window sweep, reads (a2) | 23 | 25.3% | 6.6% |
| DOUTU and compiler-count padding (a3) | 22 | 60.4% | 9.3% |
| `m4` and `h4` padded to 64-96 (a4, a5) | 22 | 77% | 23% |
| 48 against 52, all probes and lengths (d1) | 28 | 93.4% | 9.5% |
| all | 132 | 52.7% | 10.9% |

The worst points: a program that samples at windows 64-96 is predicted up to 70% high.
The sample cost there is lower than at 52, and the multiple-of-32 factor is 1.3-1.6 with
samples, not 1.65. `m1` at 2 steps is predicted three times low: its scattered reads make
425,000 memory requests a frame (0x0eb4), against about 5,000 for the others, so memory
bounds it, and the model has no memory cost.

On the real references in the emulator's README (jellyfish, `fs_dep`, `fs_const`, vkcube,
job-vk3t), no program has a window past 24 or more than 128 words. There the new model
gives the same units as the old one, and so the same predictions and errors: -3% to +12%,
apart from the two cases the README can't explain. This follows from the code, not from
a rerun. A real frame that the model changes still needs to be measured: a GL program at
a window of 52 or more, or one that samples at 28-48, where the old notes predicted a
slowdown that the hardware doesn't have.

## What the compiler and the driver do with it

Since the `occcost` build (2026-12-26), on the SGX544 only (the USSE2 backend and the SGX544 winsys;
the other cores' paths are as they were):

- **The driver steps over 32 and 64.** A pixel window that would be 32 or 64 registers is
  declared 36 or 68 (`s544_window_temps`, sgx_frame544_rec.c). The pctl rows are the same
  (29-36 and 57-68), so only the window field moves. 96 is the field's top and stays. 48 is
  no multiple of 32, so no program crosses from full speed to the step this way.
  `SGX_FS_WINDOW_BANK_PAD=0` turns it off; the probes' `SGX_FS_WINDOW_EXTRA` and
  `SGX_FS_TEMPS_EXTRA` turn it off too, so their windows stay exact.
- **`s2_cost` (sgx2_compile.c) is the measured rule**, in hundredths of a word: a word costs one
  to a window of 48 (`S2_COST_FULL_SPEED_WINDOW_REGS`), 1.89 past it, plus 10.2 words a sample
  (smp; `sgx_shader.n_tex` now counts them); a multiple of 32 costs 1.65 times (only 96 is left
  after the driver's step); past the step a program over 128 words costs 1.64 times more (the
  threshold an **ASSUMPTION**). The window it reckons is the driver's: temporaries and pa (at
  least the pa pair) in fours, then the step over 32 and 64 (`s2_window_of`).
- **Two old factors stay.** Below the step, a program past 128 words still counts three
  times, and a four-lane internal-register word two words. Both are in doubt (next list), but
  without the first the second chose longer programs that ran slower: see the A/B.
- **The second selections run where they did, and also past 48 and at 96** (`s2_slow_window`:
  the lean selections and the other remat program). Only the choice between them follows
  the new rule, so no program loses a smaller form the old steps found.
- `SGX_COMPILER_DEBUG2=oldwindowcost` gives the old steps and tries back (the same programs
  as the `unified` build on the corpus below).

The corpus on the PC (sgxc `-2 -L -D -F`: glmark2's shaders without templates, `tools/isa/corpus`,
`tools/usc/tests/*`, and sgx_regpress544's spill, window, stock and occ programs; 657 pixel
programs): 16 change. Eleven only move from a window of 32 or 64 to 36 or 68; five are chosen
differently (`tx_dep_cubeb` 48 to 44 words at 28, `r07` 116 to 89 words at 40, `w1n`/`w1l` 79 to 59
words at 28). Windows at exactly 32 or 64: 12 before, 0 after. Past 48: 7 before and after; none
crosses 48 upward. `cost_occ`'s sum over them: 18,668 to 17,883 (-4.2%).

The tablet A/B (runs-2026-12-26/occcost, both cores, the installed module and microkernel;
every check as the baseline's; t2 is the final rule):

| workload | window before / after | before | after |
|---|---|---|---|
| sgx_regpress544 p30 | 32 / 36 | 33.77 ms | 23.75 ms (-30%) |
| glmark2 bump (height), frame | 32 / 36 | 24.62 ms | 24.13 ms (-2%; t1 24.98 to 23.70, -5%) |
| glmark2 shading (cel), frame | 32 / 36 | 29.42 ms | 27.59 ms (-6%) |
| glmark2 ideas, frame | 36 / 40 (one program) | 34.88 ms (t3: 39.20) | 35.01 ms (t3: 39.66): noise, see below |
| sgx_regpress544 w, w1n, w1l, ad, t28 | unchanged | 34.57, 30.73, 30.80, 26.98, 20.68 ms | the same |
| sm_jelly 2048x1536 3D, glcube 3D, glmark2 jellyfish frame | unchanged | 29.43, 39.63, 30.63 ms | 29.43, 39.40, 30.74 ms (t3: 30.23 to 30.02) |

glmark2's ideas varies by more than the change between runs: in t3, `oldwindowcost` on this
branch (the baseline's programs, since no ideas window is 32) ran 40.88 ms against the
baseline's 39.20. dEQP-GLES2 lists d1 and d2 (93 cases: random fragment programs, temporary
arrays, local structs) end the same, case by case (93 Pass).

Vulkan (sgxv) compiles through the same `sgx_compile` and records through the same
sgx_frame544_rec.c, so it takes both changes. On the tablet: sgx_vk544's five cases pass before
and after (0 pixels wrong), and vkcube-frag on the panel (the `vk3` build, which has the display WSI,
with and without this change) keeps its pixel windows of 20 and 4 and the same program, at
17.60 and 17.64 ms a frame (medians of 3, unpaced), the same.

The real driver's windows are not sgxc's: its programs are made for the draw's values, so
sgx_regpress544's r07 and r10, and glmark2's jellyfish (32 in sgxc), keep their window there.

The first rule had no long-program factor below the step (t1). There sgx_regpress544's `w`
took 135 pair words over 104 words with 53 four-lane ones and ran 49.3 ms against 34.6, and
`w1n` took 146 words over 96 (67 four-lane, window 16) and ran 51.7 against 30.9 (C
2026-12-26). With `SGX_COMPILER_DEBUG2=nofourcost` as well (four-lane words one word), `w` was
the baseline's again, `ad` took 67 words with 62 four-lane ones over 71 pair words and ran
21.9 ms against 27.0, and `p30` 61 words (27 four-lane, window 28) over 67 and ran 20.1 against
23.8; but glmark2's ideas ran 38.2-38.5 ms a frame in all three runs against 35.1-35.2 (more
than its run-to-run spread in that job, though ideas spreads up to 4% between jobs). So a
four-lane word costs at most a word in these ALU programs, probably more somewhere in ideas,
and two in sm_jelly's dependent read (2026-12-19). Which programs pay it is **U**, so
`nofourcost` stays off.

## What's left

- **U:** what a four-lane internal-register word costs: under a word in sgx_regpress544's
  ALU chains (`ad`, `p30`, `w`), about two in sm_jelly's dependent read (2026-12-19), more
  than a word somewhere in glmark2's ideas. Then the long-program factor below the step can
  go (the sweeps saw none to 143 words at windows 8-16).
- **U:** the compiler's search targets (`S2_SCHED_WINDOW_REGS` 28, `S2_SCHED_TEX_WINDOW_REGS` 24)
  are the old guesses; the rule says a program may hold 48 at full speed. Not changed: it
  would move most programs, and wants its own A/B.

- **U:** what fills up at a window of 52 (resident tasks, or something else), and why
  multiples of 32 are slow.
- **U:** the cost of the instruction forms at full occupancy (F16, efo, fmad4, smp forms,
  integer), from GL probes the compiler can be made to emit, or many-task edm probes.
- **U:** load latency beyond one pair (the 128-pair and four-load probes wrote nothing).
- **U:** texture cache size (a sweep of the read spread, read with 0x0eb4).
- **U:** two-core scaling, which needs a run the one-core rule doesn't allow,
  or per-core counters on mixed loads.
- **U:** 0x0e80's bits and the block's other words (0x0e84, 0x0e8c, 0x0e94, 0x0e9c-0x0eb0,
  always 0 here).
