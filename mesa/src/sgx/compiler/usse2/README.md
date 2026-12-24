# The USSE2 backend

The compiler backend for the USSE2 cores: SGX543, SGX544 and SGX554. It is not written
yet. Today `sgx_usse2_compile.c` refuses every program, so a USSE2 core compiles nothing.
Its issue is #561, and [docs/MESA-LAYOUT.md](../../../../../docs/MESA-LAYOUT.md) says how
the compiler is laid out.

## What it provides

`sgx_usse2_backend` (`../sgx_backend.h`). `sgx_compile()` calls its `compile` for every
core whose table entry says `usse = SGX_USSE2`. The other cores never reach it.

- **In:** the program's NIR as the gallium driver hands it over, after the driver's own
  passes (`mesa/src/gallium/drivers/sgx/sgx_program.c`). Also the options
  (`struct sgx_compile_options`, with `opts->core` the core's table entry) and the varying
  layout from `sgx_assign_varyings()`.
- **Out:** the same `struct sgx_shader` the USSE1 backend fills: the code, constants,
  iterations, samples, blocks and register counts (`../sgx_compiler.h`). A field only
  USSE2 needs goes in there with a comment saying so. On failure, return -1 with
  `out->log` saying why.

## What it can use

- **The instruction set:** `../../isa/sgx2.xml` and `sgx2_isa.h` (encoder, disassembler,
  assembler), as meson's `idep_sgx2_isa`.
- **The front end:** everything `../sgx_compiler.h` declares (varying assignment, texture
  lowering, varying sums). The USSE1 backend's lowering (`sgx_lower()` in `../sgx_nir.c`)
  still runs on its own compile context. Parts of it that USSE2 needs too move out into
  shared functions, in a pull request of their own. That is shared code, so the
  `shader-diff` check must show no change on the other cores.
- **The core's properties:** `mesa/src/sgx/common/sgx_core.h`. A difference between USSE2
  cores becomes a property, never a test of the core's name.

## What it needs besides

- **Fixed programs.** `../usse1/sgx_fixed.[ch]` (state emit, clear, pixel events, which the
  winsys loads) are USSE1 assembly. A USSE2 core needs its own set. Choosing a set by the
  core's instruction set comes with the first USSE2 core.
- **The core's entry,** `mesa/src/sgx/common/cores/sgx544.h`, at tier bring-up
  (`SGX_DEBUG=bringup` drives it).
- **Tests:** in `tests/` here, in meson's `sgx` suite.

## Files and owners

Name the files here as you like (`usse2_*.c`, `sgx2_*.c`), and list them in
`meson.build` here. Pull requests that touch this directory are labeled `core: sgx544`
and `isa: usse2`, and `.github/CODEOWNERS` has a line for it.
