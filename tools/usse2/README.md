# tools/usse2: the SGX544's own shader compiler as a USSE2 oracle

Spec-side tooling ([docs/CLEANROOM.md](../../docs/CLEANROOM.md)). It runs the SGX544
driver's own shader compiler on a PC under `qemu-arm`, feeds it GLSL ES 1.00 shaders we
write, and records the USSE2 words it emits. What the words show is written up in
[docs/porting/cores/usse2-isa.md](../../docs/porting/cores/usse2-isa.md), every fact
tagged `oracle` (the **corpus** and **rewrite** evidence of docs/ISA.md).

This directory holds no vendor code and no compiled words. The compiler libraries, the
runtime they need and everything the tools write stay in a directory outside the
repository.

## Oracle only

This exists only to compare against. Nothing in the stack (the kernel
driver, the microkernel, Mesa, its compiler or its tests) builds from, links to, loads or
calls the compiler, and no shipping test needs it.

The binaries are not in this repository and are not redistributed by it. A user who wants
to rerun the oracle brings their own:

- **The vendor's compiler libraries** (the GLSL front end, the compiler and the services library) from
  their own SGX544 device running its stock Android, for example with
  `adb pull /system/lib/<name>`.
- **The Android runtime** (`/system/bin/linker` and the bionic libraries) from an Android
  4.x ROM zip for an ARMv7 device, which `setup.sh` unpacks.

`setup.sh` takes both as paths. The words in usse2-isa.md come from the A31 tablet's
compiler (SGX544 rev 115, DDK 1.9@2291151); another device's build of the same driver
may emit different words.

| file | what |
|---|---|
| `usse2c.c` | the harness: loads the stock GLSL front end library with the runtime's dynamic linker, compiles each shader of a corpus file, writes the main and secondary programs' words (`NAME.txt`) and the USP binary (`NAME.usp`) |
| `setup.sh` | builds the sysroot from a ROM zip and a directory holding the three compiler libraries |
| `build.sh` | builds `usse2c` with the Android NDK's clang against the sysroot's libc; `--glibc` for a glibc armhf sysroot |
| `start.S` | `_start` for the `--glibc` build (a glibc rootfs carries no startup objects) |
| `run.sh` | runs `usse2c` under `qemu-arm` on one corpus file |
| `gen.py` | the u1 corpus (one feature per shader), the constant family, the bases for UniFlex rewrites, the framebuffer-fetch pair |
| `corpus.sh` | builds the whole corpus: c1-c3 (`tools/isa/corpus`), u1, k_mem, rb and r_* |
| `classes.py` | surveys a corpus by hardware class, decoding each word with the SGX545 disassembler |
| `fieldmap.sh` | which bits of a word follow a value varied across shaders, from a manifest of labeled variants |
| `manifests/` | the fieldmap manifests usse2-isa.md cites |
| `usse2dis/` | a second, independent USSE2 decoder with a status for every field (confirmed, probable, guessed, from Mesa); its README says how it is built and tested |
| `check-usse2dis.py` | compares usse2dis's field table with `sgx2.xml` both ways (`--scan-mesa`) |

## Running it

Needs `qemu-arm` (qemu-user), `unzip`, an Android NDK (tested with r27c,
27.2.12479018), an Android 4.1-era ROM zip for an ARMv7 device (SDK 16), and the
compiler libraries from the user's own device.

```
S=/somewhere/outside/the/repo
sh tools/usse2/setup.sh rom.zip /path/to/your/sgx-libs $S/sysroot
NDK=$HOME/Android/Sdk/ndk/27.2.12479018 sh tools/usse2/build.sh $S/sysroot
sh tools/usse2/corpus.sh $S/sysroot $S/corpus          # about a minute
sh ukernel/sgx-asm.sh $S/sgxasm                        # the SGX545 tools, for classes.py
SGX_DISASM=$S/sgxasm/sgx-disasm python3 -I tools/usse2/classes.py $S/corpus
```

One file: `sh tools/usse2/run.sh $S/sysroot shaders.glsl $S/out`. The corpus format is
`tools/isa/corpus`'s: an `@frag NAME` or `@vert NAME` line, then the source.

`NAME.txt` has `main N` and `sec N` sections, one `index lo hi` line per instruction (lo
is the word stored first), the stock compiler parameter block as the GLSL compiler passed it
(`param` lines) and the start of the stock compiler's result block (`hdr` lines; some of its words are
addresses, which change with the build of usse2c).

A newer driver's compiler for the same core, a glibc armhf build, runs the same way from a
Debian armhf sysroot the user assembles: `sh tools/usse2/build.sh --glibc SYSROOT`, with
`-DGLSL_LIB=` and `-DUSC_LIB=` if its SONAMEs differ. usse2-isa.md, "Newer compilers",
says what it changes.

## Fieldmap manifests

