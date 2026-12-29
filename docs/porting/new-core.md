# Adding an SGX core, end to end

This page is the checklist for bringing a new PowerVR SGX core into the tree, from the
first issue to a supported core. It says which files a core adds, in which order, how each
part is checked, how a core stays gated while it is young, and how hardware facts are
reported. The stage guides beside it ([kernel.md](kernel.md),
[microkernel.md](microkernel.md), [isa.md](isa.md), [state.md](state.md),
[mesa.md](mesa.md)) hold the method and the traps; this page ties them together.

A core is data plus the files named for it, never a fork. The SGX545 (supported) and the
SGX530 (experimental) are the worked examples throughout: when in doubt, copy what they
do.

## Before you start

1. **Open a "New SGX core" issue** with your hardware, its SoC, and what already runs on
   it (a vendor driver, a serial console, a way to boot a kernel from RAM).
2. **Read [CLEANROOM.md](../CLEANROOM.md).** It decides what you may read, what you may
   commit, and how every fact is tagged. The short version is at the end of this page.
3. **Work on `dev`, in small pull requests,** on branches named `core/<core>/<topic>`
   ([CONTRIBUTING.md](../../CONTRIBUTING.md)). A core can land a piece at a time: the
   kernel can identify it long before Mesa draws anything, as long as every piece is gated.

## What a core adds

Every row is a file named for the core, or one entry in a shared table. Nothing else in
shared code needs to change unless the core does something no existing property
describes.

