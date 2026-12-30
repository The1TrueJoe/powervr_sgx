# The USSE2 backend

The compiler backend for the USSE2 cores: SGX543, SGX544 and SGX554. It compiles for the
SGX544 today, through the `sgx2` encoder. Its issue is #561, and
[docs/MESA-LAYOUT.md](../../../../../docs/MESA-LAYOUT.md) says how the compiler is laid out.

## Files

| File | What it does |
|---|---|
| `sgx_usse2_compile.c` | `sgx_usse2_backend`, the entry (`../sgx_backend.h`): the shared driver with `opts->usse2` set |
| `sgx2_compile.c` | selection, scheduling, register pairs, encoding through `../../isa/sgx2.xml` (`sgx2_compile_lowered()`) |
| `sgx2_hoist.c` | pixel programs: uniform-only expressions taken out of the program, worked out once a draw (`sgx_hoist_eval()`) |
| `tests/sgx2_compile_test.cpp`, `tests/sgx2_operator_test.cpp` | each word disassembled and assembled back, the program text checked |

`../README.md` ("The USSE2 backend") walks through the passes.

## How it is reached

`sgx_compile()` calls `sgx_usse2_backend` when `opts->usse2` is set, or when the core's
table entry says `usse = SGX_USSE2`. It shares the USSE1 compile driver
(`../usse1/sgx_compile.c`: the retries and fallbacks) and the lowering (`sgx_lower()` in
`../sgx_nir.c`, with its USSE2 cases), which hand the lowered NIR to
`sgx2_compile_lowered()`. Out comes the same `struct sgx_shader` the USSE1 backend fills;
a field only USSE2 needs says so in its comment.

## Still to come

- **Its own driver.** The parts of the USSE1 driver and lowering that only USSE2 uses can
  move here, in a pull request of their own. That is shared code, so the `shader-diff`
  check must show no change on the other cores.
- **Fixed programs.** `../usse1/sgx_fixed.[ch]` (state emit, clear, pixel events, which the
  winsys loads) are USSE1 assembly. A USSE2 core needs its own set.
- **The core's entry,** `mesa/src/sgx/common/cores/sgx544.h`, at tier bring-up
  (`SGX_DEBUG=bringup` drives it).

A difference between USSE2 cores becomes a property in `mesa/src/sgx/common/sgx_core.h`,
never a test of the core's name. Two are in already: `usse_pipes`, the pipes a core (the
spill scratch's region key, `pipes x g45 + g17`) and `isa_core`, the sgx2.xml description
words are encoded with. Pull requests that touch this directory are labeled
`core: sgx544` and `isa: usse2`, and `.github/CODEOWNERS` has a line for it.
