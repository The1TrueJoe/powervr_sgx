# tools/usc: the SGX545 shader compiler's tooling

The compiler itself (the part a driver links) is `mesa/src/sgx/compiler/`. This
directory holds `sgxc`, the checks and the CE5300 board test harness.

NIR in, USSE machine code out, with the constants, iterations, samples and branches a
driver needs (`struct sgx_shader`). It is written in C against Mesa's NIR and is the
compiler of the gallium driver. sgxc packs its output in the DDK 1.7 USP container
(docs/ISA.md, "The USP container", `sgx_usp.c` here) so the DDK's GLES driver can run our
programs for the A/B harness; the compiler itself doesn't know the container.

| file | what |
|---|---|
| `mesa/src/sgx/compiler/usse1/sgx_forms.[ch]` | the forms the compiler emits, as `struct sgx_isa_instr` for the isaspec encoder in `mesa/src/sgx/isa` |
| `mesa/src/sgx/compiler/sgx_compiler.h` | the API: `sgx_nir_options()`, `sgx_assign_varyings()`, `sgx_compile()` |
| `…/sgx_nir.c` | NIR lowering: I/O and varying sets, uniforms (constant numbers, F16/C10 formats), sin/cos range reduction, samplers |
| `…/usse1/sgx_compile.c` | instruction selection (vector ops as one repeated instruction where the operands allow), F16, textures, discard, control flow, liveness and register allocation (Mesa's `util/ra`), encoding |
| `…/usse1/sgx_program.c` | the finished program: flat code with branch offsets, its blocks and samples, constant and iteration lists |
| `sgx_usp.[ch]` | the USP writer (harness only): header, list A/C, code, label, branch and sample blocks, from a `struct sgx_shader` |
| `sgxc.cpp`, `meson.build` | standalone compiler: GLSL ES 1.00 via Mesa's GLSL frontend, each stage linked on its own; `-u/-a/-s` pins are its `struct sgx_layout` |
| `check_out.py`, `sgx_usp.py` | every emitted word of sgxc's USPs: `sgx-disasm` decodes it whole and `sgx-asm` gives back the same bits; `sgx_usp.py` reads what `sgx_usp.c` writes |
| `run_corpus.py`, `layout.py` | compile a `tools/isa/corpus` file |
| `shader_diff.py`, `shader_diff.sh` | the corpus under every core and option set, compared between two compilers: the `shader-diff` check (docs/MESA-LAYOUT.md) |
| `count.py` | instruction counts, issue slots and temporaries against libusc |
| `glmark2_corpus.py` | glmark2's shaders as a corpus file (generated from a glmark2 checkout, not committed) |
| `hw/glt.c`, `hw/uspsub.c`, `hw/hwcmp.py`, `hw/calib.py` | CE5300 board: draw with the DDK's driver running our USPs, against the DDK's own |
| `tests/gl4es/` | gl4es's Minecraft 1.7.10 shaders (`fpegen.c` runs gl4es's generator) and `mc_run.py` |
| `tests/iregs/compare.sh` | SGX544: every `sgx2_compiler_test` program with the internal registers forced against none, by value in `usse_sim.py` (the compiler keeps the cheaper, so its own choice hides a wrong internal form). Run it with the `sgx` test suite |
| `tests/pareuse/check.sh`, `tests/depwrap/check.sh` | SGX544: the same comparison for the varyings' dead pa registers reused (`nopareuse`) and for dependent reads past the pa window (`depwrap`) |
| `tests/levels/check.sh` | SGX544: the state words each `level_read_*` program gives a read of one mipmap level, in `usse_sim.py` at LODs around each level's limits |
| `tests/f16src/check.sh` | SGX544: a texel's blue and alpha unpacked from a temporary other than the read's (`texture_f16_unpack_source_number`), by value |
| `tests/varysum/check.sh` | SGX544: varyings the pixel program reads only through sums, differences and products by constants (`sgx_vary_sum.c`), drawn by `varysum.c` over the fake GPU, then the vertex and pixel programs by value in `usse_sim.py`: the color must be what the fragment shader computes |
| `int_edge_check.py` | SGX544: the native-integer shortcuts at edge values (0, ±1, INT_MIN, INT_MAX, powers of two), compiled with `sgxc -2 -G 300` and run in `usse_sim.py` |
| `fakegpu/fakegpu.c` | a pretend SGX544 under `LD_PRELOAD` whose jobs finish as soon as they are submitted: a real GLES client's CPU side (compiles above all) on a PC, nothing drawn |