| Part | What you add | Guide |
|---|---|---|
| The record | an entry in [docs/data/cores.json](../data/cores.json), then `python3 tools/cores/gen.py` | [The core's record](#the-cores-record) |
| Facts | a fact sheet, `docs/porting/cores/<core>.md` | [Reporting hardware facts](#reporting-hardware-facts) |
| Kernel | a `struct pvrsgx_core_family` (and a `pvrsgx_core_info` per part) in `drm/powervr_sgx/pvrsgx_core.c`; its bus glue; a Kconfig option and a module option to gate it | [kernel.md](kernel.md) |
| Microkernel | `ukernel/cores/<core>/core.usasm`, its golden `ukernel/golden/<core>.sha256`, and the firmware file `powervr_sgx/sgx<core>.usse` | [microkernel.md](microkernel.md) |
| Mesa | `mesa/src/sgx/common/cores/<core>.h`, listed in `sgx_core.c` | [mesa.md](mesa.md#adding-a-core) |
| Compiler | nothing for a USSE1 core but properties it lacks; the USSE2 backend for a USSE2 core | [The compiler, per instruction set](#the-compiler-per-instruction-set), [isa.md](isa.md) |
| CI | the core in the checks' core lists, and a workflow that builds the kernel module for its platform | [The checks](#the-checks) |
| Owners | its paths in `.github/labeler.yml` and `.github/CODEOWNERS` | [CORES.md](../CORES.md#adding-a-core) |

## The order

Each stage has a test that shows it's done. Prove one before starting the next: most of
the SGX545's worst days came from debugging a later stage on top of an unproven earlier
one. [README.md](README.md#the-order-that-works) has the full list; for a core it comes
down to this.

1. **Identify it.** Power the core and read its `CORE_ID` and `CORE_REVISION`
   ([kernel.md](kernel.md), stages 1 to 3). Write them in the fact sheet, with the date.
   Add the core to cores.json at tier `bring-up`.
2. **Boot the microkernel.** Write the core's `core.usasm`, build it, and get the GPU's
   processor answering a kick ([microkernel.md](microkernel.md), stages 1 to 3).
3. **A first frame.** One TA and 3D pass, or a 3D-only render if the TA won't finish yet
   ([first-output.md](first-output.md)), read back and compared.
4. **The kernel driver.** The core's table entry, gated, with the KUnit test updated and
   the evidence [kernel.md](kernel.md#what-a-new-cores-entry-needs-before-it-is-accepted)
   asks for.
5. **The instruction set.** Confirm the SGX545's encodings on a USSE1 core, or establish
   them on a USSE2 one ([isa.md](isa.md)).
6. **Mesa.** The core's entry, then the first clear, triangle, textures and compiler
   ([mesa.md](mesa.md)).
7. **Conformance, robustness, the desktop,** and up the tiers
   ([CORES.md](../CORES.md#moving-up-a-tier)).

Steps 1 to 5 can overlap between people: someone can work on the compiler from captures
while another boots the microkernel.

## The core's record

[docs/data/cores.json](../data/cores.json) is the one place a core is described for
people. The support matrix in [CORES.md](../CORES.md), the chip tables in
[CHIPS.md](../CHIPS.md), the project site and `powervr-sgx-detect` all read it. Add an
object to `cores`:

| Field | What to put |
|---|---|
| `id`, `name` | `sgx535`, `SGX535` |
| `tier` | `bring-up` to start (the tiers are defined at the top of the file) |
| `isa` | `USSE1` or `USSE2` |
| `firmware` | `["powervr_sgx/sgx<core>.usse"]`; a new core has no deprecated `_ukernel.bin` name |
| `kconfig`, `options` | the Kconfig options and the module option that turn it on, with what the option means for the user |
| `platforms`, `kernel`, `microkernel`, `mesa`, `gating`, `tests` | one short sentence each, as the matrix shows them; `pending` for what is not on `dev` yet |

Then run `python3 tools/cores/gen.py`, which rewrites the tables, and commit both. The
`cores-data` check fails if a table is stale, and runs `tools/detect/test_detect.py`
against the file. Name boards by their SoC ("an OMAP3630 board"), not by a product or a
nickname.

## The kernel side

[kernel.md](kernel.md) goes stage by stage. What a core adds:

- **The family and the part.** A `struct pvrsgx_core_family` holds what every part of the
  core shares (`core`, `core_id`, `regs`, `features`, `isa`, `num_dir_lists`, `va_bits`,
  `init_regs`); a `struct pvrsgx_core_info` holds one part (`core_rev`, `clock_hz`,
  `fw_name`). The table in [kernel.md](kernel.md#0-what-a-core-needs-from-you) says where
  each value comes from. The driver refuses a core whose entry is missing, lacks a
  required feature or has fewer than 32 address bits, before it writes a register.
- **The bus glue.** A PCI ID, a device tree match (`pvrsgx_of.c`) or an auxiliary device
  ([cores/clovertrail.md](cores/clovertrail.md) is a worked example of a board whose GPU
  sits behind another device).
- **The gate.** See [Gating](#gating).
- **Tests.** The KUnit core-table test (`drm/powervr_sgx/tests/pvrsgx_core_test.c`) learns
  the new entry, and a CI workflow builds the module for the platform
  (`powervr-sgx-omap3630.yml` is the SGX530's). The SGX545's register and firmware record
  (`drm/powervr_sgx/tests/pvrsgx_equiv_545.txt`) must not change.

[kernel.md](kernel.md#0-what-a-core-needs-from-you) also lists what is not per-core yet
(the heap layout for 28-bit cores, cores without `USE_CODE_BASE` or `EVENT_KICK2`, the
validator's USSE2 tables). A core that needs one of those brings the code with a property
that defaults to the SGX545's behavior.

## The microkernel and the `usse` toolchain

The microkernel is one source for every core, in USSE assembly (`.usasm`). A core adds a
config file, never a copy of the handlers.

- **The core's config.** `ukernel/cores/<core>/core.usasm` holds the core's registers,
  control-block layout, register-programming tables and features. It may include another
  core's config and set only what differs. [UKERNEL-TOOLING.md](../UKERNEL-TOOLING.md) §3
  and §7 describe it; [microkernel.md](microkernel.md) is the bring-up order.
- **The language.** [USSE-ASM.md](../USSE-ASM.md) starts with a quick start, then
  describes directives, includes, macros and both instruction sets' notation.
- **The file the driver loads.** `usse asm` wraps the image in a `.usse` file: a header
  with the core, its instruction set, the entry table, the patch table and feature bits
  ([USSE-FORMAT.md](../USSE-FORMAT.md)). The driver checks the header before it loads a
  word. A core's file is `powervr_sgx/sgx<core>.usse`
  ([USSE-FORMAT.md](../USSE-FORMAT.md#file-names)).
- **The `usse` command** ([tools/usse](../../tools/usse/README.md)), pure Python:

  ```
  pip install ./tools/usse
  sh ukernel/sgx-asm.sh DIR                  # sgx-asm, sgx-disasm, sgx2-asm, sgx2-disasm
  SGX_ASM=DIR/sgx-asm usse asm ukernel/ukernel.usasm -c <core> -o sgx<core>.usse
  usse verify --core <core> sgx<core>.usse  # header, every word decodes, round trip
  usse info --core <core> sgx<core>.usse    # the header, checked as the driver does
  usse lint ukernel/ukernel.usasm -c <core> # likely mistakes
  usse golden <core>                        # rebuild and compare with the golden hash
  usse fmt --check ukernel/cores/<core>/*.usasm   # laid out as CI expects
  ```

  `usse disasm`, `usse diff` and `usse emu` turn an image back into a listing, compare two
  images and run a task in the offline emulator. Encoding goes through the host tools
  generated from the instruction-set descriptions, `sgx.xml` for USSE1 and `sgx2.xml` for
  USSE2, so the assembler never needs a change for a new core of a known instruction set.
- **The golden.** Once the image builds reproducibly, record its hash with
  `python3 ukernel/golden/check.py <core> --write` and commit
  `ukernel/golden/<core>.sha256` ([ukernel/golden](../../ukernel/golden/README.md)). From
  then on CI rebuilds every core's image on every pull request.

## Mesa

The Mesa side starts with one entry. [mesa.md](mesa.md#adding-a-core) has the field
table and how to establish each value; in short:

1. Copy the closest core's file in `mesa/src/sgx/common/cores/` to `<core>.h`, rename its
   variable, and add it to the list in `sgx_core.c`.
2. Set `usse` to `SGX_USSE1` or `SGX_USSE2`, and `tier` to `SGX_TIER_BRINGUP`.
3. Tag each value in its comment: **[HW]** measured on the core with the open stack,
   **[D]** from the vendor driver's behavior, **[G]** a guess that works. A feature the
   core isn't known to have is off.

Mesa finds the core by the kernel's core id and revision (`sgx_core_lookup()`). The tools
and the drm-shim, which have no kernel, find it by name (`sgx_core_by_name()`,
`SGX_CORE=<core>`).

**No code tests which core it runs on.** When the new core behaves differently, add a
property to `struct sgx_core` (`mesa/src/sgx/common/sgx_core.h`) that says what the
hardware does (`fsqrt`, `tex_volume`), set it in every core's entry with the SGX545's
behavior as the default, and read it where the behavior differs. The rules and the target
layout are in [MESA-LAYOUT.md](../MESA-LAYOUT.md).

## The compiler, per instruction set

The compiler (`mesa/src/sgx/compiler/`, [README](../../mesa/src/sgx/compiler/README.md))
has a shared front end and a backend per instruction set. `sgx_compile()` picks the
backend from the core's `usse` field (`opts->core`), so the gallium driver never knows
which one ran. Both fill the same `struct sgx_shader`.

| Directory | Instruction set | Cores | What lives there |
|---|---|---|---|
| `compiler/` | shared | all | the API (`sgx_compiler.h`), the backend interface (`sgx_backend.h`), NIR lowering (`sgx_nir.c`), geometry shaders as a vertex pass (`sgx_nir_gs.c`), varying sums |
| `compiler/usse1/` | USSE1 | SGX520 to SGX545 | selection, register allocation, scheduling and encoding (`sgx_compile.c`), the finished program (`sgx_program.c`), the instruction forms (`sgx_forms.c`), the fixed programs (`sgx_fixed.c`), the end-to-end tests |
| `compiler/usse2/` | USSE2 | SGX543, SGX544, SGX554 | the SGX544's backend (`sgx2_compile.c`, `sgx2_hoist.c`), its entry (`sgx_usse2_compile.c`) and tests; [README](../../mesa/src/sgx/compiler/usse2/README.md) |
| `isa/` | both | all | `sgx.xml` (USSE1) and `sgx2.xml` (USSE2), the isaspec descriptions the compiler, the assembler and the microkernel build encode through |

**A USSE1 core** (SGX520, 530, 531, 535, 540) runs the USSE1 backend as it is. The
compiler reads the core through `opts->core`, and a NULL core means the SGX545. Where the
core lacks an instruction or encodes one differently, there is likely a property already:
`fsin`, `fsqrt`, `fminmax3`, `fdual`, `f16`, `c10`, `efo_coissue`, `pds_sample_3d`,
`deriv_samples`, and the quirks `src0_abs_negates`, `rpt_steps_all`, `vol_lod_no_const`
and `exp2_flat_near_one`, all of which came from the SGX530. Set each from a hardware test
([isa.md](isa.md), section 1). A difference no property covers becomes a new one, read in
the backend, with the SGX545's behavior as its default.

**A USSE2 core** sets `usse = SGX_USSE2` and runs the USSE2 backend. The SGX544's
encoding is in [cores/usse2-isa.md](cores/usse2-isa.md). For the SGX543 or SGX554, treat
it as a hypothesis and confirm it on hardware ([isa.md](isa.md), section 2). A difference
between USSE2 cores is a property in `sgx_core.h`, never a test of the core's name. The
backend shares the USSE1 compile driver and `sgx_lower()` for now; what it still needs
(its own driver, its own fixed programs, the SGX544's core entry) is listed under "Still
to come" in its [README](../../mesa/src/sgx/compiler/usse2/README.md).

The state words (`mesa/src/sgx/csbgen`) and PDS programs (`mesa/src/sgx/pds`) are per
family. Every core so far shares the SGX545's. A core with state words of its own brings
`csbgen/<family>/` and its own gallium state files.

## The checks

CI runs these on every pull request. A new core joins each one as soon as it has the
piece the check covers.

| Check | What it proves | What a new core adds |
|---|---|---|
| `pr-gate` | every commit is signed off; shell scripts parse; Python compiles; every core's microkernel image matches its golden and its `.usse` passes `usse verify` | its golden |
| `ukernel-golden`, `usse-format` | each image rebuilds byte for byte; `usse asm` matches `build.py`; every `.usse` passes `usse-info --strict`; sources are laid out as `usse fmt` lays them out | the core in the loops of `ukernel-golden.yml` and `usse-format.yml`, and in `usse golden`'s default list (`tools/usse/usse/cli.py`) |
| `shader-diff` | the compiler's output for a fixed corpus, under every core and option set, is the same as on the base branch ([tools/usc](../../tools/usc/README.md#the-shader-diff-check)) | a line in `CONFIGS` in `tools/usc/shader_diff.py` (`-C <core>`) |
| `driver-diff` | the gallium driver's compiled programs and submitted jobs, under the drm-shim, are the same as on the base branch ([mesa/tests/driver-diff](../../mesa/tests/driver-diff/README.md)) | the core in the loop in `driver_diff.sh` (`SGX_CORE=<core>`) |
| `meson test --suite sgx` (in `mesa-debian`) | the ISA round trips, the compiler's end-to-end tests, PDS, csbgen, texture and scanout tests | tests for the forms and properties it adds |
| KUnit `powervr_sgx_core` | the kernel's core table | its entry |
| `cores-data`, `cores-touched`, labeler | the generated tables are current; which cores a change touches, so CI builds the right platforms | its record; its name in `CORES` and a platform group in `tools/ci/cores_touched.py`; its globs in `.github/labeler.yml` |

`shader-diff` and `driver-diff` fail on any difference. A pull request that changes the
output on purpose carries the `shader-change` or `driver-change` label and says what
changed, with before and after instruction counts (`tools/usc/count.py`) for the compiler.

**The hardware gate.** Releases are about the supported core. A change to shared code that
changes how code decides, not just where it lives, also passes the SGX545's hardware gate:
a dEQP run against the expectations in `mesa/src/gallium/drivers/sgx/ci/`, with zero real
pass-to-fail against a same-boot baseline ([CORES.md](../CORES.md#the-shared-code-rule)).
If you don't have the hardware, say so in the pull request, and the maintainer runs it.
Experimental and bring-up cores need no hardware gate from other contributors, but every
change must keep their builds and goldens passing.

## Gating

A core that isn't supported does nothing unless someone asks for it. Three gates, in
order:

1. **The kernel.** The core sits behind a module option, and a PCI ID or device tree match
   it adds sits behind a Kconfig option that defaults to `n`. The SGX530, for example,
   needs `DRM_POWERVR_SGX_OF` and then `powervr_sgx.allow_unisolated=1`. A user who
   installs the packages and sets nothing gets the supported core and nothing else.
2. **Mesa's tier.** A supported core runs. An experimental core runs and logs once that it
   is experimental. A bring-up core is refused unless `SGX_DEBUG=bringup` is set, because
   its kernel entry may do no more than identify it. Mesa adds no other opt-in: the kernel
   already asked for one.
3. **The build.** Every backend and every core's entry is always built, so CI catches a
   shared change that breaks one. A new entry starts at bring-up.

Moving up a tier is a pull request of its own, with the evidence
[CORES.md](../CORES.md#moving-up-a-tier) lists, and changes the tier in cores.json and in the
Mesa entry. A core becomes supported only with no opt-out module option left
([CORES.md](../CORES.md#experimental-to-supported), "Isolation").

## Reporting hardware facts

The project is clean-room ([CLEANROOM.md](../CLEANROOM.md)). What that means for a port:

- **Two roles.** The spec side studies the hardware, and the vendor stack as a black box,
  and writes what it learns into `docs/` in its own words. The implementation side writes
  the code that ships from `docs/`, public Linux and Mesa sources and public
  specifications only. If you have read vendor disassembly or decompiled code for a
  subsystem, stay on the spec side for it.
- **Every fact is tagged** with how it was found: `hardware`, `capture`, `oracle` or
  `static`. A `static` fact must be confirmed another way before shipping code relies on
  it. The Mesa core entry uses the shorter **[HW]**, **[D]**, **[G]**.
- **The fact sheet first.** A core's facts go in `docs/porting/cores/<core>.md` before
  they go into a driver table. [cores/sgx530.md](cores/sgx530.md) is the model: core id
  and revision with the date they were read, register differences, what was tested and
  how, and open questions. Larger topics get pages of their own beside it, as the
  SGX530's `*-cleanroom.md` pages do.
- **No vendor material in the tree.** No vendor code, disassembly, binaries or compiled
  words are committed, and no config field is copied from them. A vendor driver may be
  run as an oracle to compare outputs (`tools/usse2` runs the SGX544's own compiler that
  way, with libraries the user brings), and its output may be described in a doc.
- **Evidence in the pull request.** Logs, read-back pixels, devcoredumps and dEQP results
  from the hardware go with the change that relies on them. Big runs go in the
  [build log](../log/BUILDLOG.md).

## The per-core pages

| Core | Pages |
|---|---|
| SGX545 | the main docs are its own: [ISA.md](../ISA.md), [STATE.md](../STATE.md), [UKERNEL.md](../UKERNEL.md); a second platform: [cores/clovertrail.md](cores/clovertrail.md) |
| SGX530 | [cores/sgx530.md](cores/sgx530.md) (the fact sheet), [cores/sgx530-host-tiling.md](cores/sgx530-host-tiling.md), [cores/sgx530-isa-deltas-cleanroom.md](cores/sgx530-isa-deltas-cleanroom.md), [cores/sgx530-3d-setup-cleanroom.md](cores/sgx530-3d-setup-cleanroom.md), [cores/sgx530-ta-state-cleanroom.md](cores/sgx530-ta-state-cleanroom.md), [cores/sgx530-ta-finish-cleanroom.md](cores/sgx530-ta-finish-cleanroom.md), [cores/sgx530-edm-partitions-cleanroom.md](cores/sgx530-edm-partitions-cleanroom.md), [cores/sgx530-job-ordering-cleanroom.md](cores/sgx530-job-ordering-cleanroom.md), [cores/sgx530-task-resources-cleanroom.md](cores/sgx530-task-resources-cleanroom.md), [cores/sgx530-usse-temp-allocation-cleanroom.md](cores/sgx530-usse-temp-allocation-cleanroom.md) |
| SGX544 | [cores/usse2-isa.md](cores/usse2-isa.md) (the USSE2 instruction set), [sgx2-spilling.md](sgx2-spilling.md), the backend's [README](../../mesa/src/sgx/compiler/usse2/README.md) |
| SGX535 | its issue and the [build log](../log/BUILDLOG.md) until its fact sheet lands |
| Series5 | [cores/sgx5-ta-partial-render-cleanroom.md](cores/sgx5-ta-partial-render-cleanroom.md) (the TA's partial render, shared by the family) |

## What is still moving

The Mesa layout ([MESA-LAYOUT.md](../MESA-LAYOUT.md#the-steps)) has three steps left, which
wait on the SGX530's open pull requests. None of them changes what a new core adds, but
they change where some of it lives:

- **Step 7:** `sgx_core.host_tiled` keeps one meaning, the frame model, and its other uses
  become named properties (`native_int`, `tex_volume`, `tex_array`, `tex_shadow_compare`,
  `instance_slots`, `big_varyings`, `max_unroll`, `max_rts`). The texture code's are done
  (`pbe_bgra_only`, `pbe_rows_only`, `zls_morton`, `twiddle_square_morton`,
  `tex_shadow_compare`, `tex_old_layouts`); until the rest are, a core like the SGX530
  gets those behaviors by setting `host_tiled`.
- **Step 8:** the host-tiled path is reached through draw functions chosen once at
  context creation, not through branches in the draw code.
- **Step 9:** the three largest files, the compiler's `usse1/sgx_compile.c` and the
  gallium driver's `sgx_program.c` and `sgx_draw.c`, are cut into files by topic. The file names in this guide and in the
  compiler's README change then; the functions don't.

This page is updated as each step lands.

### The Series 5XT split, when a second USSE2 core arrives

The SGX544 is the only USSE2 (Series 5XT) core so far, so its code is named for it:
`sgx_draw544.c`, `sgx_tex544.c`, `sgx_frame544.c`, `sgx544_words.h` and
`cores/sgx544.h`. Much of it belongs to the whole 5XT family (the SGX543, SGX544 and
SGX554 and their multi-core versions), but with one core we can't tell which parts.

**If you are bringing up a second USSE2 core, the split is part of your work:**

1. Before adding the core, move what both cores share into family files named for the
   family (`5xt` or `usse2`, for example `sgx_frame5xt.c`), and keep each chip's own
   values in its `cores/<core>.h` and its fact sheet. Do the move as its own pull request
   with no behavior change, so the SGX544's gates show it is a pure move.
2. Then add the new core on top, as data wherever the two cores differ only in values.
3. Don't copy an SGX544 file to make the new core's; a copy is what the split replaces.

Until then, keep chip-only values in `cores/sgx544.h` rather than in the shared files.
