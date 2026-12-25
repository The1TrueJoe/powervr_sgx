# The SGX shader compiler

NIR in, USSE code out. The compiler handles vertex and fragment programs for
every core, through a backend per instruction set: `usse1/` for the SGX530,
SGX535 and SGX545, `usse2/` for the SGX543, SGX544 and SGX554 (the SGX544's
backend, below). `sgx_compile()` picks the backend from the core's table entry
(`opts->core`), or USSE2 with `opts->usse2` set. Each backend fills
`struct sgx_shader` with everything the driver needs to run the program:
constants, PDS iterations, texture samples, branches, register counts.
[docs/MESA-LAYOUT.md](../../../../docs/MESA-LAYOUT.md) has the layout.

| file | what |
|---|---|
| `sgx_compiler.h` | the API: `sgx_compile()`, `struct sgx_compile_options`, `struct sgx_shader`, the varying-set assignment |
| `sgx_compiler.c` | `sgx_compile()`: the backend for the core's instruction set; `sgx_shader_free()` |
| `sgx_backend.h` | what a backend provides (`struct sgx_backend`) |
| `sgx_nir.c` | NIR lowering (`sgx_lower()`, shared by both backends for now): I/O and uniforms to the hardware's numbering, mediump to F16, integers and booleans to floats, the optimization loops |
| `sgx_nir_gs.c` | geometry shaders: the vertex-program pass that runs one, and the draw of its output |
| `sgx_vary_sum.c` | varying sums: a fragment program's sum of two varyings, written by the vertex program |
| `sgx_priv.h` | the USSE1 backend's IR (`sgx_ins`, `sgx_ref`, vregs), the compile context, and the USSE2 backend's entries |
| `usse1/sgx_compile.c` | instruction selection, the backend passes, register allocation, encoding; the compile driver both backends use for now |
| `usse1/sgx_program.c` | the finished program: flat code with branch offsets resolved, the block list, samples, the constant and iteration lists |
| `usse1/sgx_forms.c`, `usse1/sgx_forms.h` | the instruction forms the compiler emits, as `struct sgx_isa_instr` templates for the encoder |
| `usse1/sgx_fixed.c`, `usse1/sgx_fixed.h` | the fixed programs a frame needs besides the shaders (state emit, clear, pixel events, ...), as assembly text (`../isa` notation) |
| `usse1/sgx_fixed_words.h` | those programs' words, which a context loads; the compiler test keeps them equal to the text |
| `usse1/tests/sgx_compile_test.cpp` | end-to-end tests: shaders built with `nir_builder`, compiled, every word decoded |
| `usse2/sgx_usse2_compile.c` | the USSE2 backend's entry: the shared driver with `opts->usse2` set |
| `usse2/sgx2_compile.c` | the USSE2 backend: selection, scheduling, register pairs, encoding through `sgx2.xml` |
| `usse2/sgx2_hoist.c` | USSE2 pixel programs: uniform-only expressions taken out of the program, worked out once a draw (`sgx_hoist_eval()`) |
| `usse2/tests/sgx2_compile_test.cpp`, `usse2/tests/sgx2_operator_test.cpp` | the USSE2 backend's tests: each word disassembled and assembled back, the program text checked |

## The pipeline

1. **Lowering** (`sgx_nir.c`, `sgx_lower()`):
   - assigns I/O and uniform locations, from the caller's `sgx_layout` or the
     compiler's own numbering;
   - with `f16`, demotes mediump fragment arithmetic to F16 and narrows
     F16-free values;
   - runs the general optimization loop;
   - lowers integers and booleans to floats, the way GLSL ES 1.0 `int` and
     `bool` are computed;
   - leaves the shader out of SSA, with vectors in registers.
2. **Analysis**: finds the patterns that need one specific emission, each
   recorded before selection:
   - `find_efo`: vector-times-scalar sums, co-issued as efo;
   - `find_projected`: projected texture reads that the PDS iterates;
   - `find_discard`: the single discard comparison;
   - `find_c10`: lowp color expressions computed in C10;
   - `find_shadow_regs`: 16-bit registers that are only assembled, then read.
