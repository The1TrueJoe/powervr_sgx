# The Mesa driver's layout

**Status: the plan for v0.4.0, partly done.** Its decisions are made. Steps 1 to 6 and
10 have landed: the core table, the compiler's backends and the two checks are in the
tree. Steps 7 to 9 wait on the SGX530's open pull requests ([The steps](#the-steps)).
"Where it stands" below is the survey the plan started from; how to add a core to today's
tree is [porting/new-core.md](porting/new-core.md).

The Mesa side of the stack (`mesa/src/`) serves four cores and two shader instruction sets.
This page says where each piece of it lives, how a new core plugs in, how a core's code is
gated, and the order in which the driver gets there without changing what the SGX545 runs.

## Where it stands

- **One core table, already.** `mesa/src/sgx/common/sgx_core.c` describes each core:
  limits, features, the hangs it needs steered around. No code tests a core's id.
- **One flag doing many jobs.** `sgx_core.host_tiled` means "frames are binned on the CPU".
  It is checked about 120 times in shared code. The winsys checks (28) mostly mean just
  that. Most of the gallium driver's (48 in `sgx_program.c`, 17 in `sgx_texture.c`) use it
  to mean "the SGX530's smaller, older path": no native integers, no volume or array
  textures, shadow compares in the shader, fewer unrolled loop trips, no instance slots.
- **The same in the compiler.** `sgx_compile_options.sgx530` (about 25 uses in `sgx_nir.c`
  and `sgx_compile.c`) stands for at least six separate instruction-set differences: no `fsin`
  or `fsqrt`, no three-source min/max, `h21` as a repeat count, `src0`'s abs bit read as a
  negate, and no F16, C10, efo or fdual.
