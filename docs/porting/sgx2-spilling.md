<!--
SPDX-License-Identifier: MIT
Copyright © 2026 Andrew Haines
-->

# USSE2 register spilling with latency hiding (design)

This is the plan for letting the SGX544 compiler backend
(`mesa/src/sgx/compiler/usse2/sgx2_compile.c`) compile programs that need more
registers than a task's window holds. Today such a program either fails the
compile or, worse, compiles and is refused by the winsys when it is drawn. The
feature is built in phases. Phase 1 is this document and its hardware
measurement plan, phase 2 the foundations (the simulator's memory model, exact
liveness, the simplest correct spiller). Phases 3 and later make it fast.

Status, as each phase lands, is at the end of the page ("Status").

## Where things stand

### The limits

- **Pixel task.** The background or object state's pixel control word sizes
  the window in fours, at most `SGX544_PCTL_WINDOW_UNITS_MAX` (7) units, so 28
  registers. The temporaries count up from r0 and the primary attributes sit at
  the top: the winsys refuses a draw when temporaries + max(pa registers, 2) is
  over 28 (`sgx544_pctl_iterated()`, sgx544-a31.md "The pixel window past 16").
- **Vertex task.** The VDM draw's window holds the attribute dwords and the
  temporaries, the temporaries rounded up to fours
  (`SGX544_DOUTU_TEMPS_PER_UNIT`): the winsys refuses a draw whose sum is over
  `SGX544_VDM_DRAW_WINDOW_REGS_MAX` (64; 36 to 64 confirmed on hardware). The
  compiler's own check is looser: `S2_VERTEX_MAX_TEMPS` is 64 less one vec4.
- **What the compiler checks today.** `s2_allocate()` fails a pixel program
  only past `S2_MAX_TEMPS` (26, the window less the fixed pa pair) and a vertex
  program past 60. A pixel program with many iterated registers can pass that
  and still be refused at the draw. That is how the dEQP window failures
  happen: `conversions.scalar_to_matrix.int_to_mat4_vertex`'s fragment program
  needs 14 temporaries with 16 iterated registers, 30 in all (our `sgxc -2`
  on the PC), and the draw is refused.

### The allocator