## Building

In a Mesa checkout (tested at 27.0.0-devel 177e630), make `src/sgx/` hold a link
`compiler -> <powervr_sgx>/mesa/src/sgx/compiler`, a link `sgxc -> <powervr_sgx>/tools/usc`,
and a `meson.build` with `subdir('compiler')` and `subdir('sgxc')`. Then add
`if with_gallium` / `subdir('sgx')` / `endif` after `subdir('compiler')` in `src/meson.build`:

```
meson setup build -Dgallium-drivers=softpipe -Dvulkan-drivers= -Dplatforms= -Dglx=disabled \
    -Degl=disabled -Dgbm=disabled -Dllvm=disabled -Dopengl=true -Dgles2=enabled
ninja -C build src/sgx/sgxc/sgxc
```

softpipe is only there because Mesa builds its GLSL compiler only with some gallium driver
enabled. Mesa's build wants Python ≥ 3.10 with mako and a bison newer than macOS's 2.3.

```
sgxc [-v] [-p] [-C core] [-S] [-u name=k] [-a name=slot] [-s name=unit] -o prefix a.vert b.frag
```

`-C sgx530` compiles for the SGX530 as the gallium driver sets it up (its instruction
subset, no F16, one phase); the default is the SGX545. `-S` also writes
`prefix.<stage>.info`, the rest of the compiler's output (constants, iterations, samples,
blocks), which `shader_diff.py` compares with the words.

`-2` compiles for the USSE2 backend (the SGX544) as its gallium driver sets it up: no F16
forms, one phase, the varyings packed. `usse_sim.py` runs its output, and `int_edge_check.py`
checks the native-integer shortcuts that way at edge values.

`-p` compiles mediump in F16, the way the DDK does. `-u`, `-a` and `-s` pin the constant
numbers, attribute slots and sampler numbers. The DDK's GLSL compiler chooses those itself
and keeps them outside the USP, so a USP made to run under the DDK's driver must reproduce
them. `hw/calib.py` measures them on the CE5300 board, and `layout.py` guesses them. A name prefixed
`vert:` or `frag:` applies to one stage only.

## Checking

```
SGX_ASM=DIR/sgx-asm python3 -I tools/usc/check_out.py OUTDIR   # sh ukernel/sgx-asm.sh DIR builds it
python3 -I tools/usc/hw/hwcmp.py OUTDIR               # CE5300 board: DDK's USP vs ours, same GL program
```

`hwcmp.py` runs each test program twice under the DDK's GLES driver. The first run uses
libusc's USP. The second uses ours: `uspsub.so` writes it into libusc's own result buffer.
The script then compares the two frames pixel by pixel.

## The shader-diff check

```
sh tools/usc/shader_diff.sh CHECKOUT WORK          # sgxc from that checkout: WORK/sgxc
python3 -I tools/usc/shader_diff.py dump WORK/sgxc OUT
python3 -I tools/usc/shader_diff.py compare BASE_OUT HEAD_OUT
```

`dump` compiles `tools/isa/corpus/c*.glsl` and `tests/*/*.glsl` under each configuration
in `CONFIGS` (the SGX545 plain, F16, as the driver, as the driver with everything, as st's
fixed function, at GLSL 1.30; the SGX530 plain and as the driver). `compare` fails on
any program whose words or `.info` differ, or that compiles on one side only. CI runs it
on every pull request that touches the compiler (`.github/workflows/shader-diff.yml`),
with the pull request's corpus on both sides. A pull request that changes shaders on
purpose carries the `shader-change` label and gives the counts in its description.