- **No place for a second instruction set.** The USSE1 backend is the whole compiler
  directory. The USSE2 instruction description (`sgx2.xml`, `sgx2_*`) is in, but a USSE2
  backend (#561) has nowhere to go that isn't the SGX545's files.
- **Big shared files.** `sgx_compile.c` (9,000 lines), `sgx_program.c` (8,900) and
  `sgx_draw.c` (4,900) are where everyone works, whichever core they care about.

## The rules

1. **Mirror Mesa's tree.** `mesa/src/` is an overlay copied into a Mesa release
   (`mesa/build.sh`). Its top directories stay `src/sgx/`, `src/gallium/drivers/sgx/` and
   `src/gallium/winsys/sgx/`, so the Mesa patches that hook them in (0001, 0006) don't
   change, and the upstream placement stays open (COMPILER-UPSTREAM.md, section 5).
2. **No code tests which core it runs on.** Code reads a named property of the core from
   the table. Only the table knows names and ids.
3. **A property says what the hardware does,** not which core has it: `tex_volume`, never
   `is_530`. A new property defaults to the SGX545's behavior, so adding one changes no
   other core.
4. **Code for one instruction set lives in that instruction set's directory.** Code for
   one core lives in files named for that core. Everything else is shared code, under the
   shared-code rule in [CORES.md](CORES.md#the-shared-code-rule).

## How other Mesa drivers do it

From Mesa 26.2.5, the release we build against:

| Driver | Several ISAs | Per-core facts | Per-generation code | Testing without the GPU |
|---|---|---|---|---|
| freedreno | `ir2/` (a2xx) and `ir3/` (a3xx on), separate compilers | `common/freedreno_devices.py`, generated into a device-info table | `gallium/drivers/freedreno/a2xx/` to `a6xx/`, each with its own context and state code | `drm-shim/` |
| panfrost | `compiler/midgard/` and `compiler/bifrost/` beside shared NIR passes | the GPU id and its properties in `lib/` | per-architecture `genxml/`, files compiled once per architecture | `drm-shim/` |
| imagination | `pco/` (the new compiler) | `common/device_info/<core>.h`, one header per core, read through `PVR_HAS_FEATURE` and `PVR_HAS_QUIRK` | `csbgen/rogue/` and `csbgen/volcanic/` per family; `vulkan/pvr_arch_*.c` compiled once per architecture | `drm-shim/pvr_noop.c` |
| etnaviv | one ISA, `isa/` | `hwdb/`: feature bits per core | none: feature bits only | `drm-shim/` |

What we take: a backend per instruction set beside a shared front end (panfrost,
freedreno), one file per core in the table (imagination), properties instead of core
checks (etnaviv, imagination), and a drm-shim so CI runs the real driver with no GPU
(all of them).

What we leave: compiling the same files once per architecture (panfrost's and
imagination's per-arch builds). Our cores share one state-word family and differ in a few
dozen properties, not in register layouts. Building every file twice would double build
time and hide differences behind macros. A core with a state-word family of its own would
be the time to revisit this.

## The target layout

```
mesa/src/
  sgx/
    common/
      sgx_core.h          struct sgx_core: identity, tier, limits, features, quirks
      sgx_core.c          the lookup, and the list of cores
      cores/
        sgx545.h          one entry per core, owned by that core
        sgx530.h
        sgx535.h          (when it lands)
        sgx544.h          (when it lands)
    isa/                  unchanged: sgx.xml (USSE1), sgx2.xml and sgx2_* (USSE2)
    pds/                  unchanged: PDS programs
    csbgen/               unchanged: state words (a second family gets csbgen/<family>/)
    compiler/
      sgx_compiler.h      the one API the gallium driver calls, unchanged
      sgx_compiler.c      picks the backend from the core's ISA
      sgx_backend.h       the backend interface
      sgx_nir.c           the shared front end: I/O, uniforms, varyings, lowering
      sgx_nir_gs.c        shared: geometry shaders as a vertex-program pass
      sgx_vary_sum.c      shared
      sgx_priv.h          the compile context
      usse1/              the USSE1 backend (SGX530, SGX535, SGX545)
        sgx_compile.c     selection, register allocation, scheduling, encoding
        sgx_program.c     vertex and fragment epilogues, PDS programs
        sgx_forms.[ch]
        sgx_fixed.[ch], sgx_fixed_words.h
        tests/
      usse2/              the USSE2 backend (SGX543, SGX544, SGX554): #561
        README.md
        meson.build
        sgx_usse2_compile.c   the entry: the shared driver with opts->usse2 set
        sgx2_compile.c    selection, scheduling, register pairs, encoding (#610)
        sgx2_hoist.c      uniform-only expressions worked out once a draw
        tests/
    drm-shim/             new: powervr_sgx answered from memory, for CI
  gallium/
    drivers/sgx/          shared gallium code, plus files named for a core
                          (sgx_draw530.c) where a core needs its own
    winsys/sgx/drm/       shared winsys, plus sgx_frame530.c
```

The ISA directory stays where it is. `mesa/src/sgx/isa/sgx.xml` is read by the
microkernel build, the kernel's tools, `tools/isa` and three workflows, and its two
instruction sets are already apart by name.

The USSE1 files keep their names when they move into `usse1/`. Their history, the docs
that cite them and the open pull requests that touch them all follow a plain rename.
New files in `usse2/` are named as its author likes; `sgx2_*` and `*usse2*` already get
the SGX544's label and owner.

## The core table

`struct sgx_core` keeps one flat set of fields, grouped and commented as today, with these
changes:

- **One header per core** in `common/cores/`. `sgx_core.c` includes them and keeps the
  list. A core's file is named for it, so `CODEOWNERS` and the labeler need no new lines.
- **`tier`:** supported, experimental or bring-up, the same tiers as CORES.md.
- **`sgx_core_by_name()`,** for the drm-shim and the offline compiler, which pick a core by
  name (`SGX_CORE=sgx530`) instead of reading it from a kernel.
- **`host_tiled` keeps one meaning:** the frame model. Every other check of it becomes the
  property it stands for. The exact list comes out of the audit in step 6. Expected:

| What the check stands for | Property | SGX545 | SGX530 |
|---|---|---|---|
| frames binned on the CPU, run as 3D-only transfers | `host_tiled` | no | yes |
| native integers, GLSL 1.30 and up | `native_int` | yes | no |
| volume textures; array textures | `tex_volume`, `tex_array` | yes | no |
| shadow compares done by the texture unit | `tex_shadow_compare` | yes | no |
| the PBE stores B, G, R, A bytes only (RGBA8 textures kept swapped) | `pbe_bgra_only` | no | yes |
| the PBE writes rows only, never twiddled | `pbe_rows_only` | no | yes |
| depth in the ZLS buffer as 16x16 Morton tiles, sampled in place | `zls_morton` | yes | no |
| a twiddled level's tiles in Morton order inside each square | `twiddle_square_morton` | no | yes |
| the later texture layouts not yet verified on this core: it keeps the ones it was brought up on | `tex_old_layouts` | no | yes |
| instance slots: per-group loop exits, instance id | `instance_slots` | yes | no |
| the larger varying sets | `big_varyings` | yes | no |
| loop trips NIR unrolls | `max_unroll` | 16 | 8 |
| render targets kept in the context's cache (memory) | `max_rts` | 32 | 8 |

- **The compiler's `sgx530` flag** is gone (step 4): the compiler reads the core
  through the options (`opts->core`, NULL meaning the SGX545). The properties are
  `fsin`, `fsqrt`, `fminmax3`, `fdual`, `pds_sample_3d` and `deriv_samples`, beside the
  existing `f16`, `c10` and `efo_coissue`, and the quirks `src0_abs_negates`,
  `rpt_steps_all` (the repeat count in `h21`), `vol_lod_no_const` and
  `exp2_flat_near_one`.

## The compiler

The gallium driver keeps calling `sgx_compile()` and `sgx_nir_options()`. Both pick a
backend from the core's instruction set:

```c
struct sgx_backend {
   const char *name;
   int (*compile)(nir_shader *s, const struct sgx_compile_options *opts,
                  const struct sgx_varyings *vary, struct sgx_shader *out);
};
```

The interface starts with the one hook the USSE1 backend needs to be called through.
NIR options and the fixed programs join it when a USSE2 core needs them to differ.

- **The output stays shared.** `struct sgx_shader` (code, constants, iterations, samples,
  register counts) is what the driver consumes from either backend. A field only one
  instruction set needs says so in its comment.
- **The front end stays shared.** I/O, uniforms, varying assignment and the lowering
  stay in `sgx_nir.c` and `sgx_priv.h`. The USSE1 backend runs them today. The parts a
  USSE2 backend needs move into shared functions in a pull request of their own, once
  #561 shows which they are; the rest moves into `usse1/`.
- **The fixed programs are per instruction set.** They are USSE1 assembly today, so they
  moved with the backend, and a USSE2 core brings its own.
- **The USSE2 backend.** `usse2/` holds the SGX544 backend from #610 (`sgx2_compile.c`,
  `sgx2_hoist.c` and their tests) and its entry, `sgx_usse2_compile.c`. For now it
  shares the USSE1 compile driver and `sgx_lower()`, with `opts->usse2` set: the
  lowered NIR goes to `sgx2_compile_lowered()`. `sgx_compile()` picks it for
  `opts->usse2` or a core whose `usse` is `SGX_USSE2`. It is built in every
  configuration, so CI catches a shared change that breaks it.

## The gallium driver and the winsys

- **Shared files stay where they are.** Files for one core keep the core's name
  (`sgx_draw530.c`, `sgx_frame530.c`).
- **One entry point per frame model.** The host-tiled path is reached today through a
  branch in `draw_vbo` and checks spread through the files. It becomes a set of draw
  functions chosen once at context creation from `host_tiled`, the way freedreno sets up a
  generation's context functions.
- **No per-generation directories yet.** There is one state-word family and one other
  frame model. A core with its own state words gets `gallium/drivers/sgx/<family>/` and
  `sgx/csbgen/<family>/` then.
- **`sgx_program.c` builds no instructions.** Whatever in it encodes USSE moves behind the
  backend. Shader keys, variants and the NIR passes before the compiler stay.

## The gate

1. **The kernel.** A core that isn't supported is behind a module option and, where it adds
   a PCI ID or device tree match, a Kconfig option that defaults to `n`
   ([CORES.md](CORES.md#what-the-tiers-mean)). Mesa never sees a core the user didn't ask
   for.
2. **The table's tier.** A supported core runs. An experimental core runs and logs once
   that its support is experimental. A bring-up core is refused unless `SGX_DEBUG=bringup`
   is set, because its kernel entry may do no more than identify it.
3. **The build.** Every backend is always built. A backend is reached only through a core
   entry that names its instruction set, and a new entry starts as bring-up.
4. **`SGX_CORE=<name>`** picks the core for the drm-shim and the offline compiler. The
   driver on real hardware ignores it: the kernel says which core it is.

**Decided:** experimental cores need no opt-in in Mesa. The kernel already required one,
and a second one would only get in testers' way.

## Proving a move changes nothing

Each step below must leave the SGX545's output byte for byte the same, and the SGX530's
too unless the step says otherwise. Two CI checks compare a pull request with its base
on `dev`:

1. **`shader-diff`, at the compiler.** `sgxc` compiles a fixed corpus: the 552 GLSL ES 1.00
   shaders in `tools/isa/corpus/`, the gl4es shaders in `tools/usc/tests/gl4es/` and the
   glamor corpus. It does so for each core and option set: the SGX545 plain, with `-p`
   (F16), as the driver compiles (`-D -F -L`) and as the driver with F16 (`-p -D -H -J -P`),
   and the SGX530 plain and as the driver. Every program's words are compared. Any
   difference fails the check unless the pull request carries a `shader-change` label and
   gives before-and-after counts (`tools/usc/count.py`). The corpus has no integer or GL3
   programs, which the compiler's own tests cover (147 tests that decode every word). A
   GLSL 1.30 corpus is a follow-up. This needs `sgxc` to take a core (`-C sgx530`).
2. **`driver-diff`, through the gallium driver.** A drm-shim for powervr_sgx
   ([mesa/src/sgx/drm-shim](../mesa/src/sgx/drm-shim/README.md), after Mesa's
   `src/imagination/drm-shim/`) answers the uAPI from plain memory and signals every job
   at once. CI runs the EGL and GLES programs of
   [mesa/tests/driver-diff/programs.txt](../mesa/tests/driver-diff/programs.txt) under EGL
   surfaceless, as the SGX545 and as the SGX530 (`SGX_CORE`), with `SGX_DUMP_CODE` and
   the shim's `SGX_DUMP_JOBS` (every job's command, extensions and kicks, and a digest of
   every buffer its VM maps). Every program's exit status and both dumps must be
   byte-identical, unless the pull request carries a `driver-change` label. Piglit's
   `shader_runner` over a committed list is a follow-up.

Then the hardware gate. Pure moves (renames, a function moved between files unchanged)
need only the CI checks. A step that changes how code decides, such as the per-core
property steps and the backend interface, also passes the SGX545 hardware gate from
CORES.md: zero real pass-to-fail against a same-boot baseline.

## Owners and labels

The globs in `.github/CODEOWNERS` and `.github/labeler.yml` already cover the new
per-core files: `common/cores/sgx545.h` matches `**/*sgx545*`, and `compiler/usse2/`
matches `**/*usse2*/**`, which labels it `core: sgx544`. Two blocks are added to
`CODEOWNERS`, so that a maintainer for each can be named later by editing one line:

```
# The USSE1 backend (SGX530, SGX535, SGX545): shared code
/mesa/src/sgx/compiler/usse1/       @The1TrueJoe
# The USSE2 backend (SGX543, SGX544, SGX554)
/mesa/src/sgx/compiler/usse2/       @The1TrueJoe
```

GitHub only honors an owner with write access, so a contributor is added to their
directory's line once they have it. `usse1/` stays `core: shared` in the labeler: three
cores run it, one of them supported.

**Decided:** the `isa: usse1` and `isa: usse2` labels exist, next to the core labels.

## How a new core plugs in

1. **Its entry.** Copy the closest core's header in `common/cores/`, tag each value
   **[HW]**, **[D]** or **[G]**, add it to the list in `sgx_core.c`, and start it as
   bring-up. [porting/mesa.md](porting/mesa.md) says how to establish each field.
2. **A USSE1 core** needs nothing else, unless it differs in a way that isn't a property
   yet. Then add the property, with the SGX545's behavior as its default, and use it.
3. **A USSE2 core** sets `usse = SGX_USSE2` and runs the USSE2 backend.
4. **A core with its own state words** brings `csbgen/<family>/` and its own gallium state
   files.
5. **Owners, labels and the matrix,** as [CORES.md](CORES.md#adding-a-core) says.
6. **CI:** add the core to `shader-diff`'s `CONFIGS` (`tools/usc/shader_diff.py`) and to
   `driver-diff`'s core loop (`mesa/tests/driver-diff/driver_diff.sh`), so both checks
   run it ([porting/new-core.md](porting/new-core.md#the-checks)).

## The steps

One pull request each, to `dev`, in this order. A step starts after the one before it
merges where they touch the same files.

| # | Step | Proof | Done |
|---|---|---|---|
| 1 | This page | n/a | [#603](https://github.com/The1TrueJoe/powervr_sgx/pull/603) |
| 2 | `shader-diff`: the corpus check, and `sgxc -C` | the check runs green against itself | [#606](https://github.com/The1TrueJoe/powervr_sgx/pull/606) |
| 3 | The core table: one header per core, `tier`, `sgx_core_by_name()` | `shader-diff` | [#609](https://github.com/The1TrueJoe/powervr_sgx/pull/609) |
| 4 | The compiler's `sgx530` flag into named properties | `shader-diff`, hardware gate | [#612](https://github.com/The1TrueJoe/powervr_sgx/pull/612) |
| 5 | The backend interface; USSE1 into `usse1/` (a commit of renames alone); the `usse2/` slot | `shader-diff`, hardware gate | [#616](https://github.com/The1TrueJoe/powervr_sgx/pull/616) |
| 6 | The drm-shim and `driver-diff` | the check runs green against itself | [#619](https://github.com/The1TrueJoe/powervr_sgx/pull/619) |
| 7 | `host_tiled` into named properties: textures, then shaders, then screen and context | `driver-diff`, hardware gate | |
| 8 | Draw functions per frame model | `driver-diff`, hardware gate | |
| 9 | The large files cut into topic files (`sgx_compile.c`, `sgx_program.c`, `sgx_draw.c`), each a move with no edits | both checks | |
| 10 | [porting/new-core.md](porting/new-core.md), [porting/mesa.md](porting/mesa.md), [porting/isa.md](porting/isa.md) and the directory READMEs, for today's tree; steps 7 to 9 update the pages they move | n/a | [#671](https://github.com/The1TrueJoe/powervr_sgx/pull/671) |

The USSE2 slot is ready after step 5. The compiler steps come before the drm-shim so that
the slot isn't waiting on it.

Steps 7 and 8 touch the files the open SGX530 pull requests touch. Each rename sits in a
commit of its own so git's rename detection carries other branches' changes across, and
those steps are scheduled with the maintainer around the SGX530 queue.