`fieldmap.sh MANIFEST LABEL [OUTDIR]` reads a manifest of variants, one per line
(`LABEL=VALUE[,...] NAME.txt IDX`: the output file and the index of the word in its main
program), and prints for each of the 64 bits whether it is constant, follows a bit of the
label's value, or varies without following it. The header of `fieldmap.sh` has the
details. The manifests in `manifests/` hold labels, file names and indices only; the
words they point at are rebuilt by compiling the shaders. Shaders named in a manifest that
gen.py does not write were written for one question in the spec-side workspace; the
section of usse2-isa.md that cites the manifest describes them.

```
sh tools/usse2/fieldmap.sh tools/usse2/manifests/sel07-cond.txt C $S/corpus/u1
```

## Experiments

usse2c's options reach inputs GLSL ES 1.00 can't express. Pass them through `run.sh` in
`X`: `X="-u 0:48" sh tools/usse2/run.sh ...`.

- `-l` lists the UniFlex opcodes the compiler describes (number,
  destinations, sources, name). Run usse2c directly for it:
  `qemu-arm -L $S/sysroot $S/sysroot/usse2c -l`.
- `-u FROM:TO` rewrites every UniFlex instruction with opcode FROM to TO before the stock compiler
  compiles it. corpus.sh turns the rewrite bases' ADD (0) into AND (48), SHL (49),
  ASR (50), NOT (51), OR (52), SHR (53) and XOR (54).
- `-s K:S:TYPE:NUM[:W2]` sets source S of the K-th UniFlex instruction.
- `-D K:NUM` sets the K-th UniFlex instruction's destination register number, word 1 of
  the instruction. It is applied in the same place and at the same time as `-s`, before
  both compiles; the destination's type is left alone. The stock compiler re-allocates its own
  temporaries and ignores this number, so it does not reach the finished word
  (usse2-isa.md).
- `-d` adds the UniFlex program to `NAME.txt` (`uf` lines: index, then the instruction's
  words in hex).
- `-x OFF:MASK` XORs the stock compiler parameter word at byte OFF for the HW compile only.
  corpus.sh's k_mem set uses `-x 0x24:0x1f4` to leave two constant SAs, so constants
  load from memory.
- `-i OFF:VALUE` sets the GLSL init-block word at byte OFF before `GLSLInitCompiler`;
  give it more than once for several words. The word at byte 0x6c is
  `gl_MaxDrawBuffers`. usse2c passes **1** there by default, as the tablet's driver
  does, so `gl_FragData` has one element; `-i 0x6c:4` gives four, for multiple render
  targets.

## How it works

- **Loading.** The compiler libraries are bionic ARM code, so usse2c is linked against
  the sysroot's own `libc.so` (crtbegin/crtend from the NDK, SysV hash, no packed
  relocations) and runs under `/system/bin/linker` through `qemu-arm -L`. That bionic
  records a mutex owner's thread id in 16 bits but compares it with the full id, so on a
  host whose pids pass 65535 the linker's recursive lock deadlocks on the second
  `dlopen`/`dlsym`. usse2c truncates its cached thread id at start.
- **No services.** The stock GLSL front end and the stock compiler compile without a connection to
  the kernel driver; the stock services library is only needed to resolve one import. Nothing
  opens `/dev/pvrsrvkm`.
- **The call sequence** is the stock GLES2 driver's (`glCompileShader`):
  an init call with a 0xac-byte block of default precisions and GLES2
  limits, then a compile call per shader with a 12-word context: 2, 0, a
  pointer to a pointer to the stock compiler's 0x328-byte parameter block, a pointer, the init block,
  a `char **` source list, 1 (strings), the stage (0 vertex, 1 fragment), 1, 0, 0,
  0x7fffffff. The result's word 2 is the success flag and word 3 the info log;
  A free call releases it. The parameter block's
  per-stage values are the driver's: fragment constant SAs from 9 (0x77 of them), vertex
  from 10 (0x1f6). Word 0x48 is a device-info value / 4 the driver reads from the
  services; usse2c puts 64 there (below 16, texture, loop and sin/cos shaders fail; from
  16 to 1024 the c1 corpus's words don't change).
- **Finished words.** The GLSL compiler hands its UniFlex program to the stock compiler's
  one entry point that returns the USP container. usse2c replaces
  that import (in the library's GOT, found from the ELF file's own dynamic symbols) with a
  wrapper that first passes the same arguments to the compiler's hardware-code entry point. Its result holds the main
  program (count at word 1, words at word 3) and the secondary update program (word 4,
  word 6) with branches resolved; the USP container keeps them symbolic.
  A cleanup call frees it.

The argument shapes come from a disassembly of the stock GLES2 driver's call sites into
the compiler (what it builds and passes) and of the stock compiler's entry points' first
instructions (where they store their arguments), and the UniFlex layout from dumps of the
compiler's own UniFlex programs. That much static reading (CLEANROOM.md `static`) was
needed to call the API, and the compiler's code generation was not read. Every ISA fact
in docs/ comes from the words the compiler emits.
