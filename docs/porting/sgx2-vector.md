<!--
SPDX-License-Identifier: MIT
Copyright © 2026 Andrew Haines
-->

# USSE2 vector code (survey, plan and results)

On the same GLSL, the reference compiler's SGX544 programs are 3-6x shorter than
ours. For the 8-step vec4 chain `w`, for example, it emits 21 words and we emitted
141. This page covers four things:

- what the USSE2 backend (`mesa/src/sgx/compiler/sgx2_compile.c`) already does
  with vectors;
- which vector forms are documented (`docs/porting/cores/usse2-isa.md`) and which
  the assembler takes (`mesa/src/sgx/isa/sgx2.xml`);
- the stages built on that, with their counts;
- the encoding questions that block the rest.

Only the ISA page, our compiler and public NIR behavior were used.

## Survey

### How NIR reaches the backend

The pipeline (`sgx_nir.c`) keeps float ALU ops as vectors for USSE2:

- `nir_lower_alu_to_scalar` runs only on vector compares (`vec_cmp_instr`), for
  `all()`/`any()`.
- `nir_lower_vec_to_regs` is skipped when `opts->usse2` is set, so vecN values
  arrive whole.
- `fuse_ffma` / `has_fmad` give `ffma`/`fmad` for `a * b + c`.
- `fdot2-4` stay dots.
- `fsat` is lowered to min/max.

The backend is pair-vectorised: one word computes a register pair, which is two
lanes.

| NIR | selection | per vec4 |
|---|---|---|
| fadd fsub fmul fmin fmax | class 0x01 (`s2_falu`) | 2 words |
| ffma fmad | class 0x00 fma (`s2_fma`) | 2 words |
| frcp frsq flog2 fexp2 | class 0x06 (`s2_scalar`), one lane each | 4 words |
| fdot3 fdot4 | class 0x08 movi into i0, then class 0x03 fdp3/fdp4 | 2 words |
| ffract ffloor | class 0x01 sub-op 2 (fract), floor = x - fract | 2-4 words |
| mov vec swizzle | `or d, s, #0` per lane | 1 word per lane |

The bloat was in `s2_pair_src`. Any operand a pair form could not read as it
stood was copied into a new pair with one `or` or `limm` per lane, on every use.
That covers:

- a swizzle across pairs;
- a constant;
- a uniform (now an immediate).

In `w`, each step paid 2 `limm` per constant and 2 `or` per swizzled pair. Values
that are only ever read in another order were copied each time.

### Vector forms the ISA page documents

| form | where | status |
|---|---|---|
| fma: per-lane write mask h7-8; per-source vector or X broadcast (h21 a, h12 b, h15 addend); lane-1 selects l18 (a), l21 (b) | "fma on hardware" | hardware |
| fma banks: srca r/pa (h2), srcb and addend r/pa (l28-31), dst r/o/pa (h0-1) | same | hardware (o: pairs 0-1) |
| class 0x01: slot a vector only, slot b vector or X broadcast (l18) with a negate (h5) | "Ops on hardware" | hardware |
| class 0x01 write mask | C01_H7_8, unnamed | **open**: we write whole pairs and copy lanes back |
| class 0x06: one lane (h3) to the masked lanes | "Ops on hardware" | hardware |
| fdp3/fdp4: A a pair run with a select per product (or zero), B i0-i3 with an order (l18-21) | "The dot products on hardware" | hardware |
| class 0x08 movi: four lane selects from two pairs into i0-i3 | 0x08 | hardware (i0) |
| class 0x08 vmov to an r/pa/o register | 0x08 | **never seen** |
| bitwise repeat (h12-15, rpt=n) | "Bitwise" | corpus only |
| no read-after-write hazard between words | "fma on hardware" | hardware |

### What the assembler takes

`sgx2.xml` has every form above. It also has `dot3/dot4/dot3s/dot4s` and `fpma`,
but their operands are not understood, so the compiler uses none of them:

- fma, with lane suffixes `.x` (X broadcast) and per-lane write masks;
- the class 0x01 ops;
- the class 0x06 scalars;
- `fdp3`/`fdp4`;
- `movi` (vmov), `pck`;
- the bitwise ops with `rpt=`.

## What was built

Each stage has a debug flag (`SGX_COMPILER_DEBUG`) that turns it off. With every
flag off, the compiler emits exactly the old programs.