3. **Selection** (`emit_cf_list()`): one `sgx_ins` per USSE instruction over
   virtual registers. A vector op becomes one instruction with a repeat
   where its operands step together. F16 values are halves, two per
   register.
4. **Backend passes**, in order:
   - `merge_runs`: adjacent instructions become one repeat;
   - `fold_movs`: copies are folded into the instruction that wrote the value;
   - constants that don't fit in SA are loaded from memory;
   - `mark_helpers`: whatever feeds a derivative or a dependent sample's LOD
     runs on helper instances too (skipinv clear);
   - `efo_runs`: keeps efo runs free of deschedules.
5. **Register allocation** (`allocate()`): liveness, placement straight into
   PA and vertex output registers, then Mesa's `register_allocate` for the
   rest. Finally `drop_self_moves()` removes moves of a register to itself.
6. **Encoding** (`sgx_finish_program()`): each instruction is legalized
   (constants to `c<n>`, `limm` or literal slots), encoded, and checked
   against the co-issue hazards.

## Debug options

`SGX_COMPILER_DEBUG` takes a comma-separated list. Each flag turns off
one optimization, so a miscompile can be bisected without rebuilding.

| flag | turns off |
|---|---|
| `nopa` | allocating values straight into PA registers |
| `noout` | computing vertex outputs in their output registers |
| `nocoalesce` | repeats writing over the source they read |
| `nosplit` | splitting vector registers per component |
| `nofold` | folding copies into the defining instruction |
| `noselfmov` | dropping moves of a register to itself |
| `nolit32` | 32-bit literals from driver constant slots (uses `limm` instead) |
| `nonarrow16` | narrowing F16 arithmetic over converted values |
| `nomediump` | fragment mediump in F16 (fixed-function programs excepted) |
| `nominmax32` | F16 min/max/saturate of F32 values computed in F32 |
| `nocondmask` | selects reading a comparison's test mask |
| `nocsel1`, `nocsel32` | F16 select shortcuts |
| `nocoissue` | efo co-issue |
| `nof16const` | mediump uniforms loaded as F16 (loads F32 and converts) |
| `nof16iter` | F16 varying iteration |
| `nomaskbool` | or/and of comparisons kept as test masks (computes them as 1.0/0.0 floats instead) |
| `noiftest` | testing an if's comparison straight into the predicate (branches on its value instead) |
| `keepcoorditers` | dropping a sampled-only varying's plain iteration (keeps it) |
| `noefochain` | storing a chain's last lane with the next efo chain's first instruction (keeps each chain's `mov oN, i1`) |
| `nof16samples` | mediump texels returned as F16 by the sampler (unpacks RGBA8 instead) |
| `nophases` | splitting a discarding fragment program at its visibility feedback (one phase instead) |
| `flattenuniform` | ifs on a uniform condition flattened into selects (by default they stay branches) |
| `nointerleave` | each PDS-only sample placed after a plain iteration of another set, for the driver's DOUTI merge |
| `nodepf16` | F16 returns on dependent samples (when the driver sets `dep_f16_samples`) |
| `noprojalone` | dropping the plain iteration of a varying only projected (TXP) samples read |
| `noconstswap` | `1 * k - x` in F16 as `x * -1 + k` (no `limm` for src0) |
| `unrollexits` | keeping loops that can exit early as loops (unrolls them into select trees instead) |
| `noquadloops` | running a loop with a bound and a divergent break to its bound for the whole quad, so each pixel leaves at its own trip (keeps the break) |
| `noubocl` | clamping a uniform block load's register offset to the array it indexes, and marking such loads speculatable (an `if` around one then stays a branch, which follows one pixel of its quad) |
| `notexcolor` | writing a texel that is the color with byte moves (unpacks and repacks it instead) |
| `nopackedcolor` | a uniform color packed to BGRA8 by the driver (packs it in the shader instead) |

`loops` turns nothing off: it logs (`mesa_logi`) each loop with a divergent
break, the first bytes of its shader's source hash, and what the compiler made
of it. `MESA_LOG_FILE_AUTO=1` gives each process its own log file in `/tmp`.

`sgx_compile_options.verbose` prints the lowered NIR, the uniform layout and
the code words to stderr. The gallium driver sets it from its own debug
option.

## The USSE2 backend (SGX544)

`sgx_compile()` with `sgx_compile_options.usse2` set runs the same lowering
(`sgx_lower()`, with the USSE2 cases: sets in register pairs, the dependent
reads' wrap, the texture size and level reads) and then `usse2/sgx2_compile.c`
instead of the USSE backend. The facts it relies on are in
`docs/porting/cores/usse2-isa.md`. In order:

1. **Selection**: one `s2_ins` per USSE2 word over virtual registers, each a
   run of whole register pairs. Vector arithmetic uses the four-lane forms
   into the internal registers i0-i2 where a chain stays there; the rest is
   pair words. Texture reads are the PDS's plain samples or dependent `smp`
   words with their wait.
2. **Scheduling and copies**: words are ordered to keep fewer values live,
   copies are written where they are read, and the words over an internal
   register's life get their nosched bit, as a deschedule loses i0-i2.
3. **Allocation**: liveness by pair, then placement into r, pa (dead iterated
   registers too) and the outputs, within the task's register window.
4. **Encoding**: operands to registers, labels to branch offsets, the task's
   start word; a pixel program ends on its move to o0, or with a discard in
   the two-phase form.

`sgx2_compile_lowered()` compiles a program more than once when a choice is
not known to be better ahead (with and without the internal registers, other
layouts) and keeps the cheaper result (`sgx2_better()`).

A large pixel program's selections run on worker threads, beside each
other, and are taken in the order they would have been made in, so the
result is the same (`SGX_COMPILER_DEBUG2=serialtries`: one after another).
The scheduler remembers its order for the last few large programs, by a
hash of what it reads, so a program made again for other limm values (a
texture's state words) is not scheduled again
(`SGX_COMPILER_DEBUG2=noschedmemo`).

Behind options, for the driver to ask for:

- **Spilling** (`spill`): a program past its task's register window spills
  pairs to per-instance scratch memory (`docs/porting/sgx2-spilling.md`).
- **Blending** (`blend`, `struct sgx2_blend`): the blend equation, color
  mask and logic op as an epilogue of the pixel program, which reads the
  tile's color in o0.
- **Lowering passes** the driver calls before `sgx_compile()`:
  `sgx_lower_stipple_fs()` (polygon stipple), `sgx_lower_slices_fs()` (3D
  textures as slices in a 2D one) and `sgx_lower_npot_wrap()` (the LINEAR
  filter of a repeated or mirrored NPOT axis, which the SGX544's sampler gets
  wrong at the edge).

The USSE2 switches are in the same `SGX_COMPILER_DEBUG` list and in a
second list, `SGX_COMPILER_DEBUG2`; both tables, with a line on each flag,
are at the end of `sgx_compile.c`. Most turn one USSE2 optimization off, so
a program can be bisected on the hardware; a few turn a probe form on.

## Tests

`meson test --suite sgx` runs these tests and the ISA round-trip tests.
`usse1/tests/sgx_compile_test.cpp` builds each case with `nir_builder`
(selection, F16 and C10, textures, discard and phases, constants in memory,
helper instances, branches, and the SGX530's properties), compiles it and
decodes every word. `usse2/tests/` does the same for the USSE2 backend.

The `shader-diff` check compiles a fixed corpus for every core and option set
and compares the words with the base branch (`tools/usc/README.md`, "The
shader-diff check"). A new core gets a line in its `CONFIGS`
(`docs/porting/new-core.md`).