The backend's register unit is a **pair** (two 32-bit registers, an even
first): every vreg takes whole pairs, because the pair-numbered classes name a
pair and write either lane. `s2_liveness()` gives each vreg pair one interval,
its first and last touch over the instruction order, with a pair written before
a loop and read in it stretched to the loop's exit. `s2_place()` is a linear
scan over those intervals; a pair is free again for an interval that starts
after the last touch, never at it (an instruction never writes a pair that one
of its own sources still holds). A vreg marked `contig` (a dot product's
four-register run, a dependent read's state quad) is placed as one block.

Before allocation, the register-pressure scheduler (`s2_schedule()`) reorders
straight-line runs of pure words and keeps whichever of several orders the
allocator places in the fewest temporaries, then searches relocations while the
program is still over its budget (`s2_sched_budget()`). Spilling starts where
that leaves off.

### The memory path: what exists and what does not

The brief for this work assumed that local arrays already use a scratch path on
the SGX544. **They do not.** On USSE2 the NIR options unroll every indirect
access (`force_indirect_unrolling`), arrays become ordinary vregs, and the
backend fails an indirect register access outright. Neither the compiler nor
the gallium driver nor the winsys has a per-instance scratch buffer today. What
is known about the memory instructions:

- **Encodings** (usse2-isa.md "Loads, stores and fences"): `ld` (class 0x1d)
  and `st` (0x1e) with the SGX545's fields: base, offset, data or destination,
  the mode (`a` absolute, `l` local), the size, the repeat count (up to 16), the
  DRC bit h0, and `wdf` with its DRC. The assembler and `sgx2_isa_encode()`
  already handle them.
- **On hardware, SGX544:** `st.a.d` from an event task and from the `--copy`
  round's pixel task lands (sgx544-a31.md "The first task ran", the
  `store.txt` probe); `st.a.d base, #0` writes at base + 0, not base + 4 as on
  the SGX545. `ld.a.d` from an event task reads back with a `wdf`. An event
  task may make only ten memory operations (sgx544-a31.md "Ten memory
  operations per event task"); **whether a pixel or vertex task has a limit
  like it is not known**, and a spilling program would make many.
- **From the stock programs' structure** (our own description, usse2-isa.md):
  loads alternate DRC 0 and 1, each DRC has its own `wdf` before its data is
  used; a temporary array's base is `sa0`/`sa1`, set by the secondary program.
- **On the SGX545** (ISA.md, hardware): an `l` (local) load or store is offset
  per instance by the hardware, so a program addresses its own slots with one
  base for all instances. Not run on the SGX544.

So the spiller needs a scratch buffer from the driver and three hardware
facts first (does `.l` offset per instance here, how big is one instance's
share and how many instances share the buffer, does a pixel task have a memory
operation limit). The measurement plan's group A settles them. Phase 2 builds
the compiler side against a contract that leaves those three open (below,
"The scratch contract").

## 1. Liveness and last use

The allocator's interval per pair is right for placement but too coarse for
spilling: the spiller needs to know, at each instruction, which values are
live, when each is next used, and the exact instruction after which each dies.

**Definitions.** The unit of liveness is the allocation unit, the vreg pair
(or a contiguous vreg as one block). At each instruction index `ip`:

- a pair is **defined** at `ip` when the instruction's destination names it;
  the definition is **partial** when it writes one lane (the single-register
  classes, a pair class with a one-lane write mask) and **full** when it writes
  both. A predicated destination (any predicate but "always") is partial in
  effect: when the predicate is false nothing is written, so the old value
  survives. A partial definition reads the other lane's old value in the sense
  that matters here: the register must still hold it after the instruction.
- a pair is **used** at `ip` when a source names it.
- the **last use** of a value is the last instruction, along every path, that
  reads the pair before the next full definition or the end of the program.
  The pair's register is free from the instruction after its last use. An
  instruction may not write a register one of its own sources reads, so a
  register freed by a last use at `ip` is free for definitions at `ip + 1`
  (that is the rule `s2_place()` keeps, and it stays: changing it would change
  every fitting program's code, below).

**Control flow.** The selection's control flow is structured: forward branches
for `if`, one backward branch per loop to its head, `break` and `continue` as
branches to the loop's exit or head. Liveness is computed as a backward
data-flow problem over the blocks the labels and branches cut the linear order
into, iterated to a fixed point (loops make it cyclic). That gives, per block,
the set of pairs live at its entry and exit, and inside a block the exact last
use by a backward walk. The present interval rule ("written before the loop and
read in it: live to the loop's exit") is the special case for a value read
around the back edge; the data-flow form also gets right a value **defined
inside** a loop and read on the next trip before it is redefined, and a value
live out of only one arm of an `if`.

**Outputs.** Pixel outputs (`o0`) and vertex outputs (`o` registers) are not
vregs; they are written in place and never allocated, so they are not spilled.
A value copied into an output dies at that copy if nothing else reads it. The
primary attributes (`pa`) are the program's inputs: re-reading a pa register is
free, so a value that is a pa copy is rematerialized, never spilled (section 2).

**Internal registers.** `i0`-`i3` are not vregs either. They are assumed not to
survive a deschedule, and a `wdf` deschedules, so no spill code may be placed
between the instruction that writes an internal register and the last one that
reads it (a dot product's `vmov i0` and its `fdp` words). The spiller treats
such a run as one **group**: a reload for any word in it goes before the
group, a store after it.

**What the allocator gets.** Phase 2 exposes, per pair, its interval (as now)
and a sorted list of the instruction indices that touch it, each with flags
for a use, a definition and a predicated definition and with its loop depth
(`struct s2_live`, `s2_live_build()`); from those the spiller derives next use
and last use. Phase 2 does not yet tell a full write from a one-lane one: every
write after the first is treated as partial (a reload before it), which is
always correct and costs a load where the write covers both lanes. The block-level data-flow form replaces the interval
rule in phase 3, behind a check that fitting programs keep their code.

**Fitting programs keep their code.** Spilling and every later phase only run
when the allocator's first placement is over the task's budget. A program
that fits is allocated exactly as today, word for word; the PC tests and the
dEQP survey check this (section 8).

## 2. What to spill

**Belady, weighted.** At a point where too many pairs are live, evict the live
pair whose next use is furthest away; that is optimal for one register class
with uniform costs. Two weights correct it here:

- **loop depth:** a use inside a loop of depth `d` counts as `W^d` uses
  (`W` = 8, a named constant until measurements say otherwise), and a pair
  whose next use is in a deeper loop than the spill point is a poor candidate
  even if it is far away in linear order, because the reload repeats every
  trip;
- **cost:** each candidate's cost is what spilling it adds (one store per
  definition, one reload per use group) under the cost model of section 6,
  divided by the pressure it relieves (the instructions over budget its
  interval covers). The cheapest per unit of relief goes first.

**Cheaper than a spill: rematerialization.** Some values can be made again
from what is always there, with no store and no wait. In order of preference:

1. **constants:** a `limm`, or a constant the selection placed in a register
   (`s2_limm`, `s2_copy` of an `S2_K`): re-emit the `limm` before the use. One
   word, no latency.
2. **uniforms:** a copy of an `sa` register (`S2_VAL_U`): read the `sa` again,
   or fold the `sa` straight into the use when its operand slot takes `sa`.
3. **iterated values:** a copy of a `pa` register (an iterated varying, a
   texel's register) is re-read from `pa`, which keeps its value for the whole
   task unless the program writes it (the dependent read's coordinate pairs
   are written; those are not candidates).
4. **one-word functions of the above:** a conversion or a negation of a
   rematerializable value (`i2f` of a uniform, a texel channel's unpack) when
   its single source is itself available at the use.

A remat candidate is cheaper than any spill and is chosen first, as long as
its sources are available at the use.

**Shrinking pressure before spilling.** Some sequences hold more temporaries
than their result needs: the integer conversion chains (`i2f`/`f2i` of a
vector, each channel's clamp, truncate and convert kept live together), the
integer division expansions and the per-channel selects of an `ivec4`
selection. The scheduler already reorders straight-line pure words; phase 4
adds a selection-level change so a vector conversion is emitted channel by
channel to completion instead of stage by stage, and checks the dEQP window
cases (`operator.selection.*_ivec4_fragment`, the `int` divisions,
`conversions.scalar_to_matrix.*_to_mat4_vertex`) for which of them then fit
with no spill at all.

## 3. Live-range splitting

**A reload makes a new value.** Spilling a pair splits its live range at every
use: each use group (one instruction, or one internal-register group) gets a
**new vreg** that the reload defines and that group's references are renamed
to. The allocator places each new vreg in whatever pair is free at that
point; nothing is copied back to a "home" register, because there is none.
Phase 2 reloads right before each use group ("spill everywhere"); phase 3
merges neighboring uses into one reload when the register stays affordable
between them.

**Definitions.** Every definition of a spilled pair writes a new vreg too and
is followed by a store of it. A partial or predicated definition needs the
other lane (or the old value) in its register, so it is preceded by a reload
into that new vreg unless it is the pair's first definition (nothing to
preserve). A full, unpredicated definition needs no reload.

**Spill slots.** The scratch area is per instance (the scratch contract).
A spilled pair takes one slot of two dwords; a slot is free again after the
last reload of the value it holds, so slots are colored like registers, by an
interval scan over the spilled values' memory lifetimes (first store to last
reload). Phase 2 gives each spilled pair its own slot; reuse comes in phase 3.
A contiguous vreg (four registers) takes two adjacent slots and moves as one
repeat-4 `ld`/`st`.

**Loads and stores as words.** A store of a pair is one
`st.l.d <base>, #<slot dword>, rN [rpt=2]`; a reload is one
`ld.l.d rM, <base>, #<slot dword> [rpt=2, drc=k]` then, before the first use,
`wdf [drc=k]`. A run of adjacent slots reloaded together is one `ld` with a
larger repeat (up to 16 dwords). The immediate offset has 7 bits, so 128 dwords
(64 pairs) are reachable from one base without address arithmetic; past that
the program fails the compile (far beyond any shader seen).

## 4. Latency hiding

A reload's data is not there until its `wdf`; the time in between is free for
other work. The phases after 2 move the spill code from "load, wait, use" to:

- **Early reloads.** Issue a reload as early as the registers allow: the
  earliest point after which a pair stays free until the use. The trade-off is
  explicit: an early reload ties up its destination pair from the `ld` to the
  use, which is pressure. The existing regpress scheduler gets the spill code
  as ordinary nodes with two new kinds of edge (a `ld` before its `wdf`, the
  `wdf` before the uses) and a cost: for each candidate placement it already
  measures temporaries; it now also counts the cycles between `ld` and `wdf`
  that are covered by independent work. A placement is better when it hides
  more latency without pushing the program over its budget.
- **Independent work between the `ld` and its `wdf`.** Anything that does not
  read the reloaded register can go there: the scheduler fills the gap with
  ready pure words, then lets the `wdf` sink to the first use.
- **Two channels, double buffered.** The two data return channels each have
  their own `wdf`. Reloads are grouped: group *n* goes on DRC *n mod 2*. While
  group *n*'s data is being used, group *n + 1*'s loads are already in flight on
  the other channel; its `wdf` waits only for its own channel. Within a group,
  several reloads share one `wdf`, issued before the group's first use.
  "Keep a couple of registers available": the register budget the scheduler
  plans with reserves one group's destinations for the group in flight, and the
  group in use holds the other set: two sets, swapped each group.
- **Stores right after the definition.** A store has no wait of its own; it is
  issued directly after the word that defines the value, so the register is
  free for the next value as soon as possible. If the value has a later use
  before the pressure point, it stays live in its register as well (a split:
  register until the pressure point, memory after).
- **A store and a later load of the same slot.** Within one instance, a load
  issued after a store to the same address must see the stored data. Whether
  the hardware keeps a task's memory operations in order is not known for the
  SGX544 (the SGX545 is seen to: an instance's own loads read its earlier
  stores, ISA.md "Instance slots"). Phase 2 puts nothing between them (a reload can follow its store with only
  the group in between); from phase 3 the spiller keeps a minimum distance in
  words between a store and any load of the same slot until probe A4 settles
  the order, and A4 also tells whether an `idf` (the other fence) is needed in
  between. With slot reuse, the same holds
  for a store to a slot that an earlier reload of another value read: the
  reload's `wdf` must come before the new store.
- **Deschedules and internal registers.** Each `wdf` lets the core switch to
  another instance; nothing may wait while an internal register is live
  (section 1). The double-buffered schedule places its waits at group
  boundaries for the same reason.

## 5. Occupancy

The core keeps several instances in flight and switches between them when one
waits (a `wdf`, a texture read). The registers per instance decide how many
fit in the core's register store at once: a 12-register window may let more
instances run than a 28-register one, and more instances hide more latency
(each `wdf` is more likely to find another instance ready).

This is a **hypothesis**, not a fact: nothing in our documents says how the
SGX544 shares its register store, or whether the window size changes the
number of instances in flight. Probe group E measures it: the same shader's
time at windows 12, 16, 20, 24 and 28. Three outcomes are possible and the
cost model uses each differently:

- **No effect:** the window costs nothing; spill only what does not fit.
- **A step function** (time jumps at certain window sizes): then a program
  just above a step may run faster with a few spills that bring it below.
  The cost model compares, for each window step below the program's need, the
  spill cost to reach it against the measured speed-up of that step, and picks
  the cheaper. The spiller gets a target budget smaller than the window.
- **Smooth:** each register costs a measurable fraction of throughput; the
  cost model adds it per temporary and the trade-off is continuous.

Until measured, the target budget is the window itself.

## 6. The cost model

**One table, measured numbers.** `tools/usse2/prof/usse2.cost` already prices
each class in cycles, every number a guess (one word, one cycle). The
measurements of the plan below replace the guesses for the load, the store
and the wait, and add what a static per-word price cannot say: a latency.

The model:

- **issue cost** per word (cycles the instance's pipe is busy): from
  `usse2.cost`, by class or mnemonic;
- **load latency** `L(n)`: cycles from a `ld` of `n` dwords (1, 4, 16 measured,
  others interpolated) to its `wdf` releasing, when nothing else hides it;
- **hidden cycles**: the issue cost of the words between a `ld` and its `wdf`
  that do not depend on it; the exposed wait is `max(0, L(n) - hidden)`;
- **overlap**: whether two loads on DRC 0 and DRC 1 overlap (probe C). If they
  do, two groups in flight cost `max` of their latencies, not the sum;
- **occupancy factor**: from probe group E, the throughput at the program's
  window relative to the smallest window.

**Where it is used.** The spiller uses it to rank candidates (section 2) and
to choose between spilling and a smaller target window (section 5). The same
model prices a finished program: phase 3 adds a backend estimate, printed by
`sgxc -2` (and `SGX_COMPILER_DEBUG=cost` in the driver's log), that walks the
final words with the model above and reports issue cycles, exposed wait cycles
and the total, so two spill strategies for the same shader are compared on the
PC. `usse2prof` prices the stock compiler's words per source line and stays a
separate tool; it reads the same `usse2.cost`, so its load, store and wait
prices follow the measurements too.

## 7. The simulator

`tools/usc/usse_sim.py` runs our emitted words on one instance from the
disassembler's text. It takes the native-int branch's USSE2 float classes and
gains a memory model:

- a per-instance **scratch memory** (dwords, from the `l` mode's base and
  offset; the base register's value is an address the test chooses);
- `st` writes memory at once (the order question is the hardware's, probe A4;
  the simulator is strict instead, below);
- `ld` is **asynchronous**: its destination registers are marked **poisoned**
  with the DRC it used, and the loaded data is held aside;
- `wdf [drc=k]` delivers every pending load on DRC `k` into its registers and
  clears their poison;
- **reading a poisoned register fails the run** with the instruction and the
  register named, and so does **writing** one (the load would overwrite it
  later), a `wdf` with nothing pending on its DRC is allowed (harmless), and
  ending the program with a load pending fails;
- a store reading a poisoned register fails the same way.

So a missing `wdf`, a `wdf` on the wrong channel, or a use moved above its
`wdf` fails the PC tests instead of producing a plausible wrong value.

## 8. Testing

**Compiler tests** (`mesa/src/sgx/compiler/usse2/tests/sgx2_compile_test.cpp`):

- every existing test keeps its words (the goldens are unchanged);
- shaders built with `nir_builder` that need about 30, 40 and 60 temporaries
  (many independent values kept live to a final sum): each compiles, fits the
  window, contains `st`/`ld`/`wdf`, and every `ld`'s destination is waited on
  before it is read (a static check over the decoded words);
- unit tests of the liveness information: next use and last use on straight
  code, an `if`, a loop with a carried value, partial (one-lane) definitions.

**Simulator checks.** The spilling shaders are run in `usse_sim.py` with
random inputs and compared with the same shader computed on the host; the
memory model above makes a misplaced or missing fence fail. A small set of
hand-written programs checks the model itself: one `ld` with and without its
`wdf`, a `wdf` on the other channel, two channels interleaved.

**dEQP compile survey.** The native-int work's survey (`survey.py` over the
GLES2 shader test files, compiled with our `sgxc -2`) now also checks the
window: a program that compiles but would be refused at the draw counts as a
failure. Before and after spilling the survey reports how many cases compile
and fit, and the emitted words of every case that fit before are compared:
they must be identical. The cases known to fail on the window on hardware
(`conversions.scalar_to_matrix.*_to_mat4_vertex` and `_to_mat3_vertex`,
`operator.selection.*_ivec3_fragment` and `_ivec4_fragment`, the `int`
division `ivec4` cases, and the rest of the native-int and float-int lists)
are the hardware tests once the driver side exists.

## The scratch contract (compiler and driver)

The compiler side, so that phase 2 stands on its own:

- a program that spills reports `sgx_shader.spill_dwords`, the dwords one
  instance needs, and `sgx_shader.spill_sa`, the absolute `sa` register that
  must hold the scratch base. The base is allocated like a uniform, after the
  program's uniforms;
- the spill code addresses `<base>, #<dword offset>` in the `l` mode;
- the driver allocates the buffer and writes its address into `spill_sa`
  through the secondary program, as it does for the constant-memory block's
  bases (`mem_base_slot`). How large it must be (dwords per instance times the
  instances that can be in flight, per core) and whether the base must be
  offset per pipe the way the SGX545's temporary arrays are (`g17`), the
  probes say.
- the driver does this for every SGX544 fragment program that needs it, in the
  `l` form ("Seventh round" below), through the draw's pixel secondary;
  `SGX_SPILL=0` turns it off and such a program fails the compile as before. The PC tests and the
  survey turn it on.

If probe A2 finds that `l` mode does not offset per instance on the SGX544,
the fallback is the `a` mode with an address the program computes once at its
start (base + instance key × `spill_dwords` × 4); the instance key would then
need its own probe (the SGX545's is built from `g17`, `g21`, `g22`, `g25`).
The spill code itself does not change, only its base register.

## Phase plan

| phase | content | where it is tested |
|---|---|---|
| 1 | this document; the measurement plan | review |
| 2 | simulator memory model; liveness and last use exposed; spill on failure (Belady, reload into any free register, one `wdf` right before the use); the scratch contract | PC: unit tests, goldens, simulator, dEQP survey |
| 3 | latency scheduling: early reloads, independent work under the load, DRC 0/1 double buffering, shared `wdf`, slot reuse; block-level liveness; the backend cost estimate | PC, then tablet timing (plan group D) |
| 4 | rematerialization (constants, uniforms, iterated values); selection that keeps conversion chains short | PC, survey |
| 5 | the occupancy-aware cost model and target budget | tablet (plan group E) |
| driver | the scratch buffer and its `sa` base (after probe group A) | tablet: the dEQP window cases |

---

# Hardware measurement plan (phase 1b; written, not run)

Every probe below runs as an o0 probe of the `--copy` round's pixel task, the
harness the native-int hardware work used: base line `s-r1-w.line` (window 12:
r0-r7 are the probe's, pa0 is r10), the probe wrapped in a sentinel `limm o0`
and `nop [end]`, at most 10 instructions in all (the copy's 0x80-byte shader
slot holds the splice too). The result is o0 and the count of the target's
pixels that agree; faults are counted from dmesg.

The probe sources are `drm/tests/usse-probe/spill/*.s` (our assembler text,
sentinel and end included), and `drm/tests/usse-probe/spill/run.sh NAME
[FLAGS]` runs one: it assembles NAME.s with our `sgx2-asm`, copies it to the
tablet, writes the base line with `BLIT=` set to `$BLIT` and `BL` set to
`--copy --probe=FILE FLAGS`, runs `tools/tablet/run-copy.sh` (main checkout)
as `probe-run.sh` does, and prints o0 un-rotated, the count, the probe page,
timing and secondary-program lines, and the fault count. Values below are hex
unless marked.

## The blit's probe flags (`drm/tests/powervr_sgx_blit.c`, the `spill` build)

1. **`--probe-page-sa=N`:** a zeroed 1 MiB page in the general heap, its GPU
   address in `sa N`. The secondary PDS program delivers it the way the
   driver's draw-time constants are delivered (sgx544-a31.md, "Draw-time
   constants in sa: the pixel secondary program"): data row 0 is the address
   and the DOUTA control word `N << 8`, row 1 the DOUTU of the nop task (word
   1 = 2), code DOUTA, DOUTU, HALT. The blit also sets pixel control b17 in
   background word 1 after any `-m` pokes, without which the pixel task does
   not see the secondary's sa. The words are printed (`secondary PDS at
   ...`). After each render the page's nonzero dwords are printed, `probe page
   dword I (+0xB): 0xV` for the first 64, then `probe page: K nonzero dwords of
   262144`. Off by default; with it off nothing changes.
2. **`--probe-reps=N`** (1-255): the render N times, one setup. Prints
   `probe time: min A us, median B us, max C us over N (wall, submit to wait)`
   from `CLOCK_MONOTONIC` around each submit and wait. Then, when the module
   is `gputime`'s (it has the `job_timing` parameter and debugfs
   `pvrsgx_job_times`), the GPU timer deltas of the jobs those renders made:
   the blit sets `job_timing` to 1 for the reps (and back to 0 if it was 0),
   reads the ring's lines with ids above the last one before the reps, and
   prints one line per kind of job and timer bank:
   `probe gpu transfer bank0: min A, median B, max C ticks (a, b, c us) over N jobs`.
   Without that module it says so and the wall times stand alone.
   `--probe-times=PATH` names the debugfs file if it is not the first
   `pvrsgx_job_times` under `/sys/kernel/debug/dri`.
3. **`--probe-target=W`:** a W x W target instead of 64 x 64, in steps of 32,
   up to 1024 for `--copy` (256 for `--ta`, its region array's limit); the
   result line counts the W x W pixels that agree with pixel (0, 0).

The armhf binary is built with `out/armhf-musl/build-blit.sh` (the script
the tablet's blits come from; clang, lld from `/usr/lib/llvm-18/bin` on the
PATH): `sh out/armhf-musl/build-blit.sh src/powervr_sgx-spill
out/powervr_sgx/powervr_sgx_blit-spill`, copied to the tablet's work directory as
`$WORK/blitspill` (run.sh's default `BLIT`; `$WORK` is any directory on the tablet).

### Timing: the GPU timer, not wall time

SGX_CR_TIMER (0x0144) counts at the core clock / 16: 18.75 MHz at 300 MHz,
one tick = 16 core clocks (sgx544-a31.md). Bank 0 is core 0's. The module
samples it when a job starts and when its completion is seen, so a job's delta
covers the job and the kick and completion overhead around it, about 87 us a
job (5.2 us of resolution is 1/16 of that, small). Every timing probe is
therefore still a **difference**, the same loop with and without the thing
measured, now of the median **per-job GPU delta** (bank 0 for core 0; core1's
line when both cores run), not of CPU wall time:

    clocks per pixel per trip = (d_probe - d_base) * 16 * cores_running * pipes
                                / (pixels * iterations)

with `d` in ticks, `pixels` = W x W, `cores_running` 1 or 2 (both cores take
tiles of one render), and `pipes` the parallel instances retiring per clock,
which probe B0/B1 calibrates rather than assumes. To keep the 87 us overhead
and the tick small against the measured work, a timing probe wants a delta in
the thousands of ticks: `--probe-target=512` (262144 pixels) with K = 1000
trips is 2.6e8 instance-trips, milliseconds at any plausible rate. Wall time
is printed as well and is the fallback when the module lacks the timer.

## The loop every timing probe uses

A counted loop of `K` trips around a body, in the form our compiler emits
for a loop and that ran on hardware (`s2_emit_loop()`: a `test` into p0 with
h12_15 = 8, the one-lane form, then a predicated backward `br`). F32 operands
name register pairs by their even register, so the counter is r6 and the step
1.0 is in r4; the test compares against the immediate 0, so no zero register
is needed. The body has r0-r3:

```
limm r6, #K_AS_F32 [skipinv]
limm r4, #0x3f800000 [skipinv]
loop:
  BODY
  fsub r6, r6, r4
  test.fsub.gt p0, r6, #0 [h12_15=8]
  (p0) br #-(BODY_WORDS + 2)
or o0, rX, #0                ; the body's check value
```

`sgx2-asm` assembles each of these lines (checked: `fsub r6, r6, r4` is
00c41083 08a441a4, `test.fsub.gt p0, r6, #0 [h12_15=8]` 20038180 48098a81).
The slot's 10-instruction limit leaves a body of at most 2 words beside the
sentinel, the two limms, the three loop words, the result `or` and `nop
[end]`; longer bodies (B1, D_n) need a larger probe slot in the blit first
(open: `PROBE_SHADER_SLOT` is 0x80 bytes).

`K` = 1000 (0x447a0000) for the timing runs; a K = 1 run of each probe checks
the value first. Each probe is run with `--probe-target=512 --probe-reps=50`.

## Group A: does the memory path work from a pixel task (run first)

All with `--probe-page-sa=8`; every file is in `drm/tests/usse-probe/spill/`
and fits the slot. The commands, from the worktree:

```
BLIT=blitspill drm/tests/usse-probe/spill/run.sh A1  --probe-page-sa=8
BLIT=blitspill drm/tests/usse-probe/spill/run.sh A2  --probe-page-sa=8
BLIT=blitspill drm/tests/usse-probe/spill/run.sh A2  --probe-page-sa=8 --probe-target=32
BLIT=blitspill drm/tests/usse-probe/spill/run.sh A4b --probe-page-sa=8
BLIT=blitspill drm/tests/usse-probe/spill/run.sh A4c --probe-page-sa=8
BLIT=blitspill drm/tests/usse-probe/spill/run.sh A6  --probe-page-sa=8
BLIT=blitspill drm/tests/usse-probe/spill/run.sh A5r --probe-page-sa=8
BLIT=blitspill drm/tests/usse-probe/spill/run.sh A6w --probe-page-sa=8 -m 1=0x2801e000
```

| probe | body (between the sentinel and `nop [end]`) | expected | tells |
|---|---|---|---|
| A1 | `limm r1, #0xcafe0001; st.a.d sa8, #0, r1; ld.a.d r2, sa8, #0; wdf; or o0, r2, #0` | o0 0xcafe0001 on every pixel; page dword 0 = 0xcafe0001, 1 nonzero dword | `a`-mode store and load in a pixel task, and the sa delivery |
| A2 (A4) | `limm r1, #0xcafe0002; st.l.d sa8, #0, r1; ld.l.d r2, sa8, #0; wdf; or o0, r2, #0` | o0 0xcafe0002 | `l` mode from a pixel task, and (no word between the store and the load) store-then-load order without a fence |
| A2b | A2 again at 64 x 64 and at `--probe-target=32`: the page lines | one dword per instance slot, or all at dword 0 | whether `l` offsets per instance, by what stride, and whether by pixel (count grows 4x with the target) or by hardware slot (count stays) |
| A4b | A2 with `wdf` between the store and the load | o0 0xcafe0004 | the fence after a store, if A2 failed |
| A4c | A2 with two `nop`s between | o0 0xcafe0005 | a gap instead of a fence, if A2 failed |
| A6 | `limm r7, #0xcafe0007; st.l.d sa8, #0, r0 [rpt=8]; limm r7, #0; ld.l.d r0, sa8, #0 [rpt=8]; wdf; or o0, r7, #0` | o0 0xcafe0007; dword 7 of each slot 0xcafe0007 | the repeat's step (one dword per register) both ways |
| A5r | A6 with a second store and load at offset 8: 32 dwords in 4 memory words | o0 0xcafe0006 | past ten dword operations in one pixel task (the event task's limit, sgx544-a31.md); 40 separate memory words need the larger slot |
| A6w | A6 with r15 and `rpt=16`, at window 20 | o0 0xcafe000f | 16-dword repeat; the `probe page: pixel control word` line shows 0x2803e000 (if the base line's own `-m 1=` comes after BL's, it wins: check before reading the result) |

A3 (a per-instance value stored and read back) waits for a register known
to differ per instance in this task; A2b's page answers most of its question.

Each probe's page lines are the second result: the stored words at the
expected places. A2b's layout decides the scratch buffer's size rule: if
instance *i*'s word 0 lands at base + *i* x stride, the stride and the largest
*i* are the driver's numbers. A fault here is a page fault through sa8: the
delivery or the `l` stride (beyond 1 MiB) is wrong, not the GPU.

### First tablet run of `--probe-page-sa` (2026-12-17): the secondary faults

The tablet run used `spill` (the probe layout ahead of `-b sec`). A
probe with no memory access, `or o0, sa8, #0` with `--probe-page-sa=8`,
**faulted**: secondary words `3e001000 00000800 0 0 | 00002180 00000002 0 0 |
070181a6 070401a5 af000000`, a page fault at 0x00004000, `BIF_INT_STAT`
0x000d2000 (requestor b13, the PDS: sgx544-a31.md names b13 the PDS and b12
the USSE code fetch; A1's store fault, 0x400, is b10, the DCU, the unit the
USSE's memory operations go through), type 5; the render did not finish. A
plain `limm r0; or o0, r0` probe gave 0x12345678 on every pixel.

These eleven words are, word for word, `sgx544_pixel_secondary()`'s for one
value (the draw path's, confirmed on hardware): row 0 the value and control
`8 << 8`, row 1 the nop task's DOUTU words (0x2180, 2), code at word 8: DOUTA
`0x070181a6` (src1 row 0, src2 24, selects 0 0 3 1), DOUTU `0x070401a5` (src1
row 1), HALT. So the program's shape is not the difference. What differs is
where it runs: a **transfer's background block** with b17, where no secondary
has been seen to run (the stock transfer's pixel control has no b17, and the
`--sec-probe` runs without it saw nothing), against the **draw's object
secondary word**. Open, in the order to try:

1. b17 alone in a transfer: the K probe with `-m 1=0x1803e000` (the base
   line's `-b sec` secondary, DOUTU only). A fault there puts the cause in
   running any secondary from a transfer's background, not in the DOUTA.
2. Background word 0's data-size field (b28-31 with `-r`/`-b rows28`): with
   `-v` the blit prints the background block; the draw's secondary word has
   none, and a nonzero size moves where the PDS takes the code.

Until then group A uses **`--probe-page-reg=6`**: the blit puts the page's
address in r6 with a `limm` before the probe, so no secondary runs. The
`*g.s` files are group A with r6 as the base (A1g, A2g, A4bg, A4cg, A5rg,
A6g, A6wg), e.g.
`BLIT=blitspill drm/tests/usse-probe/spill/run.sh A1g --probe-page-reg=6`.

### Group A through r6 (2026-12-17): round trips work, the page stays empty

Results (tablet, the blit, `--probe-page-reg=6`):
- `or o0, r6, #0` reads 0x3e001000: r6 holds the page.
- A1g, A2g (64 x 64 and 32 x 32), A4bg and A4cg return their value on every
  pixel with no fault, A2g with no word between the store and the load.
- **The CPU sees nothing**: 0 nonzero dwords in the page after every run.
- A5rg faults at 0x3f800000 (requestor b10, the DCU): its `rpt=8` load into
  r0-r7 rewrote the base r6 (with 1.0, not the stored r6), and the next
  memory word used it. A6g and A6wg have the base inside the repeat too.
- (a) b17 with the base line's `-b sec` secondary: harmless. (b) background
  word 0 = 0x02e00100 for the secondary at 0x2e001000: that is the address
  >> 4 (`bg_pds_full`, no size field with `bg_rows_shift` 0), not a row count,
  and the same form as the 6-word program's. It does not explain the PDS fault.

**Why the page stays empty (probable).** The page is mapped write-combined
(`map_wc`, `pvrsgx_gem.c`), so the CPU reads memory, not a CPU cache. On the
GPU side, the master's system-level cache caches the USSE's requests (the
driver sets `SLC_CTRL_BYPASS` to BYP_CC alone, `pvrsgx_hw.h`), and the driver
flushes and invalidates it (`SLC_CTRL_FLUSH_INV` 0x4d34, b4-7) **before each
kick only** (`pvrsgx_cache_invalidate()`, `pvrsgx_job.c`), never after a job.
sgx544-a31.md already records the effect: with the SLC caching and no flush,
0 of the event task's ten stores reached memory, and `SLC_CTRL_FLUSH` (0x4d2c)
b4 by hand wrote back the same ten. So a pixel task's stores are in the SLC
when the job completes; the GPU reads them back (round trips work), the CPU
does not. The per-core DCU (invalidate 0x0810, done `EVENT_STATUS2` b7) is
invalidated per transfer by the microkernel; no DCU flush register is named in
our docs. Also: without `[moe]` an `a`-mode access goes to base + 4 (i + 1)
(usse2-isa.md, "ld/st address rule"), so A1g's store was at dword 1. The new
probes all use `[moe]`.

For the driver this matters beyond probes: anything the CPU reads that a
USSE task stored (not a PBE write) needs an SLC flush after the job. The fix
to try is `SLC_CTRL_FLUSH` b4 (or 0x4d34) in the job-completion path; spill
scratch itself is GPU-only and needs none.

**Next probes** (`drm/tests/usse-probe/spill/`, blit `--probe-page-keep`: the
page is zeroed once, so with `-n 2` the report after round 2 shows round 1's
stores, which round 2's pre-kick flush wrote back; run.sh prints each round's
o0):

```
BLIT=blitspill drm/tests/usse-probe/spill/run.sh M1   --probe-page-reg=6 --probe-page-keep -n 2
BLIT=blitspill drm/tests/usse-probe/spill/run.sh X1   --probe-page-reg=6 --probe-page-keep -n 2
BLIT=blitspill drm/tests/usse-probe/spill/run.sh N1   --probe-page-reg=6 --probe-page-keep -n 2
BLIT=blitspill drm/tests/usse-probe/spill/run.sh R16a --probe-page-reg=16 -m 1=0x2801e000 --probe-page-keep -n 2
BLIT=blitspill drm/tests/usse-probe/spill/run.sh R16l --probe-page-reg=16 -m 1=0x2801e000 --probe-page-keep -n 2
```

| probe | body | expected |
|---|---|---|
| M1 | stores 0xcafe0021 at `#0` and 0xcafe0022 at `#1` (moe), loads `#1` | o0 0xcafe0022 both rounds; round 1's page empty, round 2's dwords 0 and 1 (the SLC explanation); if round 2's page is empty too, the stores go elsewhere |
| X1 | load `#2`, then store 0xcafe0030 at `#2` | o0 0 in round 1, 0xcafe0030 in round 2: a store outlives its job and the next job reads it (store in one task, load in the next) |
| N1 | store without moe at `#0`, load with moe at `#1` | o0 0xcafe0040: the no-moe store is at base + 4 |
| R16a | `rpt=8` store and load of r0-r7 in `a` mode, base r16 at window 20 | o0 0xcafe0007; page dwords 0-7, dword 7 0xcafe0007 |
| R16l | the same in `l` mode | o0 0xcafe0007; the page shows the per-instance layout (A2b's question) |

If M1's round-2 page is still empty, the next step is a kernel one: the SLC
flush after the job (a module parameter, to test), not another probe.

### Second round (2026-12-17): the SLC confirmed; the base field open

Results (tablet, the blit):
- **M1:** page empty after round 1; dwords 0 and 1 = 0xcafe0021, 0xcafe0022
  after round 2; o0 right both rounds. **The SLC holds a job's stores until
  the next kick's flush** (**hardware**).
- **N1:** the store without moe at `#0` landed at dword 1 (0xcafe0040)
  (**hardware**: base + 4 without moe, as usse2-isa.md's EDM rule).
- **X1:** round 1 read 0 on only 512 of 4096 pixels, the rest (probably)
  0xcafe0030 from other instances' stores to the shared `a`-mode dword;
  round 2 0xcafe0030 everywhere and page dword 2. **Instances see each other's
  `a`-mode stores within a job** (**hardware**; the values on the 3584 pixels
  are **probable** until X1 runs with `DUMP=1`).
- `or o0, r16, #0` at window 20 read the page: r16 is usable there.
- **R16a faulted** at 0xcafe0050 (page 0xcafe0000, requestor b10, the DCU):
  r7's value, not r16's. Word `st.a.d r16, #0, r0 [moe rpt=8]` = `80040000
  f0227000`. Whether the base field is narrower than l14-20, or the repeat
  steps the base, is **open**.

For spilling: per-instance slots need `l` mode (or an address computed from
an instance index); an `a`-mode slot at a fixed address is shared by every
instance. The SLC does not matter for spill scratch (the GPU's own loads see
the stores), only for anything the CPU reads back.

**The kernel side** (`spill`, `pvrsgx_job.c`): `slc_flush_done` (module
parameter, bool, default on) writes `SLC_CTRL_FLUSH` (0x4d2c) b4 in
`pvrsgx_job_process_done()` when jobs have finished, under the reset lock with
the GPU powered, before their fences signal; the cores without the master
bank's SLC (`family->mp->slc_ctrl` unset) skip it. No done bit is known for
the flush (its bits read back as written), so the write is followed only by a
read-back that orders it; if a page still comes back short, a short poll or
delay there is the next thing to try. What it affects: every CPU read of what
a USSE task stored (probe pages, `-s` probe stores, transform-feedback-like
or compute-style stores later); not PBE output, which reaches memory today
(render readbacks work). It adds one register write per completion batch.
Confirm with M1 on that module: the page shows dwords 0 and 1 after round 1.

**Third round of probes** (window 20, `-m 1=0x2801e000`):

```
for b in 8 12 15 16; do BLIT=blitspill drm/tests/usse-probe/spill/run.sh B$b --probe-page-reg=$b -m 1=0x2801e000 --probe-page-keep -n 2; done
BLIT=blitspill drm/tests/usse-probe/spill/run.sh R8a --probe-page-reg=8 -m 1=0x2801e000 --probe-page-keep -n 2
BLIT=blitspill drm/tests/usse-probe/spill/run.sh R8l --probe-page-reg=8 -m 1=0x2801e000 --probe-page-keep -n 2
DUMP=1 BLIT=blitspill drm/tests/usse-probe/spill/run.sh X1 --probe-page-reg=6 --probe-page-keep -n 2
BLIT=blitspill drm/tests/usse-probe/spill/run.sh M1 --probe-page-reg=6 --probe-page-keep -n 2   # with powervr_sgx-slcflush.ko
```

| probe | body | expected | settles |
|---|---|---|---|
| B8, B12, B15, B16 | `limm r1, #0xcafe01NN; st.a.d rN, #0, r1 [moe]; limm r2, #0; ld.a.d r2, rN, #0 [moe]; wdf; or o0, r2` | o0 0xcafe01NN; page dword 0 | the base field's width with no repeat: a fault at a register's value names which register the field reached |
| R8a | `rpt=8` store and load of r0-r7 in `a` mode, base r8 | o0 0xcafe0007; dwords 0-7 | the repeat with the base outside its range; against R16a, whether the base steps |
| R8l | R8a in `l` mode | o0 0xcafe0007; the page's per-instance layout | the spill slot layout (A2b's question) |
| X1 (`DUMP=1`) | as before | run.sh prints the o0 histogram un-rotated (`o0 0xV xN`) | how many instances read 0 and how many another's store |
| M1 on the new module | as before | page dwords 0 and 1 **after round 1** | the kernel flush |

If B16 faults where B15 doesn't, the field is 4 bits for temporaries (r0-r15)
and the base of a spill must sit in r0-r15; if B16 passes and R16a's fault
stays, the repeat steps the base, and the compiler's repeated spills keep the
base outside, or use single-dword spills.

### Third round (2026-12-17): the base field is fine; the repeat steps the base

Results (tablet, window 20, the gputime module, no flush):
- **B8, B12, B15, B16 pass**: o0 right and page dword 0 right. The base field
  reaches r16 with no repeat (**hardware**).
- **R8a faults** at 0xbf800000 + 0x50 (-1.0f, the DCU), as R16a did at r7's
  value + 0x50: a repeated `ld`/`st` with `[moe]` takes its address from other
  registers than the named base.

**Reading (probable).** ISA.md's repeat rule (SGX545, hardware for the ALU
classes): with h21 (`moe`) set, a repeat steps **every operand** by the MOE
increments, which are 1 at program start; `smlsi` (MOE control op 2) sets
them per operand (dest, src0, src1, src2). For `ld` and `st` the base is src0,
so iteration *i* reads its base from r(B + *i*): R8a's second iteration used
r9 (-1.0f there), and the extra 0x50 is the offset operand stepping too. The
compiler's own repeated memory words (`st.l.d sa0, sa10, pa0 [moe rpt=16]`,
usse2-isa.md) are then either bracketed by an `smlsi` that holds the base, or
rely on sa0..sa15 all holding the base. A1-A6's `rpt` assumptions were wrong
for this reason, not because of the base field.

**Why B's stores were in memory after round 1 and M1's not (guess).** The
SLC is write-back: a line reaches memory when it is flushed **or evicted**.
Whether one is evicted before the job ends depends on other traffic through
the cache in that job (window 20 runs fewer instances at once, so a different
amount of it), so a store being visible without a flush proves nothing either
way. B8 at window 12 against M1 at window 20 would separate the window from
the program; the flush (`slc_flush_done`) makes it deterministic.

**Fourth round: the repeat's semantics** (base r8 = page by
`--probe-page-reg=8`, r9 by the new `--probe-page-reg2=9:OFF` = page + OFF;
window 20; data r0 = 0xcafe0100, r1 = 0xcafe0101):

```
P="--probe-page-reg=8 -m 1=0x2801e000 --probe-page-keep -n 2"
BLIT=blitspill drm/tests/usse-probe/spill/run.sh Q1 $P --probe-page-reg2=9:0
BLIT=blitspill drm/tests/usse-probe/spill/run.sh Q1 $P --probe-page-reg2=9:0x100
BLIT=blitspill drm/tests/usse-probe/spill/run.sh Q3 $P --probe-page-reg2=9:0x100
BLIT=blitspill drm/tests/usse-probe/spill/run.sh Q4 $P --probe-page-reg2=9:0x100
BLIT=blitspill drm/tests/usse-probe/spill/run.sh Q5 $P --probe-page-reg2=9:0x100
BLIT=blitspill drm/tests/usse-probe/spill/run.sh Q6 $P --probe-page-reg2=9:0x100
```

| probe | body | reading of the page |
|---|---|---|
| Q1 (9:0) | `st.a.d r8, #0, r0 [moe rpt=2]` | 0xcafe0100 at dword 0; 0xcafe0101 at dword 0 + k, k the offset's step |
| Q1 (9:0x100) | the same, r9 = page + 0x100 | 0xcafe0101 at dword 64 + k: **the base steps**; at dword 1: it doesn't |
| Q3 | the repeat without `moe` | what steps with h21 clear (no-moe addresses are base + 4) |
| Q4 | `smlsi #0, #0, #0, #1` first (data steps only) | 0xcafe0101 over dword 0: the address doesn't step by itself; at dword 1: it does |
| Q5 | `smlsi #0, #0, #1, #1` (offset and data step, base held) | dwords 0 and 1: the form a repeated spill wants |
| Q6 | Q5's store, then `smlsi #1, #0, #1, #0` and `ld.a.d r0, r8, #0 [moe rpt=2]` | o0 0xcafe0111: the repeated reload |

A base in pa or sa would step the same way under `moe` (the stepping is per
operand, not per bank), so it isn't a separate probe; sa is also not
reachable until the secondary's PDS fault is solved.

**For the spiller.** Phase 2 emitted a whole pair as `rpt=2` with `[moe]` (the
base would step to the next sa register on the second dword) and a single
dword without `[moe]` (base + 4 x (offset + 1): consistent between store and
load, but one dword past the slot, so the last slot overran the scratch
size). It now emits one word a dword, each `[moe]`, no repeat
(`S2_SPILL_RPT`, `s2_spill_pair()`): `st.l.d saB, #2k, rLo [moe]; st.l.d
saB, #2k+1, rHi [moe]`, the form B8-B16 confirm. The 18 spilling dEQP
programs recompile and agree with their unspilled forms in the simulator (20
runs each); the unit tests pass. A repeated spill of a contiguous group needs the `smlsi` form Q5/Q6 confirm,
before the word, and the MOE state restored after it if later code relies on
the default; until Q5 and Q6 pass, the compiler keeps single dwords.

### Fourth round (2026-12-17): the repeat, settled; the flush works

Results (tablet, the `slc_flush_done` module, window 20, base r8, no
faults): Q1 the base steps (r9) and the offset doesn't; Q3 without moe both
the base and the address step (r8 + 4, then r9 + 8); Q4 `smlsi` with a zero
base increment holds the base but nothing then moves the address; Q5 the
immediate offset doesn't step even with the src1 increment; Q6 o0 right on
3671 and 3657 of 4096 (the rest the shared-dword race of `a` mode); X1 505
zero readers (the first 8 x 8 blocks) and 3591 of another instance's value;
M1's page visible after round 1. Recorded in usse2-isa.md, "Loads and stores
from a pixel task", as **hardware**.

**The repeated spill.** With an immediate offset there is no form: held, the
base writes every iteration to one dword; stepped, each iteration needs its
own base register holding the same address (a register per dword, which is
what spilling saves). Three ideas are left, each one probe:

```
P="--probe-page-reg=8 -m 1=0x2801e000 --probe-page-keep -n 2 --probe-page-reg2=9:0x100"
BLIT=blitspill drm/tests/usse-probe/spill/run.sh Q7 $P   # postinc (h9), base held; o0 = r8 after
BLIT=blitspill drm/tests/usse-probe/spill/run.sh Q8 $P   # preinc (h8), the same
BLIT=blitspill drm/tests/usse-probe/spill/run.sh Q9 $P   # a register offset r10 = 0, r11 = 4, src1 increment 1
```

Q7/Q8: if the address steps (0xcafe0101 at dword 1) a held base plus a
post-increment is the repeated form; if r8 changes, the flag writes the base
back (a stride walk, not a spill form). Q9: 0xcafe0101 at dword 1 means a
register offset steps and counts bytes (dword 4: dwords); a repeated spill
would then need its offsets in consecutive registers, which costs what it
saves unless they are shared. Until one passes, the compiler keeps **one
dword a word with `[moe]`**, which every probe above confirms.

**The driver's scratch** (`spill`):
- `SGX_SPILL=1` turns `sgx_compile_options.spill` on for SGX544 fragment
  programs (`sgx_program.c`); vertex programs don't spill yet. The program's
  `spill_sa` and `spill_dwords` go to `sgxws_prog.spill_sa544` and
  `spill_dwords544` (with `SGX_DEBUG=draw`: "the pixel program spills N
  dwords an instance, its base in saM").
- The draw (`sgxws_544_draw()`, `sgx_frame544_rec.c`) adds one value to the
  draw's own pixel secondary, the one the gallium draw path already uses for
  a dependent read's state words (confirmed on hardware; not the transfer's
  background secondary, which faults): the context's scratch buffer's address
  into `sa<spill_sa>`. `sgx544_pixel_secondary_regs()` takes a register per
  value, so the dependent read's sa0.. and the scratch base (sa10 with no
  uniforms) go in one program; pixel control b17 follows from it.
- The buffer (`sgxws_ctx.spill_bo`) is made at the first spilling draw, one
  size for good (`SGXWS_544_SPILL_BYTES`: 128 dwords x 4096 instances, 2 MiB),
  so no frame in flight is left with a freed buffer. 4096 instances is a guess
  (every pixel of a 64 x 64 target) until the `l` mode's per-instance layout
  is measured: R8l or A2g with `--probe-page-keep` on the flush module.

**First spilled-shader tablet test.** `dEQP-GLES2.functional.shaders.functions.
datatypes.mat4_fragment` (one of the 18 over-window programs, fragment only,
no dependent read), the armhf libraries from `build/m544-sp/armhf-install`,
the `slc_flush_done` module:
1. `SGX_SPILL=0`: the compile fails as today (the baseline: Fail or
   NotSupported, no draw).
2. `SGX_SPILL=1 SGX_DEBUG=draw`: the "spills N dwords ... sa10" line, the
   draw's secondary with two DOUTAs or one, no BIF fault; the case passes.
3. If it fails with no fault, the same with `SGX_SPILL=1` and a 32 x 32
   viewport (fewer instances) to see whether the scratch layout is the
   cause; a DCU fault (requestor b10) past the buffer says the `l` offset is
   per pixel and larger than 4096 instances, so the R8l probe goes first.
The other 17 follow with the dEQP failed-only list.

### Fifth round (2026-12-17): `l` is not per instance; the slot key

Results (tablet): R8l faulted (rpt=8 steps the base). A2g (one
`st.l.d`/`ld.l.d`, no moe, `--probe-page-keep`) at 64, 32 and 128 square:
the page always held **one** dword (dword 1), so **`l` mode does not offset
per instance on the SGX544**: every instance stores to the same address (at
128 x 128 only 8192 of 16384 pixels were right; not understood). Q7/Q8
(post/pre-increment, base held) and Q9 (register offset with an `smlsi`
src1 increment) didn't step and didn't write the base back. Single-dword
`[moe]` stays. `mat4_fragment` with `SGX_SPILL=1` compiled but the draw gate
refused it ("reads constants through SA"): the scratch base's sa counted as
a constant. Fixed: the gate (`usse2_unsupported`) passes a program whose
only sa is its scratch base.

**The per-instance address is software's.** The corpus's scratch arrays
take an instance number from the special registers (usse2-isa.md,
`imae pa26, pa26, g45, g17`), and on the SGX545 (docs/ISA.md "Special
registers (g<n>), read back", **hardware**) g17 is per pipe (0-3), g21 a
slot 0-31 per quad, g22 the quad's place in its 8 x 8 block (0-15), g25 the
pixel's place in its quad (0-3), and in a vertex program
`g17 << 11 | g21 << 6 | g22 << 2 | g25` numbered the instances in flight.
Nothing has read a g register on the SGX544 yet. Probes
(`drm/tests/usse-probe/spill/`, window 12, page in r6):

```
OUT=${OUT:-.}   # where the dumps go
S=drm/tests/usse-probe/spill/run.sh; P="--probe-page-reg=6 --probe-page-keep"
for g in $(seq 0 45); do G=$g DUMPFILE=$OUT/g$g.bin $S Gn; done   # each g: values + layout
DUMPFILE=$OUT/gpack.bin $S Gpack                                  # g17|g21|g25|g22 bytes
G=21 DUMPFILE=$OUT/k21.bin $S Kg $P                               # one register as the key
DUMPFILE=$OUT/kp.bin $S Kp $P                                     # the SGX545 key
$S P1 $P                                                          # a pa register as the ld/st base
```

- `Gn` (G=N): o0 = gN. The blit's new `--probe-dump-file` (run.sh
  `DUMPFILE=`) copies the target back and prints "probe layout: q/1024
  quads one value, d/1024 four values, b/64 8x8 blocks one value" and the
  first block. **The key**: four values in every quad (per instance) or one
  a quad but varying between quads, with a small range (the histogram).
  Compare with the SGX545 table; run each twice (g21 changed between runs).
- **Hardware (2026-12-17): a register offset is not added**: `st.a.d r6, r3, r5`
  stored at the base + 0 whatever r3 held, so Kg and Kp as written test nothing; the key
  must go into the base register (P1: a pa base, 4096/4096 right). The g sweep: g24 0-31
  with four values in every quad, g23 0-31 one a quad, g17 0-3 a quad, g40 = g17 x 4, g25
  0-3 the pixel in its quad; g21 (0x16-0x1f) and g22 (0-15) changed between runs; g0-16,
  g26-39, g41-44 read 0. The keyed spill below already folds the key into its base.
- `Kg`/`Kp`: each instance stores `0x8000 | key` at the page + its key
  (register offset, its unit only scales), loads it back. o0 = its own value
  on every pixel and as many page dwords as keys: no two instances in flight
  share the key, which is what a slot key needs. Values of other keys: they
  do. The largest key bounds the scratch (key x slot bytes).
- `P1`: a pa register as the base (the keyed spill's form): page dword 3 and
  o0 0xcafe0201.

**The keyed spill** (compiler and driver, to test after the probes):
- (2026-12-17) **The pixel secondary's state word must declare its data words.** A
  two-row secondary (one DOUTA row, the DOUTU row) with the size field (b27-31) left 0
  faulted in the PDS (requestor b13) at an address made from its second row, in the draw
  (mat4_fragment) and in the blit (`--probe-page-sa`); the one-row secondaries never did.
  The stock frames' state words carry the size at 4, 8 and 16 data words. The draw's and
  the load's secondaries and the blit's probe secondary now carry it
  (`sgx544_pixel_secondary_word`; `SGX_PDS_SEC_UNSIZED=1` restores the old word for A/B).
  The earlier "makes no difference at 12 data words" (sgx544-a31.md) may have been luck:
  data words whose condition field is 0 run as no-ops; the scratch address 0x3e800000
  doesn't. **To confirm on the tablet.**
- The 4-part key `SGX_SPILL_KEY=23:9,24:4,18:0,45:0` compiles mat4_fragment to 10
  temporaries + 18 pa (28) with 8 spilled dwords; the prologue builds the key in its two
  pa alone, no temporaries. The driver bounds the keys at (31 << shift) ORed + 1 (16384
  here) and refuses a draw whose keys x slot bytes pass the 2 MiB.
- (2026-12-17, tablet) mat4_fragment keyed: "spills 4 dwords ... 16 bytes a key", then not
  drawn: 12 temporaries + 18 pa past the 28-register window, the key's two pa uncounted.
  Fixed: once keyed, the spiller's budget is the window less the key's pa too, so it
  spills further. Unkeyed it drew and faulted at 0x00000000 (requestor b13, the PDS,
  BIF 0x000d2000), not a spill store (those fault as the DCU, b10). `SGX_DEBUG=draw` now
  prints each draw's pixel secondary (address, state word, every word, the sa values) and
  the scratch's address and size.
- `sgx_compile_options.spill_key_g[]`, `spill_key_shift[]`, `n_spill_key`
  (`SGX_SPILL_KEY="17:11,21:6,22:2,25:0"` in the driver, `SGXC_SPILL_KEY`
  in the PC tool): a fragment program that spills starts with
  `shl paS, gA, #(shiftA + log2 slot)`, for each further part
  `shl paS+1, gB, #(...)` and `or paS, paS, paS+1`, then
  `or paS, paS, sa<spill_sa>`; its spill words are `st.a.d`/`ld.a.d` from
  paS. paS is the first pa past the program's own (the window grows by two
  pa); the slot is the spill bytes rounded up to a power of two
  (`sgx_shader.spill_slot_bytes`). The OR is the add because the scratch is
  aligned to its size (`SGXWS_544_SPILL_ALIGN_BYTES` = the 2 MiB).
- Unset, the spill words address `sa<spill_sa>` in `l` mode as before
  (shared by every instance: right only with one in flight).
- The 18 spilling programs compiled with the SGX545 key agree with their
  unspilled forms in the simulator (18/18; g registers read 0 there).
- The 2 MiB buffer stays until Kg/Kp give the largest key: a key past
  2 MiB / slot bytes would address past the buffer (with the SGX545 key,
  13 bits, slots up to 256 bytes fit).

The first spilled-shader test becomes: `mat4_fragment` with `SGX_SPILL=1`
and `SGX_SPILL_KEY=` the key the probes find, `SGX_DEBUG=draw` (the
"spills N dwords ... bytes a key" line); without the key, the same to see
the shared slot's damage.

### Sixth round (2026-12-17): the stock `l` form, behind SGX_SPILL_MODE=l

usse2-isa.md, "Spilling and per-instance scratch" (spec side), says the
stock compiler's spills are `st.l.d`/`ld.l.d` whose offset operand is a
**register** holding `(S << 16) | byte offset`, S the per-instance slot
bytes (a multiple of 16), from a base the secondary update program moves
once per task by 64·S·(4·g45 + g17): eight regions of 64 slots, 512·S bytes
in all. Our A2g gave `l` an immediate offset and no S, which would explain
its shared address. Both forms are now in:

- **`SGX_SPILL_MODE=l`** (PC tool: `SGXC_SPILL_MODE=l`): the prologue builds
  pa_base = sa base | (g45 << (2 + log2 64S)) | (g17 << log2 64S), S rounded
  up to a power of two (at least 16) so the OR is the add; each spill word is
  `limm pa_base+1, #(S << 16 | 4·dword)` then `st.l.d`/`ld.l.d pa_base,
  pa_base+1, …` with moe. The driver sizes the scratch at 512·S
  (`spill_keys544` = 512). mat4_fragment: S = 32, 10 temporaries + 18 pa;
  the 18 programs agree with their unspilled forms in the simulator (18/18).
- **Default** stays the keyed `a` form (`SGX_SPILL_KEY`), until the tablet
  says which works.

Probes (window 12; the blit's new `--probe-page-align=BYTES` hands r6 the
page's first 8 KiB-aligned address, so the probe ORs the region in):

```
S=drm/tests/usse-probe/spill/run.sh
P="--probe-page-reg=6 --probe-page-align=8192 --probe-page-keep"
DUMP=1 $S L1 $P     # S = 16 in the offset register: o0 0 on all 4096 if each instance has its slot
DUMP=1 $S L0 $P     # A/B: S = 0 in the high half: the shared result expected
```

**Tablet (2026-12-17):** the sized secondary fixed the fault (R8 with
`--probe-page-sa=8`: 4096/4096); `mat4_fragment` **passes** with `SGX_SPILL=1
SGX_SPILL_MODE=l` and with `SGX_SPILL_KEY=23:9,24:4,18:0,45:0`, no faults. The two
logs were identical (S = 32 either way), so `SGX_DEBUG=draw` now prints the form ("l-mode,
S=…", "a-mode key g…", "shared") and the first spill word's disassembly. L1/L0 were
13 words, over the copy's slot; now 11 (no leading `limm o0`, the token g24 alone).

L1/L0: base r0 = page | g45 << 12 | g17 << 10 (64·16 = 1 KiB regions), r1
= S << 16, an `l` store of g23 << 5 | g24 and its load back; o0 = loaded xor
stored. The histogram's 0 count is the instances that read their own; the
page shows where the slots fell (16 bytes apart within a region if the
hardware indexes by S).

### Seventh round (2026-12-17): `l` confirmed; the default

Tablet: **L1 0 on 4096/4096** (the slots 16 bytes apart, every
64-slot region filled); L0 (S = 0) 1380/4096, one dword a region. The 18
spilling dEQP programs: **`l` form 18/18**, keyed `a` form 7/18, shared 1/18;
no faults. So the hardware indexes an `l` access's instance within its region
by the S in the offset register's high half, and 4 x g45 + g17 picks the
region (**hardware**).

Now:
- **Spilling is on by default** for fragment programs (`SGX_SPILL=0` turns it
  off; a program past its window is then refused as before), in the `l` form
  only: the prologue's base, a `limm` of `S << 16 | offset` before each
  `st.l.d`/`ld.l.d`, the scratch 512 x S.
- The keyed `a` form stays as a debug option only (`SGX_SPILL_MODE=a` with
  `SGX_SPILL_KEY`); the shared form is gone for fragment programs.
- **Vertex programs don't spill**: their window is 64 registers (the survey
  found no vertex program past it), and the vertex task has no scratch base
  wiring; the compiler's shared form would be the only one there.

On the PC after this round:
- A spilling program's base and offset pa sit past its inputs at the window's
  top. One program with 20 pa of inputs
  (`matrix_combine.float_ivec3_bvec3_vec4_ivec2_float_vec2_to_mat4_fragment`)
  spilled down to 8 temporaries and still went 2 registers past the window;
  the compiler now refuses it as before, and the native-integer
  window check counts the spill pa too (on the combined branch).
- **Native integers** (the combined branch, `sgxc -N`): of the GLES2 shader
  files' programs, 21 were refused for the pixel window; with spilling 20 fit
  and the one above is still refused. Integer division shaped like the
  operator tests' `div`, `div_assign_effect` and `div_assign_result` cases
  (int, ivec2-4, vector-scalar both ways, three precisions, vertex and
  fragment: 144 programs): 51 fragment programs were refused for the window,
  **all 51 fit with spilling**; no vertex program was refused.
- Simulator (`usse_sim.py --compare`, 5 random runs each, against the same
  program compiled with the window checks off): the 51 division programs and
  the 20 survey programs all agree.
- `sgx2_compiler_test`'s pressure tests look for the `l` form (the prologue's
  `shl pa`, `st.l.d pa`, a power-of-two slot of at least 16 bytes).

### Eighth round (2026-12-17): the spill pair moves from pa to temporaries

Tablet (`cmb3`, native integers): 6 spilling programs hung the GPU on
their first job (`job timed out`, done word 0 for 1), 3 passed.
- **Hang:** `matrix_subscript.mat3_dynamic_write_{static_read, static_loop_read,
  dynamic_loop_read}`, `nested_tricky_dataflow_1`, `div.mediump_ivec3_int`,
  `div_assign_result.highp_ivec3_int` (all `_fragment`).
- **Pass:** `div.lowp_int_ivec2`, `div_assign_result.lowp_ivec4_int`,
  `div.highp_ivec4`.

Every program summed to the full 28-register window. Spill size, branches and loops
don't separate the two groups.

What does separate them is the iteration:
- Every hanging program iterates **one set** of 4 registers. That is one DOUTI,
  and its pixel control word lacks the two-DOUTI bits (b22, b24, b25). Its spill
  pair sat at pa4-pa5, just past the iterated registers.
- Every passing program, here and on the float path (12 and 16 iterated
  registers), iterates **two or more** sets.

The window facts ("The pixel window past 16" in sgx544-a31.md) put pa0 at the
window less two, so pa2 and up are already past the window's top. Iterated
registers there read back right, so the hardware must back them with storage it
sizes from the iteration. A pa past what the PDS iterates has no such backing.
With one DOUTI, a write there probably reaches registers another task owns.
**probable**: it fits all 9 programs plus the float-path passes, but no probe has
isolated it.

The fix (`spillpa`):
- The base and offset are now the window's two top temporaries, r(n - 2) and
  r(n - 1), placed after the allocator's. They sit below pa0 inside the window,
  where every register holds its value (the window probes).
- The window budget keeps two temporaries for them, so the window's total is
  unchanged: the pa count is back to the inputs, and the temporaries go up by two.
- The pair is its own register kind in the compiler (S2_SPILL). The sample
  layout pass, which renumbers pa operands, no longer touches it.
- A new test, `sgx2_spill_test.one_douti_keeps_the_pair_out_of_pa`, compiles one
  vec4 varying under pressure. It checks that the pa count stays 4, that no pa4
  or pa5 is named, and that the pair is the top two temporaries.

### Ninth round (2026-12-17): the pair in temporaries; still a hang

Tablet: the pair moved as planned (`st.l.d r22, r23` in the six), but the
six still hang, now 24 temporaries + 4 pa (one DOUTI). The three controls pass at
22 + 6 and 20 + 8. So the pair's place was not the cause. Left: one DOUTI, or more
than 22 temporaries.

On the PC no program of the GLES2 shader files goes past 20 temporaries without
spilling (native integers; 18 on the float path), so a window of 24 temporaries
has only ever run with spilling.

Two A/B knobs for a spilling fragment program (driver env, compiler options):
- `SGX_SPILL_MIN_PA=N` (`spill_min_pa`): pads its pa to N with a second iteration
  of its last set, a DOUTI the program never reads. The window keeps 28, so the
  temporaries drop by the padding (24 + 4 becomes 22 + 6).
- `SGX_SPILL_MAX_TEMPS=N` (`spill_max_temps`): it spills until its temporaries,
  the pair included, are at most N (24 + 4 becomes 22 + 4, one DOUTI).

Both leave non-spilling programs alone.

### Tenth round (2026-12-17): one iterated set is the trigger

Tablet A/B, on `mat3_dynamic_write_static_read` (M) and
`nested_tricky_dataflow_1` (N):

| run | temps / pa | sets (DOUTIs) | M | N |
|---|---|---|---|---|
| baseline | 24 / 4 | 1 | hang | hang |
| `SGX_SPILL_MIN_PA=6` | 22 / 6 | 2 | pass (1.7 s) | pass (0.46 s) |
| `SGX_SPILL_MAX_TEMPS=22` | 22 / 4 | 1 | hang | hang |

**A spilling pixel program with one iterated set hangs the GPU on its first job; the
same program with a second iteration (a pair it never reads) runs.** **hardware**
(two programs, three runs each, plus the three two-set controls). The temporaries
count and where the spill pair sits are not it (the Ninth round's moved pair, and
MAX_TEMPS=22, still hang).

The cause is **unknown**. What it fits, **guessed**: an `l` access's instance slot
comes from the hardware (the region from 4 x g45 + g17 in our base, the instance
within the region from the S in the offset's high half: "Seventh round"), so the
hardware numbers pixel instances for `l` accesses itself. If that numbering, or the
instance's local-memory allocation, depends on the task's iteration setup (the pixel
control word's two-DOUTI bits b22/b24/b25, set only with two or more DOUTIs), a
one-DOUTI task would get no valid slot and the store or load would never complete:
a hang, not a fault, as seen. Nothing here tests that reading.

The stock compiler: our clean-room material doesn't say whether any of its spilling
shaders iterate one set. The u1 `vld_tmp`/`vst_tmp` words in usse2-isa.md show the
scratch base made in a secondary program, not the iterations. **open** (a question
for the spec side).

Now the default: a spilling fragment program of plain iterations (no samples, no
dependent reads) with one set gets a second iteration of the same set into the next
pair (`spill_pad_one_set`, set by the driver). The window budget counts the pair, so
the temporaries drop by two. `SGX_SPILL_MIN_PA=0` turns the padding off and
`SGX_SPILL_MIN_PA=N` pads to N instead; `SGX_SPILL_MAX_TEMPS` stays an A/B knob.
Open: a spilling program with no iteration at all, or one whose only DOUTI is a
sample, is not padded and untested.

### Eleventh round (2026-12-17): the pixel control word's window bits, and a window of 96

Tablet runs (with `SGX_FS_PCTL_OR` on the driver of the time), M and N
unpadded (`SGX_SPILL_MIN_PA=0`: 24 temporaries, 4 pa, one DOUTI, a window of 28):

| `SGX_FS_PCTL_OR` | bits added | M | N |
|---|---|---|---|
| `0x03400000` | b22 b24 b25 | pass | pass |
| `0x01400000` | b22 b24 | pass | pass |

**The hang was the pixel control word's bits below the window field, not the DOUTI
count.** **hardware** (two programs, no time-outs). The same register-window round
showed the field is b27-31 (a window of 72 ran with the stock's b22 and b13-15, and
hung with our b13-16 alone): those bits go with the window's size, and a two-DOUTI
word happened to carry two of them.

So on `bigwin`:

- the winsys builds the bits from a table by window (`sgx_frame544.c`,
  `sgx544_pctl_window_rows`): the stock's words at 24, 40, 56 and 72, our own to 20,
  and the nearest captured window's elsewhere, marked provisional
  (`SGX_DEBUG=draw` prints each draw's window and word, and says so);
- the compiler's pixel window is `sgx_compile_options.pixel_window_regs`, 96 by
  default (the field's 24 fours, the stock's limit); a program spills only past it.
  `SGX_FS_WINDOW_MAX=N` sets a smaller one (28 for the old behavior);
- `spill_pad_one_set` is off by default; `SGX_SPILL_PAD_ONE_SET=1` turns it back on.
  `SGX_SPILL_MIN_PA` and `SGX_SPILL_MAX_TEMPS` stay A/B knobs, and `SGX_FS_PCTL_OR`
  stays to try bits before they go in the table.

With the window at 96 none of the dEQP programs that spilled at 28 spills any more (a
PC compile through the driver's pipeline, `sgx_pcrepro`): M and N take 26
temporaries (windows of 32), the integer divisions 24 to 46 (32 to 56), the matrix
conversions 14 to 20 with 16 pa (32 to 36). The scheduler's search still aims for a
window of 28 (`S2_SCHED_WINDOW_REGS`), so a program that fitted 28 before keeps its
words; only those past it take a larger window. **open**: the provisional windows (28,
32-36, 44-52, 60-68, 76-96) on hardware, and whether one DOUTI at 28 runs with b24
alone (the stock's 24) or needs b22 as well.

Later the same day (the `bigwin` check lists): the 37-case list and the
12-case b25 confirm list ran with no time-outs once b25 was dropped past 28 (sgx544-a31.md,
"b25 past 28"); windows 32, 36, 40, 44, 52 and 56 ran. And the window-28 word is not a
spilling matter: `random.all_features.fragment.74`, a one-DOUTI program with a secondary
and no spilling, hung with the old 0x3803e000 and passes (0.40 s) with the table's
0x3903e000 (b24). **hardware**. So every one-DOUTI program at a window of 28 needed b24.

## Group B: calibration

| probe | body | measures |
|---|---|---|
| B0 | empty body (the loop alone) | the loop's own cost per trip: the baseline every other timing subtracts |
| B1 | 8 independent `fmul r0..r6` words | one ALU word's issue cost: `(t_B1 - t_B0) / 8` |
| B2 | 8 dependent `fmul r0, r0, r0` words | whether a dependent chain costs more than independent words (no read-after-write hazard is documented, so expected equal to B1) |

B1 gives `pipes` in the cycles formula: with an issue cost of one clock per
word, `pipes = pixels * iterations * 8 / ((t_B1 - t_B0) * f_core)`.

## Group C: load and store latency

All with `--probe-page-sa=8`, the loaded slots written once before the loop.

| probe | body | measures |
|---|---|---|
| C1 | `ld.l.d r1, sa8, #0; wdf; fadd r2, r2, r1` | 1-dword load latency, exposed: `(t_C1 - t_B0)` less one ALU word |
| C4 | `ld.l.d r0, sa8, #0 [rpt=4]; wdf; fadd r5, r5, r3` | 4-dword load |
| C16 | `ld.l.d r0, sa8, #0 [rpt=16]` at window 20 (r0-r15), `wdf`, one `fadd` | 16-dword load: whether latency grows with the repeat |
| CS1 | `st.l.d sa8, #0, r1` | store issue cost (no wait) |
| CS16 | `st.l.d sa8, #0, r0 [rpt=16]` (window 20) | 16-dword store |
| CS1W | `st.l.d sa8, #0, r1; wdf` | whether a `wdf` waits for a store at all (equal to CS1 if not) |
| CD | `ld.l.d r1, sa8, #0 [drc=0]; wdf [drc=0]; ld.l.d r2, sa8, #1 [drc=1]; wdf [drc=1]` against **CO**: `ld.l.d r1 ... [drc=0]; ld.l.d r2 ... [drc=1]; wdf [drc=0]; wdf [drc=1]` | **DRC overlap**: CO about half of CD's load time means the two channels overlap |
| CA | C1 with the slot address the same for all instances (`a` mode, fixed address) against C1 (per-instance `l` slots) | whether a shared, cached word is faster than per-instance slots |

Expected outputs: each probe's o0 is the loaded value or the sum it computes
(the K = 1 check run). For the timings the expected form is a latency in tens to
hundreds of clocks for C1 (that is why the `wdf` exists); C16 should cost no
more than C1 plus 15 issue clocks if the memory interface streams.

## Group D: how much independent work hides a load

| probe | body | measures |
|---|---|---|
| D_n, n = 0, 2, 4, 8, 16, 32, 64 | `ld.l.d r1, sa8, #0; ` *n* independent `fmul r2..r6` words `; wdf; fadd r0, r0, r1` | the exposed wait after *n* words: `t(D_n) - t(B0) - n * issue` |

Plotted against *n*, the exposed wait falls to zero at *n* about `L(1)` /
issue cost if a single instance hides its own load. If it reaches zero far
earlier, other instances already hide it (occupancy), and the early-reload
work of phase 3 matters less than the register it ties up. This curve is the
number the scheduler's latency weight comes from.

## Group E: occupancy (the window's effect)

The same shader at windows 12, 16, 20, 24 and 28 (the blit's `-m 1=` sets the
pixel control word's window field b27-29: 0x1801e000, 0x2001e000, 0x2801e000,
0x3001e000, 0x3801e000; sgx544-a31.md "The pixel window past 16" used exactly
these words). The program touches only r0-r7, so it runs the same at every
window; only the window differs.

| probe | body | measures |
|---|---|---|
| E_alu(w) | B1's body at window w | whether pure ALU throughput depends on the window (expected: no) |
| E_ld(w) | C1's body at window w | whether a load's exposed latency shrinks with a smaller window (more instances to switch to) |
| E_d8(w) | D_8's body at window w | the same with some hiding in the instance |

Expected outputs: o0 as in B1, C1, D_8. The result is three curves of time
against window size; their shape (flat, steps, smooth) picks the cost model's
occupancy rule (section 5).

## Running order and safety

1. A1-A6 first, each once; stop at the first that faults or times out and
   report it (a fault here is a page fault through the probe page's base: the
   base register or the size field is wrong, not the GPU).
2. B0-B2, then C, D, E with `--probe-target=512 --probe-reps=50` and the
   `gputime` module (the `probe gpu` lines are the measurement; wall time
   only as a cross-check), two runs each on different boots to see the
   spread.
3. Battery and the usual tablet rules apply; nothing here writes NAND.

---

## Status

- **Phase 1** (this document and the plan): written.
- **Phase 1b tools** (2026-12-17): the blit's `--probe-page-sa`, `--probe-reps`
  (wall time and the GPU timer's per-job deltas), `--probe-target` and
  `--probe-times`; group A's probe files and `run.sh` in
  `drm/tests/usse-probe/spill/`. Built and checked on the PC (options, the
  job-times parser on a sample ring); not yet run on the tablet.
- **Phase 2** (2026-12-16): done, on the PC.
  - `tools/usc/usse_sim.py` (the native-int branch's USSE2 simulator) models
    `ld`, `st` and `wdf` with the two channels and poisoned registers;
    `--self-test` checks the model (a missing `wdf`, one on the other channel,
    a write over a pending load, a load left pending: all fail), `--compare`
    runs a spilled program and the unspilled one on the same random inputs.
  - `sgx2_compile.c`: `struct s2_live` and `s2_live_build()` (every touch of a
    pair with its kind and loop depth, next use, last use),
    `sgx2_liveness_selftest()`; `s2_window_budget()` (the window exactly as
    the winsys checks it); `s2_spill()`: Belady choice weighted by loop depth,
    spill everywhere, reloads into new vregs placed anywhere, `ld` then `wdf`
    right before the group, `st` right after a write; groups keep an internal
    register's run and a nosched word with its successor whole.
    `sgx_compile_options.spill` turns it on (off by default: no scratch buffer
    in the driver yet); `sgx_shader.spill_dwords` and `spill_sa` report it.
  - Tests: `sgx2_compiler_test` passes all 78 (every golden unchanged; new:
    the liveness self-test, shaders of about 30, 40 and 60 temporaries that
    spill into the window with every load waited on before use, the same
    shader over the window without the option, a fitting shader's words the
    same with the option on). `meson test --suite sgx`: 14 of 14.
  - dEQP compile survey (the GLES2 shader test files, `sgxc -2`, with the
    window checked as the winsys does): 1633 of 1664 valid cases fit before,
    **1651 with spilling** (the 18 more are every case over the window: the
    `mat4` conversions and `functions.datatypes.mat4_*`, all fragment programs
    with 16 or more iterated registers). Of the 3781 programs compiled, the
    only 18 whose words changed are those 18 over-window fragment programs;
    every program that fit before has identical words. In the simulator the
    18 spilled programs agree with their unspilled versions on random inputs,
    and the native-int work's dEQP harness gives the same verdict with and
    without spilling (14 of the 18 pass; the other four fail the same way
    unspilled, from that harness, not from spilling).
  - The `operator.selection.*_ivec4` cases fit without spilling on this
    branch (16 temporaries and 12 pa registers); they go over the window
    only with the native-integer selection, which is on another branch.
- **Phase 3, next:**
  - liveness by blocks (data flow over the labels and branches), a full
    write told from a one-lane one (no reload before it);
  - reloads shared by neighboring use groups while a pair stays free;
    slot reuse by an interval scan over the spilled values' memory lifetimes;
  - latency scheduling: spill code inserted before the regpress scheduler
    runs, as nodes with `ld` to `wdf` to use edges, the `ld` hoisted as far as
    the budget allows with independent words under it, reload groups
    alternating DRC 0 and 1 with one `wdf` per group (two register sets in
    flight and in use), stores right after their definitions; the store to
    load distance rule until probe A4;
  - the backend cost estimate (`sgxc -2` prints issue, exposed wait and total
    cycles from `usse2.cost` plus the measured latencies) to compare
    strategies on the survey's spilling programs.
- **Phase 4:** rematerialization (constants, uniforms, `pa` copies, one-word
  functions of them) before any spill; conversion chains emitted channel by
  channel.
- **Phase 5 and the driver:** after the tablet runs of the plan: the scratch
  buffer and its base in `spill_sa` (group A decides `l` or `a` mode and the
  size rule), then the occupancy-aware target budget (group E).