1. **Broadcast scalars** (`nopairbcast`). When every lane of an operand reads
   one value (a scalar constant, a uniform, a `.xxxx` swizzle), it is one
   register read as an X broadcast in the slots that have that form (fma's three
   sources, class 0x01's slot b). Before, every lane got its own copy.
2. **Copy reuse** (`nopairreuse`). A copy made for an operand is remembered for
   the rest of the block: a constant, a uniform, an SSA value, or pa while no
   dependent read writes pa. A later operand that needs the same lanes reads it
   again. A copy is dropped 16 words after its last read, or 32 for a
   constant's broadcast register, so it does not hold a pair for long. The list
   is emptied at labels and branches.
3. **Reader-ordered layouts** (`nopairlayout`, `s2_plan_layouts`).
   - Each SSA vector that an add, multiply, min, max or fma writes is held in
     the register order its readers take it in.
   - A backward walk scores every order of the components by the pair reads
     that need no copy. Readers count twice, because a copy of the value serves
     no one else; the writer's own operands that keep their order count once.
   - The writer computes its pairs in that order, and every read of the value
     goes through it (`s2_src_comp`).
   - A chain like `t = t.yzwx * k + v.wxyz * k` then has no swizzle copies of `t`.
   - The color pack's lane selects take any order, so a final value is free.
4. **Vertex outputs from fma** (`nooutdirect`).
   - fma's destination bank o is confirmed on hardware.
   - A vertex value whose only reader is an output store, written by fma words
     whose pairs land on an even output register and the next, writes o directly
     with no move after.
   - An add, subtract or multiply that feeds only an output becomes an fma
     (`a * 1.0 + b`, `a * b + -0.0`; adding -0.0 keeps the product exact, sign
     included).
   - Class 0x01's o bank was never probed, so its words keep the move.

Mad fusion and dot products were already in place (NIR's ffma, fdp3/fdp4 with
movi). Repeat counts are not used: the float classes have no documented repeat,
and the bitwise one is corpus-only.

### Counts

These are words and temporaries from `sgx_pcrepro` built against this tree:

- the uniforms are given values, so the vertex programs are the draw's
  specializations;
- "before" is every new flag set, which is the old compiler's output;
- `fs` is the pixel program, `vs` the vertex program.

| shader | fs before | fs after | vs before | vs after |
|---|---|---|---|---|
| w (8-step vec4 chain) | 141/12 | 46/26 | 26/8 | 19/8 |
| p24 | 123/24 | 58/26 | | |
| p30 | 183/30 | 80/34 | | |
| p38 | 243/38 | 102/42 | | |
| p50 | 331/50 | 130/54 | | |
| t28 | 184/28 | 122/30 | | |
| t36 | 244/36 | 153/38 | | |
| w1 (one texture) | 211/12 | 116/18 | | |
| w4 (four textures) | 419/16 | 282/22 | | |
| glmark2 shading-phong | 53/18 | 50/18 | 95/16 | 76/10 |
| glmark2 shading-cel | 121/28 | 117/30 | 94/16 | 79/14 |
| glmark2 shading-blinn | 36/12 | 35/14 | 63/12 | 53/10 |
| glmark2 shading-gouraud | 7/4 | 7/4 | 77/12 | 69/12 |
| glmark2 bump-height | 116/12 | 109/14 | 141/20 | 65/14 |
| glmark2 bump-normals | 72/14 | 64/14 | 34/8 | 28/8 |
| glmark2 bump-poly | 37/12 | 35/14 | 63/12 | 53/10 |
| glmark2 desktop-blur | 269/12 | 232/18 | 10/4 | 10/4 |
| glmark2 effect2d | 11/6 | 11/6 | 15/6 | 10/4 |
| glmark2 pulsar | 7/4 | 7/4 | 36/8 | 30/8 |
| Weston RGBA (surface) | 18/8 | 15/10 | 36/12 | 25/8 |

What the gap that remains is made of:

- Most of the rest is one `limm` per constant or uniform value. fma and class
  0x01 have no documented immediate or constant bank.
- In `w`, the second multiply of each step remains (`v.P * k`).
- desktop-blur's dependent reads unpack bytes one at a time.

Temporaries rise by 2-8 in the longer shaders, because cached copies live longer.
The reuse windows are the knob for that.

### Checks

- `tools/usc/usse_sim.py` gained:
  - `fdp3`/`fdp4` with their selects, zero select, negate and abs;
  - the `movi` into i0-i3;
  - bitwise repeats stepping the destination and every register source;
  - a texture read modeled as a fixed hash of its coordinate and state
    registers, so that two programs reading the same texel compare equal.
  - `--compare` also checks the color pack's lanes.
  - Five self-tests cover these.
- Every shader above was compiled twice: once with all the new flags set (the
  old code) and once without.
- Both programs were run by `usse_sim.py --compare` on 30 sets of random
  attributes, with uniform values set. All 80 programs agree, and a deliberately
  broken program is caught.
- `sgx2_compile_test` has new cases:
  - `scalar_constant_is_one_broadcast_register`;
  - `swizzled_source_copy_is_reused`;
  - `swizzled_value_is_written_in_its_readers_order`.
  - Goldens that the new forms changed were updated, e.g. `vertex_mvp` now
    writes `fma o0`/`fma o2`.

### On the tablet (stage 1)

Run on 2026-12-17 with the kernel module of cmb6 (runs-2026-12-17/vec):

- dEQP, 42 cases (the vector shapes, swizzles, the matrix and random cases):
  42 pass, no timeouts or GPU resets.
- glmark2 under Weston, 800x600 windowed, before (the compiler before stage 1) and
  after:

| scene | before fps | after fps |
|---|---|---|
| shading gouraud | 23 | 23 |
| shading blinn-phong-inf | 27 | 27 |
| shading phong | 26 | 26 |
| shading cel | 26 | 26 |
| bump high-poly | 120 | 119 |
| bump normals | 82 | 77 |
| bump height | 48 | 64 |
| desktop blur | 6 | 4 |
| desktop shadow | 65 | 64 |
| effect2d | 155 | 170 |
| score | 56 | 59 |

- desktop blur is slower (169.8 to 278.4 ms a frame) though its program is
  shorter (269 to 232 words). The cause is the register window, not the words:
  see "Dependent reads and the window" below.
- `--validate` fails bump high-poly (black for 0xff9c9c9c) both before and
  after, so that is older than this work. It is probably not the compiler: its
  vertex program is shading blinn-phong-inf's word for word, and its pixel
  program differs only in constants, and that scene validates. The difference
  is the model, 48000 faces (24002 vertices), drawn in pieces of 65535 indices;
  no draw was dropped. A parameter buffer overflow with its partial renders
  (depth and stencil are not stored on this core) is the likeliest cause; a
  tablet check is planned. cel and effect2d validate as "Unknown", the rest pass.

## Stage 2: class 0x01's lane selects, class 0x03's multiply-add, and registers

### The forms, checked on the tablet

The ISA page now documents class 0x01's vector form (usse2-isa.md, "The vector
form of class 0x01"). Each field the compiler uses was checked with one-word
probes on the copy's pixel task (the o0 probe harness, `tools/tablet/probe-run.sh`):
`limm` r0-r3 = 1, 2, 3, 4 and r4, r5 = 10, 20, one class 0x01 word into r6/r7,
then `or o0` from the lane under test.

Every probe ran 4096 of 4096 pixels the same and faulted nothing.

| word (unnamed bits as set) | lane read | result | what it shows |
|---|---|---|---|
| `fadd r6, r4, r0` | r6, r7 | 11, 22 | the usual vector add |
| `fadd r6, r4, r0.x [l15_17=3 l19_21=1]` | r6, r7 | 14, 23 | lane 0 selects w, lane 1 z (l18 clear, l19 set) |
| `fadd r6, r4, r0.x [l15_17=2]` | r6, r7 | 13, 21 | lane 0 selects z; lane 1 stays x |
| `fmul r6, r4, r0 [l15_17=1 l19_21=1]` | r6, r7 | 20, 80 | lane 0 y, lane 1 w (l18 and l19) |
| `fadd r6, r4, r2.x [l15_17=3]` | r6, r7 | 30, 23 | an odd pair base: the run is r2-r5 |
| `fadd r6, r4, r0 [h14=0 h12=1]` | r6, r7 | 21, 22 | scalar addend: r5 for both lanes |
| `fadd r6, r4, r0 [h14=0]` | r7 | 12 | scalar addend: r4 for both lanes |
| `fadd r6, r4, r0 [h6=1]` | r6 | 11 | h6 is srcb's abs (9 without) |
| `fadd r6, r4, r0 [h4=1]` | r6 | 11 | h4 is the addend's abs (-9 without) |
| `fadd r6, r4, r0 [h7_8=1]` | r6, r7 | 11, 99 kept | mask: lane 0 only |
| `fadd r6, r4, r0 [h7_8=2]` | r6, r7 | 99 kept, 22 | mask: lane 1 only |
| `fadd o0, r4, r0.x [l15_17=3]` | o0 | 14 | destination bank o |
| `fadd r6, r4, r0 [l15_17=4]` | r6 | 10 | l17 set with l15-16 clear: srcb's lane 0 read 0 |

The last row does not fit the page's reading that there is no third select bit:
with l17 set the lane read zero rather than r0. Not used; listed below.

### Class 0x03's staged multiply-add (fmad4), checked on the tablet

The page documents it in "Class 0x03 with h20-21 = 3". Probes: r0-r3 = 1, 2, 3,
4; two movi fill i0 = 1, 2, 3, 4 and i1 = 3, 4, 1, 2; one `fmad4` into the pair
r4/r5; then `or o0`. All 4096/4096, no faults.

| word | lane read | result | what it shows |
|---|---|---|---|
| `fmad4 r4, r0.p4, i0.p4, i1.p4 [h11=1]` | r4, r5 | 4, 8 | identity codes; A bank r (bank 0) |
| the same word, r6 and r7 read | r6, r7 | 99, 99 kept | it writes one pair, not four registers |
| `fmad4 r4, r0.p3, ...` | r4 | 7 | A code 3: w for both lanes |
| `fmad4 r4, r0.p4, i0.p1, ...` | r4 | 5 | B code 1: y for both |
| `fmad4 r4, r0.p4, i0.p4, -i1.p4` | r4 | -2 | h4 negates C |
| `fmad4 r4, -r0.p4, ...` | r4 | 2 | h6 negates the product |
| `fmad4 o0, r0.p4, ...` | o0 | 4 | destination bank o |
| `fmad4 r4, r0.p17, ...` | r4 | 6 | code 17 into a pair: its first lane, z |
| `fmad4 r4, r0.p4, i1.p4, i0.p4` | r5 | 10 | B reads i1 (l28), C i0 (l12-13) |
| `fmad4 r4, r0.p11, i0.p11, i1.p11` | r4, r5 | 10, 18 | code 11: lanes z, w, on all three |
| `fmad4 r4, r0.p14, ...` | r5 | 10 | code 14: x, z |
| `fmad4 r4, r0.p4, i0.p20, ...` | r4 | 7 | code 20 (w, y): B's bit 4 is h2 |
| `fmad4 r4, r0.p4, i0.p4, i1.p21` | r4 | 3 | code 21 (w, z): C's bit 4 is h22 |
| `fmad4 r4.x, r0.p4, i0.p4, i1.p4` | r4, r5 | 4, 99 kept | h7-8 = 1: lane 0 alone |
| `fmad4 r4.y, r0.p4, i0.p4, i1.p4` | r4, r5 | 99 kept, 8 | h7-8 = 2: lane 1 alone |

### What the compiler does with them

`s2_falu_pair` (`nofalusel` turns all of this off):

- **srcb run selects.** When srcb's lanes all come from one value within four
  registers of a pair, the word names that pair and each lane's select picks
  the register (`s2_falu_run`). A swizzle such as `.zxwy` or `.yx`, or a `.y`
  broadcast, needs no copy. A run that reaches the value's next pair keeps the
  two pairs in a row (`contig`, as the dot's operand does; `nofaluspan` turns
  that off). The word does not name that pair, so the compiler records it as a
  read in `src[0]` for liveness and scheduling.
- **A scalar addend.** The addend slot reads one register of a pair for both
  lanes (h14 clear, h12 the lane), so a scalar constant or a `.y` component in
  the addend needs no broadcast copy.
- **abs** on either operand (h4, h6).
- **The write mask.** A partial write goes to the value's pair with h7-8 set
  to the lanes, not to a temporary copied back (`nofalumask`).
- For add, multiply, min and max, a vector goes in the addend slot and the
  swizzled or broadcast operand in srcb, which has the wider forms.

### What the compiler does with fmad4

`s2_fmad4`, tried first for `ffma` (`nofmad4` turns it off):

- It applies when a source reads a pair's lanes in an order fma has no form for
  (a swizzle, or a broadcast of lane 1). That is checked in the NIR before any
  source is read, as reading one can emit code.
- A pair written in part takes the mask, A's code then a broadcast of the lane
  it reads.
- One factor that is a run of four from a pair, with codes for each pair's two
  lanes, becomes A (either factor; the product's negate is h6). The other
  factor and the addend are staged by movi in i0 and i1, lane k of each holding
  what the destination's register k needs, so B and C read codes 4 and 11.
- It is chosen only when the words are fewer than fma's: the two movi, plus
  copies when a movi cannot read the lanes, plus one word a pair, against fma's
  words and the copies it would need. Copies still at hand count as free.
- A movi is left out when the internal register still holds the same lanes
  (`nofmad4reuse`): only movi into the other register and multiply-adds that
  write none of its pairs came between.
- The spiller's reach for an internal register now runs to the next write of
  that register, not of any internal register.

In the shader set below no ffma meets the rules and pays: every program is the
same word for word with `nofmad4` (80 of 80 agree in usse_sim.py). Each of their
ffmas reads lanes fma takes or would cost as many words. Two swizzled ffmas of
four lanes (`swizzled_ffma_is_a_staged_multiply_add`) go from 12 words to 11;
one of three lanes is `swizzled_ffma_of_three_lanes_masks_its_last_pair`.

What fmad4 does not cover yet, and why:

- **mix and a*b+c*d.** NIR gives these as fmul and ffma; the ffma reads whole
  pairs, so fma does it in one word a pair already. fmad4 would only pay if the
  product's result were left in an internal register (C), which needs the
  internal-register destination (h9-10 = 3, probable) and a liveness model for
  internal registers.
- **Values kept in internal registers**, as the reference compiler does for
  `w` (0 temporaries). That needs every class to read i0-i3 (question 1 below).

### Registers

The register sweep on the tablet (`sgx_regpress544`, r03-r14, 1024x768, 200
frames, runs-2026-12-17/vec r3/r4) changed what to aim for. Old code
is the compiler before the vector stage; new code is the vector stage.

| shader | old words/temps | window | ms | new words/temps | window | ms |
|---|---|---|---|---|---|---|
| r03 | 91/18 | 24 | 31.8 | 43/22 | 28 | 16.3 |
| r04 | 123/24 | 28 | 43.6 | 58/26 | 32 | 27.9 |
| r05 | 151/26 | 32 | 174.3 | 67/30 | 36 | 27.6 |
| r06 | 183/30 | 36 | 177.7 | 80/34 | 40 | 56.7 |
| r08 | 243/38 | 44 | 208.1 | 102/42 | 48 | 72.7 |
| r10 | 303/46 | 52 | 231.5 | 122/50 | 56 | 91.2 |
| r11 | 331/50 | 56 | 251.5 | 130/54 | 60 | 153.5 |
| r14 | 423/62 | 68 | 429.9 | 162/66 | 72 | 170.1 |

- The jump from 44 ms to 174 ms in the old code (r04 to r05) is not the window:
  the new r04 and r05 run at windows 32 and 36 in 28 ms. Both jumps (old r04 to
  r05, new r10 to r11) are where a program passes about 128 words. Past that, a
  word costs 1.6-3 times as much.
- Below 128 words, time follows the words: about 0.4 ms a word up to a window of
  36, and about 0.72 ms from 40 to 56.
- So fewer words matter more than fewer registers, except where a program can
  move from a window above 36 to one at or below it.

What the compiler does with that (`s2_cost`, `sgx2_compile_lowered`):

- A pixel program whose window (temporaries and pa, rounded up to four) is past
  36 is selected again holding fewer registers: copy reuse over a quarter of the
  distance, or none, with and without srcb runs across pairs.
- The cheapest by the estimate is kept: the words, nine fifths past a window of 36,
  tripled past 128 words (`nolean` keeps the first selection).
- In the shaders below it changes one program (shading-cel, 117/30 to 119/28).
  Forcing the window to 28 instead (tried first) cost r04 31 words for two
  registers, and the sweep says that is slower.

### Dependent reads and the window

glmark2's desktop blur reads its texture five times, each read a dependent
`smp` followed at once by `wdf`. Its program, compiled three ways:

| build | words/temps | window | ms a frame |
|---|---|---|---|
| before stage 1 | 269/12 | 24 | 169.8 (r5) |
| stage 1 | 232/18 | 28 | 278.4 (r6) |
| stage 2 | 201/18 | 28 | 243.6 (s6) |
| now | 234/14 | 24 | not run yet |

- The smp/wdf pairs sit in the same places in all three; what changed is the
  window. Copy reuse (`nopairreuse` off) holds the unpack constants (255,
  2^23, the U8 scale) across the five reads: 31 fewer words, four more
  temporaries, 24 to 28.
- A task waiting on its read is covered by other tasks, and fewer fit in a
  bigger window. At 24 the blur ran about 0.63 ms a word; at 28, 1.12. The
  ALU-bound sweep showed no difference between 28, 32 and 36.
- So a program with dependent reads now counts its words nine fifths past a
  window of 24, and the second selection runs for it past 24 (`s2_cost`,
  `s2_fast_window_of`). The blur goes back to a window of 24 at 234 words,
  estimated near 147 ms. No other glmark2 or Weston program changes; all 80
  agree in usse_sim.py with `nolean`.
- This rests on one shader. The tablet check is a sweep of dependent reads
  (one to eight) over windows of 20 to 36.

**2026-12-26: superseded.** The window sweeps with today's pctl table
(docs/porting/cores/sgx544-timing.md, "The window") found no step at 36 and none at 24 with
dependent reads: full speed to a window of 48, then about 1.9 times a word and 10 words a
sample, and 1.65 times at 32, 64 and 96. `s2_cost` now follows that rule, and the driver
declares 36 and 68 in place of 32 and 64 (sgx544-timing.md, "What the compiler and the
driver do with it"). The second selections still run past 36 and past 24 with reads, as
above, so the blur keeps its window of 24; only the choice uses the new costs. The old steps
are `SGX_COMPILER_DEBUG2=oldwindowcost`.

### Program size

Past about 128 words a word costs 1.6 to 3 times as much again, at any window
(old r04/r05, new r10/r11). The shape fits an instruction cache or fetch window
of 128 64-bit words (1 KB) that a longer straight-line program misses each task;
that is probable, not measured. What the compiler does with it:

- The estimate triples past 128 words, so a selection that holds fewer
  registers at the price of words is not taken there unless the window gain is
  bigger (`s2_cost`).
- Every selection already aims at the fewest words; there is no alternative
  that is shorter at the price of registers to try near 128.
- Splitting a long program would not help a cache that every task runs
  through in full: the words fetched are the same. A phase split (a second
  program the PDS starts) would, if each half stays resident across tasks;
  whether the PDS can chain two pixel programs, and how the scheduler orders
  tasks across them, is not known. The tablet check: one program of 120, 136,
  160 and 250 words, the same ALU work split in two by a branch to a second
  block, to tell a fetch window (time follows distance) from a cache
  (time follows size).
- `usse_sim.py --cost CODE DISASM WINDOW` gives the same estimate.

### Against the reference compiler

Temporaries against the reference compiler (its counts from
`regsweep/stock-compile.md`):

| shader | reference words/temps | ours words/temps |
|---|---|---|
| r03 | 23/8 | 43/22 |
| r04 | 31/12 | 58/26 |
| r05 | 39/16 | 67/30 |
| r06 | 48/24 | 80/34 |
| r08 | 68/32 | 102/42 |
| r14 | 106/64 | 162/66 |
| t28 | 29/20 | 114/30 |
| t36 | 41/28 | 145/38 |
| w | 21/0 | 46/26 |
| w1n | 28/4 | 108/18 |
| w4n | 43/8 | 250/22 |

The gap is the reference compiler's internal registers: its `w` keeps every
value in pairs 60-62, staged by class 0x08 moves and computed by class 0x03's
multiply-add. fmad4 is now decoded and used for swizzled ffmas, but our values
still live in r pairs: keeping them in internal registers needs every class to
read them and liveness for i0-i3 (questions 1 and 9 below).

### Counts

Words/temporaries from `sgx_pcrepro` (uniforms set). "Stage 1" is this stage off
(`nofalusel,nolean`), "stage 2" on. The regsweep r and p shaders do not change.
fmad4 changes none of them (the same words with `nofmad4`).

| shader | fs stage 1 | fs stage 2 | vs stage 1 | vs stage 2 |
|---|---|---|---|---|
| t28 | 122/30 | 114/30 | 19/8 | 19/8 |
| t36 | 153/38 | 145/38 | 19/8 | 19/8 |
| w | 46/26 | 46/26 | 19/8 | 19/8 |
| w1n | 116/18 | 108/18 | 19/8 | 19/8 |
| w4n | 282/22 | 250/22 | 19/8 | 19/8 |
| glmark2 effect2d | 11/6 | 11/6 | 10/4 | 10/4 |
| glmark2 pulsar | 7/4 | 7/4 | 30/8 | 29/8 |
| Weston RGBA (surface) | 15/10 | 15/10 | 25/8 | 25/8 |
| glmark2 bump-height | 109/14 | 103/14 | 65/14 | 59/14 |
| glmark2 bump-normals | 64/14 | 64/14 | 28/8 | 27/8 |
| glmark2 bump-poly | 35/14 | 35/14 | 53/10 | 51/10 |
| glmark2 desktop-blur | 232/18 | 201/18 (234/14 with the dependent-read window) | 10/4 | 10/4 |
| glmark2 desktop-plain | 2/0 | 2/0 | 10/4 | 10/4 |
| glmark2 shading-blinn | 35/14 | 35/14 | 53/10 | 51/10 |
| glmark2 shading-cel | 117/30 | 119/28 | 79/14 | 76/14 |
| glmark2 shading-gouraud | 7/4 | 7/4 | 69/12 | 67/12 |
| glmark2 shading-phong | 50/18 | 50/18 | 76/10 | 73/10 |

### Checks

- `usse_sim.py` models class 0x01's selects (l15-16, l18, l19), the scalar
  addend (h14, h12), abs (h4, h6) and the write mask (h7-8). It reads both
  lanes before writing either, and fails a program where one lane reads the
  register the other writes (not measured). Six new self-tests use the probes'
  values.
- Every shader in the counts was compiled with all of this off
  (`nofalusel,nolean`) and on, and the two programs run on 30 random input sets:
  all 80 agree.
- `sgx2_compile_test`:
  - `swizzled_source_copy_is_reused` is now a pair (four lanes go through
    fmad4); `swizzled_ffma_is_a_staged_multiply_add` and
    `swizzled_ffma_of_three_lanes_masks_its_last_pair` are new;
  - `swizzled_source_is_read_through_lane_selects` is new;
  - goldens with the new forms were updated.
- `usse_sim.py` models fmad4 (the codes the page lists, the negates, abs, the
  mask); eight self-tests use the probes' values. Every shader compiled with
  `nofmad4` and without runs the same in it (80 of 80).
- The assembler and disassembler take fmad4 (`.p<code>`); fourteen probe words
  are in `usse2.txt` with their results, and the fuzz round trip passes.

## Stage 3: sa from bank 3, and chains in the internal registers

The spec side answered questions 1, 5, 6, 7 and most of 9 below (usse2-isa.md
"Internal registers i0-i3", from the reference compiler's words). Two debug
knobs use the answers. Both ran on the tablet on 2026-12-18 ("On the tablet" below):
iregs is now on by default (`noiregs` turns it off), and pairsa stays off because
its programs failed.

### pairsa

`SGX_COMPILER_DEBUG=pairsa` (or `pair_sa` in the options):

- fma's srcb and addend, class 0x01's srcb and addend, and class 0x03's A read
  sa straight from bank 3 (`b3_<n>`) instead of copying a uniform to r first;
- fma's srca has no bank 3, so a factor it can't take moves to srcb;
- a literal a pair operand needs is an sa slot the driver fills (constant
  record format 0x11, `k` 0xffff, the value in the record), from an even
  register, so a broadcast reads lane x of it.

The vertex programs lose their matrix copies (shading-blinn's 51 words to 21).
The pixel programs lose their limms (w 46 to 37).

### iregs

On by default; `SGX_COMPILER_DEBUG=noiregs` turns it off (`iregs` in the options,
or `=iregs`, turns it back on). Each word below is one four-lane word
into i0-i2:

- a vec4 fmul or fadd is class 0x01 with h9-11 = 7. srcb is any four lanes of a
  run or of an internal register. The addend is one register, or an internal
  register by its h12-15 code (0-3, 4, 9, 10);
- a multiply-add is class 0x03 with h9-10 = 3. B and C are internal registers
  with five-bit codes, A is a run, an internal register or one register;
- a multiply-add can also be a class 0x01 multiply and then an add, when that
  takes fewer words.

A source a word can't read is staged into a scratch internal register first:

- by movi, from r or pa;
- otherwise by 1.0 times the value in class 0x01, whose srcb takes any lanes
  and applies the modifiers.

`s2_plan_iregs` keeps a vec4 result internal while all of these hold:

- every use is such an op in the same block;
- nothing comes between the result and its last use that might overwrite i0-i3:
  - a texture sample;
  - a branch;
  - an intrinsic other than an input or register read;
  - an ffma or dot that the pair paths stage through i0/i1;
- at every op, the live internal values, the op's scratch and its result fit
  in i0-i2.

When a register runs short, the plan drops a value and starts over. The op
whose result goes on to anything else writes its pairs straight from the
internal values. With two internal sources, it works in four lanes and then
copies the result out as 1.0 times it.

The program is compiled without iregs as well, and s2_cost keeps the better
of the two. `iregscross` keeps values across samples, which is what the
clobber probe needs.

Encoding notes:

- In a pair-numbered field, i<n> is r(120 + 2n). movi still names i<n> as
  r(124 + n).
- Class 0x03's B register bit 1 is l29.

### Counts against the reference compiler

Pixel programs from `sgx_pcrepro`, each given as words/window/estimate. The
window is temporaries plus pa, rounded to fours; the estimate is s2_cost's.
The reference compiler's column is words/temporaries, and its time is ms per
frame on the tablet (`stock-mini/session2`).

| shader | reference | ref ms | default | pairsa | pairsa,iregs |
|---|---|---|---|---|---|
| r03 | 23/8 | | 43/28/43 | 35/20/35 | 29/16/29 |
| r05 | 39/16 | 14.1 | 67/36/67 | 55/28/55 | 50/24/50 |
| r08 | 68/32 | | 102/48/204 | 87/40/174 | 82/36/82 |
| r10 | 77/40 | 27.0 | 122/56/244 | 107/48/214 | 103/44/206 |
| r14 | 106/64 | 36.9 | 162/72/972 | 147/64/882 | 145/60/870 |
| t28 | 29/20 | 11.1 | 114/36/205 | 100/36/180 | 89/32/160 |
| t36 | 41/28 | | 145/44/1566 | 128/44/461 | 110/40/396 |
| w | 21/0 | 8.1 | 46/32/46 | 37/16/37 | 24/8/24 |
| w1n | 28/4 | 23.0 | 108/24/108 | 91/20/91 | 70/20/70 |
| w4n | 43/8 | 94.1 | 250/36/1350 | 227/28/1226 | 206/28/1112 |

The reference times and the cost model disagree:

- The reference programs run at 0.35 to 0.39 ms a word whatever their
  temporaries:
  - r05 at 16 temporaries;
  - r10 at 40;
  - r14 at 64.
- Our register sweep slowed to 0.72 ms a word past a window of 36.
- So the slowdown past 36 belongs to our programs or our window setup, not to
  the hardware. The tablet plan's A/B checks this. If it holds, the model's
  window term goes.

With dependent reads, the reference runs 0.82 ms a word (w1n) and 2.19 ms a
word (w4n).

What is still between us and the reference compiler:

- **w (24 against 21).** The reference reads `t.yzwx` and `t.wxyz` by
  renaming lanes (the pack's swizzle makes up for them). Its codes have no
  rotate, so ours costs a 1.0-times fix or a split, about one word a step.
- **r03-r14.** These hold more live vec4 values than i0-i2. The reference
  keeps the rest in r and moves runs between r and the internal registers with
  class 0x08. Ours drops those values to pairs, so every op that reads one
  becomes two pair words.
- **The texture shaders.** Their texel unpacking is not touched here, and it
  is most of their words.

### Checks

`usse_sim.py`:

- bank 3 reads sa;
- `--compare` takes each program's constant map (`.consts` beside the code)
  and places every uniform component and literal where that program reads it;
- the four-lane forms: r120 + 2n in a pair field is i<n>, class 0x01's four
  selects and h12-15, and class 0x03's four-lane codes;
- two new self-tests, 29 in all.

Every program of the regsweep, glmark2 and Weston sets was run against the
plain build: 80 of 80 agree for each of pairsa, iregs, and pairsa,iregs.

`sgx2_compile_test` has two new tests: `pair_sa_reads_literals_from_bank_3`
and `iregs_chain_is_four_lane_words`.

### On the tablet (2026-12-18)

The runs are in `runs-2026-12-17/vec` (`i0.out`, `i1*.out`, `i2-*.out`,
`i3.out`, `w1-*.out`, `w2-*`, `w3-*`) and the probes in
`runs-2026-12-17/iprobe`. Module cmb6. No run hung, timed out or reset.

**The o0 probes.** 40 probes ran on the --copy harness, which takes about ten
words a probe. All 33 internal-register probes gave the value the model expects:

- fmad4 reads i0 as A through pair 60 (codes 0-3, and code 11 into a pair);
- fmad4 with h9-10 = 3 writes all four lanes of i0;
- an fmad4 whose destination is its own A reads every lane before it writes;
- class 0x01 with h9-11 = 7 writes four lanes;
- srcb's lane 2 and 3 selects (l21/h2, h18/h21) read wzyx;
- the addend from an internal register by code 4, 9 (xywz), 10 (zxyw) and a
  broadcast;
- B = i2 through l29;
- a class 0x01 pair word reading i0's z and w;
- i0 keeps its value over a branch around a movi, and over a branch to the
  next word.

**The sa probes say nothing.** `limm sa40` from the pixel task does not hold:
half the pixels read 3.0 and the rest garbage. Every bank-3 form read the same
value as a single-numbered `sa40`, but that only shows the forms read the same
thing, not that the thing is sa.

**dEQP.** Of the 42 float cases:

- 9 pass with `pairsa,iregs`;
- with pairsa alone, five of the failures still fail, vertex and pixel;
- with iregs alone, all 42 pass.

A minus case's pixel program differs from the passing one only in
`fma r0, -pa0, b3_10.x, b3_10.x` for `limm` + `fma`. A vertex program differs
only in `fma o4, r0, b3_10.x, b3_12.x`. So bank 3 of a pair slot, numbered as
our encoder numbers it, is not the sa the driver fills: the numbering or the
bank's meaning is wrong. usse2-isa.md's F16 path reads a varying through
"pair 1 bank 3" in a pixel program, which suggests pa. The next probe should
read an sa the PDS loads.

**The clobber check.** regtime t28 with `iregscross` keeps a value in i1 across
the dependent sample. It ran but read wrong (`correct=no`), and the same
program without crossing is correct. A sample overwrites the internal
registers, as the planner assumes.

**regpress (stock group, wall ms/frame, the 1x1-read sync):**

| | r05 | r06 | r07 | r08 |
|---|---|---|---|---|
| default | 27.5 (w 36) | 56.6 (w 40) | 69.7 (w 44) | 72.7 (w 48) |
| iregs | 27.5 (w 36) | 40.6 (w 32) | 44.4 (w 36) | 72.7 (w 48) |
| reference compiler | 14.1 | 17.4 | 21.1 | 24.0 |

The other points (r03-r04, r09-r14) do not change. iregs adds words (r06 80 to
99, r07 89 to 116), but the program fits a window of 36 or less.

**The window slope.** regtime p24, the same 26-temp program with the window
padded by SGX_FS_WINDOW_EXTRA, runs at 27.9, 24.6, 43.0 and 42.2 ms at windows
32, 36, 40 and 44. The window field itself costs about 55 % once it passes 36.
t28 shows no such step (90.1, 91.5, 80.6 and 89.4 ms at 36-48). Its time, eight
times the reference compiler's 11.1 ms, is the dependent read's.

**glmark2 under Weston** (the vec4 libraries' default programs, before iregs
was the default): desktop blur 7 FPS (156 ms), against 5 in r6 and 4 in s6;
shadow 65 FPS. bump high-poly still validates black. SGX_DEBUG=draw shows why:
its one draw has 144000 vertices, and `sgx_draw544.c` drops any draw over
SGXWS_MAX_INDICES (0xffff) instead of splitting it. That is a driver limit, not
the compiler.

### Deschedules over an internal value's life (2026-12-19)

The runs are in `runs-2026-12-19/int1` (`res-m1`, `res-p1`, `res-f1`). Module cmb8.

Eleven dynamic-indexing cases (`lists/idx11.txt`: `tmp_array`, `mat3` and `mat4` arrays
indexed in the pixel program) failed with the internal registers and passed without them
(`noiregs`). With `nov3iregs` only the three vec3 cases passed. Their programs hold values in
i0-i2 over long runs of other words: about a hundred `limm`, `testmask`, `fmax` and `fsub` pair
words between an fmad4 into i2 and its reader. The jellyfish chains are a few words in a row.

| run (SGX_COMPILER_DEBUG2) | idx11 |
|---|---|
| default (m1) | 0 / 11 |
| `noiregsched`: every internal-register word a scheduling barrier again | 0 / 11 |
| `nov3iregs` | 3 / 11 |
| `iregs2`: chains in i0 and i1 only (a probe) | 6 / 11 |
| `iregnogap,noiregsched`: no other word inside a life, in NIR order (a probe) | 11 / 11 |
| `iregnosched`: every word over a life marked nosched (a probe) | 11 / 11 |
| `noiregs` | 11 / 11 |

So the internal registers are lost when the task is descheduled, and that can happen after
any word without a nosched bit, not only at a wait or a sample. The reference compiler's
"read later" h11 on four-lane writes and some dots is this bit.

`s2_ireg_nosched` (after the scheduler and the copy passes) now marks every word from one that
writes an internal register up to the last word reading the value. Class 0x01 gets h11 (h9-11's
top bit), class 0x03 gets h11, and classes with a field (`#test`, `#bitwise`, `#int`, `limm`,
`st`, `nop`, `wdf`) get nosched. A word with no such bit (`fma`, the scalar ops, `pck`, `sel`,
`smp`) is moved out of the life when nothing between needs it in place. If it can't be moved,
the internal-register form fails and `sgx2_compile_lowered` keeps the form without. A movi run
staging a dot or an fmad4 stays: that is the reference compiler's own form. `noiregnosched`
restores the old words. `usse_sim.py` warns about such a word (`ireg_deschedule_hazards`;
`--strict` fails).

On the tablet with the fix as the default (f1, `res-f1`): idx11 11 / 11; sm_jelly 3D 8.81 ms at
800x600 and 42.78 ms at 2048x1536 (9.38 and 43.34 before), the same pixels; glmark2 jellyfish
21 FPS and desktop blur 28 FPS (jg2: 19-21 and 24-28); a sample of 12 stencil, 12 clipping,
12 points-and-lines and 12 indexing passes 48 / 48. No time-out, reset or fault.

### The word before an internal write at a line end (2026-12-20)

dEQP-GLES2 `shaders.functions.misc.multi_arg_int_fragment` still failed with the rule above, and
passed with `noiregs`, `nosecsa` or `nopairlayout`. The simulator gives the right value for the
tablet's exact words, so the fault is one of scheduling. The words at fault:

    fsub r2, r6, r2                          no nosched
    fmul r120, b3_0, pa0 [h9_11=7 h14=0]     the first internal write, h11 set

The program with the first internal write moved by nops, or the word before it changed
(`runs-2026-12-19/iregfix2`, the internal form forced):

| the write's word | word before | result |
|---|---|---|
| 15 | `fsub`, no nosched | wrong |
| 15 | `fsub` with h11 | right |
| 16, 17, 19 | `fsub`, no nosched | right |
| 16 | a nop, a move or an `fma` put between | right |
| 23 | `fsub`, no nosched | wrong |
| 30 | `fsub`, no nosched | right |
| 31 | `fsub`, no nosched | wrong |
| 31 | an `fma` (no such bit) | wrong |
| 31 | `fsub` with h11 | right |

So the value is lost when the write is the last of an eight-word line (64 bytes, counted from the
program's start) and the word before it has no nosched, though the write has it. One reading is
that the bit takes effect a word late, so that the word before is what holds the task over the
line's end (**guess**). The other switches passed because they changed the write's place.

`s2_ireg_nosched` now sets the bit on the word before every internal write of a chain program,
wherever it lands; a word with no such bit gets a `nop [nosched]` after it. A movi staging an
operand has no bit and is not parted from its reader: where a four-lane write after a movi run
would end a line, nops put the run at the start of the next line (`s2_movi_gaps`; by the
rule, not seen on the tablet). `usse_sim.py` reports such a write (`ireg_line_end_hazards`,
`--hazards`), and `tools/usc/tests/iregs/compare.sh` fails on one. On the compiler before this
change it flags the multi_arg_int program and 7 of the random chains.

**A movi the same (2026-12-20).** A movi that stages a dot or an `fmad4` loses its value in the same
place, in vertex programs (usse2-isa.md "The dot products on hardware") and in pixel programs
without chains. A full-target pixel program whose dots follow an `fma`, an `frcp`, an `fadd` and a dot,
`noiregs`, every movi at one word of its line, frames 2 to 8 against frame 1 (256x256):

| the movi's word | word before | pixels that differ |
|---|---|---|
| 0, 3, 6 | as compiled | 0 |
| 7 | as compiled | 2039 |
| 7 | a plain nop | 1948 |
| 7 | held (the bit, or a nop with it) | 0 |

Without moving anything, eight vertex programs (the same dots after 0 to 7 more adds,
`runs-2026-12-19/movifix`) came out of the compiler of the time with 5 that had such a movi: those
5 drew 873 to 4483 pixels of frames 2 to 8 unlike frame 1, the other 3 none, and with the change
below all eight none.

Twenty dEQP pixel cases passed at every place as compiled, so passing cases do not show a program is
safe. `s2_movi_gaps` is now the one pass for line ends, in both stages and with or without chains. It
runs last, when every word has its place, and replaces `s2_ireg_movi_lines`: the word before an
internal write that ends a line gets the bit, or a `nop [nosched]` after it, and a write inside a movi
run takes the run to the next line. `usse_sim.py --hazards A.code DISASM [vertex]` flags movis too, and
every program of sgx2_compiler_test is checked. Over 694 corpus programs 7 movis in 5 were
exposed before (glmark2's jellyfish, wireframe and bump-height vertex shaders, a lamp and a cel
pixel shader) and none after, for one more word in all.

### A dependent texel as the color with constant channels (2026-12-19)

`gl_FragColor = vec4(texture2D(s, coord).rgb, 0.6)` after a dependent read (sm_jelly's
`fs_dep`) read the texel as F32 into four temporaries and packed it again. When each texel
channel the color reads goes to its own lane and every other lane is a constant, the read now
returns packed U8 into the coordinate's pa and the color is that register with the constant
bytes masked in (`s2_dep_color_k`):

    smp.2d pa4, pa4, sa0
    wdf
    and pa0, sa12, pa4      ; the texel's red, green and blue bytes
    or pa0, sa14, pa0       ; the alpha byte, 0.6 as 153

`S2_DEP_U8_CONST_CHANNELS_MAX` bounds the constant lanes. `SGX_COMPILER_DEBUG2=nou8const`
gives back the F32 form.

On the tablet (`runs-2026-12-19/dr`, module dr1, sm_jelly at 2048x1536, 2 runs each):

| fs_dep form | window | 3D ms | CHECK |
|---|---|---|---|
| F32 (`nou8const`, as `int1`) | 12 (6 temporaries, 6 pa) | 25.42, 25.39 | as before |
| U8 with the constant alpha (default) | 8 (2 temporaries, 6 pa) | 22.86, 22.85 | the same as F32 |
| `fs_dep_whole` (the whole texel, U8) | 8 | 21.71, 21.72 | its own |
| `fs_const` | 4 (none) | 14.23, 14.24 | its own |

The jellyfish is unchanged (42.81 and 42.76 ms, the same pixels): its texel needs float
arithmetic. The whole-texel read still costs 7.5 ms over `fs_const`, not the 3-6 ms the
spec-side estimate gave. Stock's form also has no temporaries and a window of 4 (the coordinate
written over the iterated value); ours keeps 2 temporaries for the coordinate's difference.

## Encoding questions

Questions 1, 5, 6, 7 and 9 have spec-side answers now (stage 3 above). The
tablet ran the internal-register forms (stage 3, "On the tablet"); bank 3 as sa failed
there and is open again. Each would unlock a further cut. They are written for the spec side. Answered
since the first list: class 0x01's h7-8 is a write mask and its destination
takes bank o (the probes above; both used); the float classes have no repeat
(the page).

1. **i registers as fma/class 0x01 operands.**
   - How does a pair-numbered source or destination field (6 bits, l0-5 /
     l6-11 / l12-17 / l22-27) of fma or class 0x01 name i0-i3?
   - Which lanes of the four-lane internal register does a pair read return?
   - The reference compiler keeps `w` in internal registers (0 temporaries;
     pairs 60-62 appear), so this is likely its whole trick.
2. **vmov to r/pa/o.**
   - Does class 0x08 with h22 set (F32 vmov) and destination bank r and mask
     xyzw write four consecutive registers r(d)..r(d+3), with the four lane
     selects as in movi?
   - The same question for pck with h9-11 = 6, and what class 0x08's h17-24
     formats are.
   - A yes makes any swizzle one word.
3. **fma's lane-1 broadcast.** With h21/h12/h15 clear (vector) and l18/l21 set,
   the page has lane 0 reading lane 1. Is there a form where both lanes read
   lane 1 (a .y broadcast)? With one, two scalar constants would share a pair.
4. **The bitwise `or` repeat on hardware.**
   - Is h12-15 (rpt=n) on hardware, stepping both the destination and the
     register source?
   - It would halve the remaining two-lane copies.
5. **Immediate or constant-bank operands for fma/class 0x01.** Most remaining
   words are `limm`.
   - Can fma or class 0x01 read sa (bank 3) as the dots do?
   - Does either have a short immediate form?
6. **Class 0x01's l17.** The page says there is no third select bit, but with
   l17 set and l15-16 clear, srcb's lane 0 read 0 rather than r0 (probe z1a).
   Is l17 a "read zero" select like the dot's code 4, or something else?
7. **fmad4 into an internal register.** The page gives h9-10 = 3 for an
   internal destination (probable). Which destination numbers name i0-i3, and
   can a following fmad4 read the result as B or C? With that, a*b+c*d and mix
   stay in internal registers between their two words.
8. **fmad4's other fields** (all probable or open on the page; the probes used
   only the values below):
   - B and C's selector value 3 and B's l29 (i2, i3?);
   - A's bank 1 (with h17) and bank pa (the dot's A reads pa; not probed for
     fmad4) and A's sixth code bit l11;
   - the codes not in the table (6-10, 12, 13, 15-19 into a pair, 22, 23, 25-28,
     30, 31);
   - h11 (set in every probe; the page: read later) and h17.
9. **Liveness of internal registers across words.** Does any class other than
   class 0x08's movi, class 0x01's vector word and class 0x07 change i0-i3 (a
   texture read, a branch, the end of a task's phase)? The compiler reuses a
   movi only when nothing but movi and fmad4 came between; a clear answer would
   let it keep values there.

## Discard and the pixel kill (ideas-logo-shadow)

**Status: works on the tablet (2026-12-18, "Discard on the SGX544" below): the stock
two-phase program with the atst8 kill under pass type 4, and the render's own pixel-event
form (data words 4 and 6, the third path's src2 row), without which the punch-through render
timed out. Still off by default (SGX_DISCARD=1 turns it on): glmark2's ideas scene faults
with it on.** The failing object is glmark2's
`ideas-logo-shadow.frag`:

    uniform sampler2D tex;
    void main() {
        vec2 curPos = gl_FragCoord.xy / 32.0;
        vec4 color = texture2D(tex, curPos);
        if (color.w < 0.5) discard;
        gl_FragColor = color;
    }

The NIR the tablet log shows (`runs-2026-12-18/pfdbg/res/gw/client.log`)
is a straight-line fragment program: gl_FragCoord through the y-flip uniform, a
computed coordinate (a dependent read), `%c = slt tex.w, 0.5`,
`@terminate_if (%c)`, and the texel as the color. `sgx2_compile.c`'s
`s2_emit_intrinsic` refused every `terminate`/`terminate_if`/`demote`/`demote_if`
with `USSE2: discard (whether the p1 test kills the pixel is not known)`.

What was already there:

- The SGX545 (USSE1) backend in `sgx_compile.c` supports a single discard
  (`find_discard`, `discard`, `split_phases`): a test writing the keep predicate
  p1 (the inverted comparison), a feedback nop, and optionally two phases.
- The USSE2 backend supported none: the four discard intrinsics failed. A
  discard NIR folded away (an RGB texture's alpha 1 tested < 0.666) never
  reaches the backend and compiles as opaque.

What the docs say (`docs/porting/cores/usse2-isa.md`, "discard"; `docs/ISA.md`,
"Phases, visibility feedback and discard"):

- The stock SGX544 compiler emits `test.fsub.<keep> p1` (the inverted
  condition), then a `nop` placeholder (`00000000 f8000140`) at the feedback
  point, then the color; no instruction in its compiled program kills a pixel.
  The keep condition is the inverse of the shader's: `a.x > b.y` keeps on le,
  `a.x < b.y` on ge, `a.x == b.y` on ne (the condition fields are in
  usse2-isa.md's discard table).
- On the SGX545 the draw-time builder replaces the nop with `atst8` predicated
  on p1 (h9-10 = 2) and splits the program into two phases (`phas.i`, `pcoeff`,
  the depth plane iterated into pa<n>..). A false predicate kills the pixel
  (hardware on the SGX545; the vendor assembler never sets h10, the driver's
  word does). The SGX544 page calls the same division of labor probable; the
  A31 driver's finalizer was not observable from the harness. The capture
  queue's discard item (`runs-2026-12-17/capture-queue.md`) asks for
  the final uploaded words, the pixel control word and the TA/ISP state.

What was implemented first (the probe, now replaced by the two-phase form below): one
discard in a straight-line fragment program compiled to the stock compiler's test, the
keep condition tested into p1 (a comparison used only by the discard is inverted and tested
directly, no 1.0/0.0 testmask value; any other 1.0/0.0 or 0/~0 condition is tested `eq p1,
cond, 0`; an unconditional discard tests 1.0 != 1.0, false), then a feedback `nop`
(`SGX_BLOCK_FEEDBACK`) before the color. More than one discard, a discard not in a
straight-line program, or a vertex-stage discard fail with a clear error. The emitted test
uses the backend's one-lane form (`h12_15 = 8`, `chan = 0`), not the stock compiler's
`h12_15 = 12`/`chan = 1`. The compiled ideas shader's test is `test.fsub.ge p1, r4, r0
[skipinv h12_15=8]` (keep = alpha >= 0.5).

### Tablet probe to settle the kill

Inputs: a 64x64 render target cleared to (0, 0, 0, 0); one full-screen quad
(two triangles) with a vertex shader passing `v.x = 0` at the left edge to 1 at
the right edge (or the fragment program tests `gl_FragCoord.x` against 32.0).
Color written: red (1, 0, 0, 1). Run each program and read back the target.
The left half has p1 false for `test.fsub.ge p1, v.x, 0.5`; the right half p1
true. P1 is the compiler's current `killp1` output; P2-P5 are hand-built probe
programs (or a driver finalizer's patch) that test the kill words themselves.

| program | words around the color | expected pixels |
|---|---|---|
| P0 baseline | no test, red to o0 | all red |
| P1 test p1 + nop | `test.fsub.ge p1, ...`; `nop`; red to o0 | H1 (the p1 test kills): left clear, right red; H2 (no kill): all red; H4 (p1 true kills): left red, right clear |
| P2 atst8, no predicate | `test` p1; `atst8 pa0, p0.nw, pa0, sa3, sa4` with h9-10 = 0 (PRED2 none); red to o0 | all red (control: the word alone does not kill) |
| P3 atst8 on p1, no end | `test` p1; `atst8 pa0, p0.nw, pa0, sa3, sa4` with h9-10 = 2 (p1), h18 clear; red to o0 | H3 (a false p1 kills): left clear, right red; if left red and right clear, the polarity is inverted; if all red, the word does not kill |
| P4 atst8 on p1, [end] after color | `test` p1; red to o0 (no end); `atst8 ...` h9-10 = 2, h18 set | as P3, for the one-phase end placement |
| P5 two phases | `phas.i #phase1, #temps4 [wait=1]`; `pcoeff pa<n>, pa<n+1>, sa4` with the PDS depth plane (source 0x22, 3 components) in pa<n>..; `test` p1; `atst8 ...` h9-10 = 2 [end]; phase 1: red to o0; `phas.i #0, #0 [end wait=7]`; ISPA pass type 4 (2 with blend) | left clear, right red if phases are required |
| P6 ideas shader under killp1 | a 32x32 target (the shader's /32 spans 0..1) and an RGBA texture with alpha 0.25 for u < 0.5 and 0.75 for u >= 0.5; `if (color.w < 0.5) discard; gl_FragColor = color;` | H1/H3: left clear, right texture color; H2: all texture color |

The atst8 words are the SGX545 driver's (`f0000184 | c<<21 | c<<14`,
`f9340406` with [end], `f9300406` without; h9-10 = 2 = p1), from `docs/ISA.md`
"What a compiler must emit to discard". The SGX544 class table keeps the
special class's SGX545 encoding, which is why they are the first candidates;
the probe's P2/P3 controls say whether the word is atst8 on the SGX544 at all.
The stock compiler's test word uses aluop 2 and `h12_15 = 12`/`chan = 1`; P1
should be run with both that word and our one-lane word, to confirm the one-lane
form writes p1 the same way. The capture of the stock driver (capture-queue,
`glsh`) is the direct check of what replaces the nop.

### Tablet results (2026-12-18)

How it ran: `mesa/tests/sgx_discard544.c` draws the probe's quad (64x64 pbuffer, clear
(0, 0, 0, 0), `v.x` 0..1, red) and reads the target back; the driver's kill finalizer
(`sgx_program.c`, `usse2_kill_finalize`, reached only under `SGX_COMPILER_DEBUG=killp1`)
puts the probe's word in, picked by `SGX_KILL_PROBE`, with `SGX_KILL_PASS` setting the
draw's ISPA pass type. Before the atst8 it writes its two sa operands, `limm sa3, #0xe00f` (depth ALWAYS, no write) and `limm sa4, #0xee00` (alpha ALWAYS), the ES1 values of
docs/STATE.md, so the word's own depth and alpha tests pass. The module was
powervr_sgx-cmb8.ko, the libraries `kill`'s musl build
(the run record `runs-2026-12-18/kill`: run.sh, one.sh, res/).

The compiled program (11 words): `fa440700`, `or r0, pa0`, `limm r2, #0.5`,
`test.fsub.ge p1, r0, r2 [h12_15=8]`, the feedback `nop` (word 4), the red as limms, `pck
pa0`, and `or o0, pa0, #0 [end]` last (the color move carries the end, there is no
`nop [end]`).

| probe | words at the feedback point | pass type | pixels (left half / right half of 2048 each) | reading |
|---|---|---|---|---|
| P0 | no discard | 0 | 2048 red / 2048 red | baseline, as expected |
| P1 | `nop` (the compiled program) | 0 | 2048 red / 2048 red | **H2: the p1 test alone does not kill** (hardware) |
| P2 | limm sa3, limm sa4, `f0000184 f9300006` (no predicate) | 0 | 2048 red / 2048 red | the control: no kill, no fault |
| P3 | limm sa3, limm sa4, `f0000184 f9300406` (p1) | 0 | 2048 red / 2048 red | no kill under the opaque pass type |
| P3 | the same | 4 | 2048 red / 1024 red, 1024 clear | **the job timed out on both cores and the GPU was reset**; the frame is not a result |

The P3 run under pass type 4 stopped the probe (the run rule: stop on a GPU hang). The
tablet recovered (`microkernel started again`), the module unloaded cleanly. Not run:
P3 under pass type 1, P3 without the sa limms, P4 (the ES1 placement: the final `or o0,
pa0 [end]` replaced by `atst8 o0, p0.nw, pa0, sa3, sa4 [end]` on p1, `f0000184 f9340405`;
the finalizer builds it under `SGX_KILL_PROBE=p4`), P5 and P6.

What this settles: the stock form's p1 test is not itself the kill (H1 and H4 are out),
and the SGX545's atst8 word does not kill under pass type 0 here. Whether pass type 4's
time-out comes from the word (a feedback the ISP waits for and never gets, like the
SGX545's lines), from the missing two-phase split (P5), or from the sa operands is open.
The stock driver capture (capture-queue, `glsh`) is the cheaper next step than more
blind words.

### Discard on the SGX544

The stock driver's form (stock-mini session 3, its README section 3; usse2-isa.md
"discard" has the words) settles what the probe left open: the kill is `(p1) atst8 pa0,
pa0, sa3, sa4 [end]` right after the keep test, ending phase 0 of a two-phase program; the
program opens with `phas.i #<phase 1>, #<temps / 4> [wait=1]` and closes with `phas.i #0, #0 [end wait=7]`; the draw's secondary loads sa3 = `0x0000e008` and sa4 = 0; the ISPA pass
type is 4. P3 hung because its program had one phase, no phas and h18 clear.

What is built (`disc`):

- sgx2.xml: `phas.i` (target l0-17, temporaries h0-7, wait h8-9; wait 7 without end is
  the opaque `fa440700`, a bitset of its own), `phas.i.end` (h19 set, wait h8-10) and
  `atst8` (PRED2 h9-10, end h18, the color pa/o/r, src0 pa, two sa). The assembler checks
  each field's width; the ISA test vectors have the stock words and the rejects.
- The compiler (`s2_finish`): a fragment program with a discard gets the kill and the
  phases. The kill's two sa are sa3/sa4 when the program does not use them, else the two
  after the highest sa it uses (the ideas shader's dependent read has sa0-sa3, so sa4/sa5).
  `out.phase1` is phase 1's index and `out.kill_sa` the first sa. Refused, with a clear
  error: an r or i value live across the split (not known to survive a phase change), a
  spilling program, and a discard with blending (its pass type is not known here).
  `SGX_COMPILER_DEBUG=nodiscard` (or `sgx_compile_options.no_discard`) refuses any discard.
  The tests (sgx2_compile_test, `*discard*`) check the layout for the ideas shader, a
  varying test, a uniform test and an unconditional discard.
- The uploader (`sgxws_upload_usse2`, `phase1`): word 0's target plus the program's place
  in its code base window (the device's window, 8 MiB on the SGX544, not the fixed 512
  KiB), and no upload when the result is past the 18-bit field. specpatch templates carry
  `phase1` (and the shape hashes it and `kill_sa`), so a patched program is relocated
  where it lands; sgx_drawbench's discard check runs a discarding program whose uniform
  changes every draw, compiled against patched, and checks word 0 at every draw.
- The draw: ISPA pass type 4 (`SGXWS_PASS_TYPE_VAL_PUNCH_THROUGH`), the kill's two sa
  words appended to the secondary's values (`SGX544_KILL_SA_*`).
- tools/usc/usse_sim.py models the phases and the kill (`--kill`, self-tests).

On the tablet (2026-12-18, `runs-2026-12-18/disc`, module powervr_sgx-cmb8.ko,
libgallium with the discard on): sgx_discard544 `base` drew 2048 red in each half.
`kill` drew its middle row right (32 clear, then 32 red: the red is written only in phase
1, so the phase pointer, the phase change and the kill acted), but the whole target was
1024 clear and 1024 red in each half, and the render timed out on both cores (`done word
0x0`; core events `0x24300300`/`0x04300300`), the GPU reset and recovered. The run rule
stopped the work there: `ideas`, glmark2's ideas scene, dEQP and the float cases were not
run then (the discard was off unless `SGX_DISCARD=1`). The render setup below fixed it.

What the render needed (2026-12-18, stock-mini session 3 README section 5: the stock render's
setup is the same for discarding and opaque renders, and differs from ours in the
pixel-event program's data). Our renders used the transfer's pixel-event program: data
words 0 and 4 the end-of-tile store task, word 2 the end-of-render task, word 6
0x00020000, and the third path's DOUTU (neither cc3 nor cc4; src1 row 1, words 4-5) taking
its third word from src2 row 0. The stock render's has word 4 = a task that only ends
(0 temporaries, `phas.i #0, #0 [end wait=7]`), word 6 = 0, the third path's src2 row 1, and
word 2 = a second store task. Each is switchable (`SGX544_PE_FORM`, sgx_frame544.c
`sgx544_pixel_event_form`), one change at a time, `base` then `kill` with SGX_DISCARD=1
(runs-2026-12-18/disc, module powervr_sgx-cmb8.ko):

| test | the render's pixel event | `base` (left / right) | `kill` (left / right) | render |
|---|---|---|---|---|
| D1 (before) | the transfer's | 2048 red / 2048 red | 1024 clear + 1024 red / 1024 clear + 1024 red | `kill` timed out on both cores, GPU reset |
| T1 | word 4 = the end task | 2048 red / 2048 red | 1024 clear + 1024 red / 1024 clear + 1024 red | `kill` timed out as D1 (events `0x24300300`/`0x04300300`), reset, recovered |
| T2 | T1, word 6 = 0, third path src2 row 1 | 2048 red / 2048 red | **2048 clear / 2048 red** | **both complete, no time-out** (**hardware**) |

So the punch-through render finishes once the third path's DOUTU reads src2 row 1 with word
6 = 0 on top of the end task in word 4; word 4 alone is not enough. Which of word 6 and the
src2 row matters was not split. T3 (word 2 = the second store task) and the other
differences (the secondary as the single `phas.i [end]`, `SGX544_SEC_END=1`; IPFMISC b8;
the render-details words ours never writes) were not needed and not run. The renders now
use T2 by default (`SGX544_PE_FORM_VAL_RENDER`; `SGX544_PE_FORM=0` is the transfer's form
again); transfers keep the transfer's program (the kernel's).

After T2, with the render form the default (libgallium, musl and glibc builds):
`base` and `kill` with no environment right; sgx_quad544 (64 quads, 800x600) PASS;
sgx_tri544 1326 of 1326 and `full size=256` 65536 of 65536; the 42 float cases
(runs-2026-12-17/vec/cases.txt) 42 Pass; sgx_discard544 `ideas` (the shader as
glmark2 writes it, a 32x32 target) 512 clear on the left and 512 texel on the right, and
with SGX_DISCARD=0 the program refused; dEQP-GLES2.functional.shaders.discard.* 23 of 25 Pass,
against the last full run's results (`$WORK/deqp/latest.csv` on the tablet) 8 new passes (basic, function, static_loop and
function_static_loop, each `_dynamic` and `_texture`) and no new failure (dynamic_loop_dynamic
and dynamic_loop_texture still fail); glmark2 build 247, pulsar 349, bump 380, shading 230,
texture 307 FPS windowed under Weston, as the jelly runs (241-255, 348-355, 375-379, 230-232,
306-311), no GPU error.

**glmark2's ideas scene with the discard on (I1, I1b, ID): a GPU page fault and a reset in every
run** (`job page fault at 0x00000000`, BIF fault address 0x50, requesters 0x2, type 5; "in none
of the last 16 scenes' TA objects"; the GPU recovered each time). With SGX_DISCARD=0 (I0) the
scene ran clean. The logo shadow program fails to compile for one uniform signature ("a
temporary phase 0 writes is read in phase 1": the texel of glmark2's dependent read is in an
r register across the split) and compiles for the others, and those draws (161 a run,
triangle strips, an a8_unorm 32x32 texture, 6 temporaries and 6 pa) are the scene's only
punch-through objects. Explained and closed on 2026-12-20, below.

#### The page fault in ideas

Read from the saved logs (`runs-2026-12-18/disc/res/ID`) and the driver of that day; no run
was needed, and the cause has not been reproduced by putting the old code back. The draws ran the
wrong program. The compile for their values failed, and the driver then drew with the trial program
made at creation, which has no texture words: its listing loads the four words of the dependent
read's state as 0. A texture base of 0 puts an a8 32x32 texture's texels in page 0, and the fault was
at 0x50 there. The failure was lost in two ways: `compile_shader` returned false but left the
program's `kind` as COMPILED, and the failed values' key was stored, so the next draw with the same
values matched it.

Three commits since then close it, each enough alone for this scene as far as the source shows:
the changes that make a failed compile UNSUPPORTED, keep failed shapes as failed, and let this program compile. The punch-through object itself was not at fault, and the movi, coordinate,
in-use and register-hold fixes are not needed to explain it. On the tablet the scene now runs with
the discard on:
ten runs of 5 s under Weston, no fault, time-out or reset, every scanned-out tile as drawn
(`runs-2026-12-20/gl2`).

| ideas, medians | score | draws a frame | 3D a job | frame period | CPU a frame |
|---|---|---|---|---|---|
| discard on (10 runs) | 29 | 344 | 2.80 ms | 28.8 ms | 39.5 ms |
| `SGX_DISCARD=0` (4 runs) | 42 | 200 | 2.45 ms | 17.3 ms | 29.9 ms |

The difference is mostly work that was left out: without the discard the logo's shadow program is
refused and its draws, some 144 a frame, are skipped. The scene waits for the CPU (98 % of one core)
either way. A scene with no discard pays nothing: sm_jelly at 1024 x 600 takes 10.234, 10.220 and
10.235 ms a frame with it and 10.363, 10.218 and 10.251 with `SGX_DISCARD=0`, the same image.

#### Several discards, loops, and a color the kill comes after

- Several discards, or one in a branch or loop, become one flag tested at the end of the program
  (`merge_discards`), and a loop is left as soon as it is set. A single discard in straight-line code
  is as it was.
- A program that can't be split at its test is selected again with the kill after the color: phase 0
  is all of it, the packed color waits in a pa of its own, which survives the phase change, and
  phase 1 moves it to o0 (`s2_late_kill_keep_color`; `SGX_COMPILER_DEBUG2=nolatekill` refuses it
  as before).
- With blending, or on lines and points, no kill is made: gl21.md, "Discards with blending".
