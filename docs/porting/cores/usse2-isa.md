# USSE2 (SGX544 rev 115): the instruction set, first facts

**Status: spec side, 2026-12-10. Nothing here has run on the GPU.** This is stage 3 of
the [SGX544 plan](sgx544-a31-plan.md): what the stock SGX544 shader compiler emits,
read word by word, with the microkernel's subset first (plan §1.5: end of program, `limm`,
integer and/or/shift/add, test and branch, load and store with their fences). The
SGX545's instruction set, USSE1, is [ISA.md](../../ISA.md); this page uses its bit names
(`l<n>`/`h<n>`: bit n of the low or high 32-bit word, the low word stored first), its
operand slots and its text notation, and says where USSE2 departs from it.

## Where the words come from

[tools/usse2](../../../tools/usse2/README.md) runs the A31's own compiler (SGX544 rev 115,
DDK 1.9@2291151: its GLSL front end and compiler libraries from the tablet's Android) on a PC
under `qemu-arm`, offline, and records the finished programs the stock compiler returns
(main and secondary update programs, branches resolved). The
compiler is a black box: words come out, nothing of its code is read.

The corpus (`tools/usse2/corpus.sh`; words kept outside the repository):

| set | what | shaders |
|---|---|---|
| c1, c2, c3 | the SGX545 corpora, `tools/isa/corpus` | 107, 261, 182 |
| u1 | `tools/usse2/gen.py`: moves, constants, float ops, GLSL ints, compares, branches and loops, discard, indexed uniforms, temporary arrays from 2 to 1048576 elements, textures | 146 |
| k_mem | u1's constants with only two constant SAs left (`usse2c -x 0x24:0x1f4`), so they load from memory | 30 |
| r_and .. r_xor | ten one-ADD shaders whose UniFlex ADD is rewritten to AND, OR, XOR, NOT, SHL, SHR, ASR (`usse2c -u`) before the stock compiler compiles it | 7 × 10 |

1612 programs, 3997 words, 1591 distinct.

### Tags

- **corpus**: the compiler's words for a one-feature shader, and what changes between
  two shaders that differ in one thing.
- **rewrite**: the compiler's words for a UniFlex program usse2c edited, an input GLSL
  ES 1.00 can't express (bitwise ops). The stock compiler names its UniFlex opcodes itself
  (`usse2c -l`), so which operation was asked for is known.
- **usse1-fit**: the field is where ISA.md puts it on the SGX545, and every USSE2 word of
  the class decodes with the SGX545 tables (`sgx-disasm`, `tools/usse2/classes.py`) with
  no unexplained bit and with operands that fit the shader (the right registers, counts
  and constants). Strong for a field's position; its meaning is the SGX545's until a
  hardware test says otherwise.
- **unconfirmed**, **guess**: as in ISA.md.
- Notation: instruction texts here leave out `skipinv` (h23, set in nearly every compiler
  word) and, in listings, the test words' `fmt`, `chan` and h12-15; the assembler prints
  them.
- No fact on this page is **hardware** yet. Stage 4 of the plan (one EDM program that
  stores one word) is the first test that can make any of them so.

In CLEANROOM.md's terms corpus, rewrite and usse1-fit are all `oracle`.

## The word and the classes

64 bits, low word first; the class is h27-31 (**corpus**: every special-class and memory
word in the corpus has the SGX545's class there, and the classes split cleanly by what
they do). Per class (`classes.py`; "decodes" = the SGX545 tables explain every bit):

| class | USSE1 (SGX545) | seen on USSE2 | distinct words, decodes | layout |
|---|---|---|---|---|
| 0x00-0x05 | fmad, scalar functions, dot products, min/max, derivatives, moves | float math (ALU tests of `p + q`, `1.0 / p`, `dot()` ...); 0x05 is the if-converted select | 0x01: 300, 0; 0x02: 105, 8; 0x05: 73, 1; the others partly | **differs** (most words don't decode; those that do make no sense for their shader, e.g. `\|pa0\|` on an unsigned input); 0x05's mask register and its numbering are decoded below |
| 0x06 | fmad16 | 192 words | 192, 192 | unknown (decodes, meaning not checked) |
| 0x07 | efo | vector moves and selects: `gl_Position = p` is one word, `83000000 38801521`, for four components | 123, 123 | **differs** (decodes only by accident); the move's fields are decoded below |
| 0x08 | pck | conversions, swizzled moves, the fragment color pack | 174, 174 | **differs** (decodes only by accident); the pack's lane selects and write mask are decoded below |
| 0x09, 0x0f | test, testmask | compares | 90, 90; 52, 52 | usse1-fit (below) |
| 0x0a-0x0d | and/or, xor, shl/rol, shr/asr | bitwise; `or d, s, #0` as the compiler's scalar move | 117, 117 | usse1-fit, one difference (below) |
| 0x10-0x12, 0x18, 0x19 | sop2, sop3, sopwm, dot3/4, fpma | lowp (C10) math | 38, 38 | usse1-fit (below) |
| 0x14, 0x15, 0x1a | ima16, imae, ima32 | index and address arithmetic | 5, 5; 98, 98; 4, 4 | usse1-fit (below) |
| 0x1c | smp | dependent texture reads | 20, 20 | usse1-fit (below); register numbers count pairs |
| 0x1d, 0x1e | ld, st | uniform arrays, temporary arrays, constants in memory | 24, 24; 82, 82 | usse1-fit, one difference (below) |
| 0x1f | special | nop, br, lapc, limm, wdf, smlsi | 62, 53 | usse1-fit, one difference (below) |

So far USSE2 looks like USSE1 with the float and vector classes (0x00-0x08) re-encoded,
and the integer, bitwise, test, memory and special classes kept. Every form the
microkernel needs lies in the kept classes. Its encodings below are the SGX545's, with
the differences each section names; the open microkernel's instruction text may then
carry over largely unchanged, but **no field below is confirmed on the SGX544 until
stage 4 runs it**.

## The microkernel's subset

### End of program: h18 (hardware)

**Settled on the hardware:** `nop` with h18 (`00000000 f8040140`) ends an EDM task; without it
the USSE fetches on past the program (see "Settled on the hardware" below). Whether h18 ends
the task in the other classes that have it on the SGX545 is not tested yet. The rest of
this section is how it was found.

The compiler never sets an end flag: no bit is set in every last instruction and clear in
the others, over all 1612 programs (**corpus**), and the sweep of the stock compiler's parameter flags
didn't produce one either. On the SGX545 the driver's finalizer adds it (ISA.md, "The USP
container", flags B 2), and the stock GLES2 driver here does the same work in its own
code (it links the USP patcher), which this harness doesn't run.

The SGX545 puts end at **h18** in `nop`, `limm`, the bitwise classes, `pck`, `emit` and
`phas` (ISA.md). USSE2 keeps those classes' other fields, so h18 is the first candidate
(**guess**). In the corpus no `nop`, `limm`, `br`, `wdf` or bitwise word sets h18; the
only special-class words with it are `smlsi`, where the SGX545 has nosched there too
(**corpus**). So `nop` with h18 set (`00000000 f8040140`, not a corpus word) is free to
test.

How to establish it: stage 4's store test, as two programs, `st` then `nop` with h18, and
the same with h18 clear: only the first should end the task (the second runs on into
whatever follows). A capture of the stock driver's finalized programs on the tablet
would show it too.

### nop

`00000000 f8000940` (`nop [nosched]`), first word of every secondary update program (178
uses); `00000000 f8000140` (`nop`), where a discard's feedback goes (c1 `discard`, u1
`fdisc`). Flow-control group (h20-22 = 0), op h6-8 = 5, h11 nosched: the SGX545's words
exactly (**usse1-fit**, **corpus**).

### limm

`limm dst, #imm32` in the other group (h20-22 = 2, op h24-26 = 4): destination slot
(l21-27, bank h0-1, extension h19), immediate bits 0-20 in l0-20, 21-25 in h4-8, 26-31
in h12-17, h23 skipinv (**usse1-fit**). Every immediate bit position is backed by a
**corpus** word: the secondary program loads the scratch stride of a temporary array with
`limm r124, #n`, and n grows with the array (u1 `varr_*`, `varrf_*`):

| shader | immediate | bits | `limm r124, #n` (sgx2-asm) |
|---|---|---|---|
| varrf_3 | 3072 | l10-11 | `0f800c00 fc200000` |
| varr_1024 | 0x100000 | l20 | `0f900000 fc200000` |
| varr_2048 | 0x200000 | h4 = bit 21 | `0f800000 fc200010` |
| varr_4096 | 0x400000 | h5 = bit 22 | `0f800000 fc200020` |
| varr_32768 | 0x2000000 | h8 = bit 25 | `0f800000 fc200100` |
| varr_65536 | 0x4000000 | h12 = bit 26 | `0f800000 fc201000` |
| varr_1048576 | 0x40000000 | h16 = bit 30 | `0f800000 fc210000` |

(The stride is 1024 × the array's dwords, so bits 27-29 and 31 have no word yet; their
place follows from the field being contiguous, **usse1-fit**.) Destinations seen: r124
(the internal register i0's alias) and pa10-pa29 (`03400004 fca00002`, `limm pa26, #4`:
bank 2 = pa in the destination slot) (**corpus**). The words in the table are sgx2-asm's for
the text (the compiler's set skipinv, h23, too).

### Bitwise: and, or, xor, not, shl, shr, asr

From the rewrite set (**rewrite**): the operation is the one the stock compiler was asked for, the
words decode with the SGX545's bitwise classes (**usse1-fit**); the compiler's words also set
skipinv (h23):

| UniFlex op | word (sgx2-asm, from the text; vec4 `p OP q` into gl_Position) | text |
|---|---|---|
| AND | `a0000200 50003001` | `and o0, pa4, pa0 [rpt=4]` |
| OR | `a0000200 50003009` | `or o0, pa4, pa0 [rpt=4]` |
| XOR | `a0000200 58003001` | `xor o0, pa4, pa0 [rpt=4]` |
| NOT | `a0000000 58013801` | `xor.inv o0, pa0, #0 [rpt=4]` (not = xor with ~0) |
| SHL | `a0000004 60003001` | `shl o0, pa0, pa4 [rpt=4]` |
| SHR | `a0000004 68003001` | `shr o0, pa0, pa4 [rpt=4]` |
| ASR | `a0000004 68003009` | `asr o0, pa0, pa4 [rpt=4]` |

- Classes and sub-op: 0x0a h3 = 0 and / 1 or, 0x0b xor, 0x0c shl, 0x0d h3 = 0 shr / 1
  asr; h11 inv (src2 inverted). As the SGX545 (**rewrite**, **usse1-fit**). rol (0x0c h3)
  and rlp (0x0e) weren't asked for; UniFlex has no rotate.
- Operands: dst l21-27 + bank h0-1 (o = 1, pa = 2, r = 0: `e0000600 50810008` is
  `or r0, sa12, #0`), src1 l7-13 + bank l30-31, src2 l0-6 + bank l28-29, sa = bank 3
  (`rb_k`: `e0000500 50803001`, `and o0, sa10, pa0 [rpt=4]`, k in sa10). For the shifts src1 is
  the value and src2 the count (`p << q` is `shl o0, pa0, pa4`, p in pa0, q in pa4)
  (**rewrite**).
- **Difference: h12-15 is a repeat count, without h21.** The SGX545 reads h12-15 as a
  write mask unless h21 (rcnt) is set. Here h21 is never set and h12-15 = components - 1:
  0 for `p.x OP q.x` (`50800002`), 1 for `.xy` (`50801002`), 2 for `.xyz` (`50802002`), 3
  for a vec4 (`50803001`), each a single instruction over that many consecutive
  registers (**rewrite**: rb_x, rb_xy, rb_xyz, rb_vec4). The compiler's own moves agree:
  `or pa0, pa8, #0` with h12-15 = 7 copies two vec4s in c3 `fn_call` (**corpus**). The
  text above writes it `rpt=n`; the SGX545 disassembler prints `mask=n-1`.
- Immediate sources (#n in src2 with the SGX545's 16-bit compressed immediate and rotate
  in h4-10) don't appear: the compiler's only immediate here is `#0` in moves and `not`.
  Whether USSE2 keeps the SGX545's immediate compression is **unconfirmed**. An immediate
  UniFlex source (type 5) on a rewritten AND doesn't reach the instruction either: values
  1 and 2 compile to `and pa0, sa10, pa0` with the value placed in a secondary attribute
  (`e0000500 50800002`), and larger values (0xff and up) fail to compile (**rewrite**,
  2026-12-10). So the compiler can't show the immediate form; the instrument has to.
- The compiler's scalar and vector register copies are `or d, s, #0` (0x0a, h3 = 1, src2 =
  #0, i.e. bank 2 + extension h16): 60 of the 71 class-0x0a words (**corpus**). The
  SGX545's `mov` (class 0x05) isn't used; class 0x05 here holds 19 words the SGX545
  tables mostly don't decode, so `mov` is **unknown** on USSE2 and the microkernel's moves
  can be `or #0`.

### Integer add and multiply: imae, ima16, ima32

No GLSL ES 1.00 integer operation reaches the integer ALU: `int` math compiles to float
operations (u1 `vi_*`: `int(p.x) + int(q.x)` is truncations and a float add) (**corpus**),
and UniFlex has no integer add. The compiler's address arithmetic does use them
(**corpus**), decoding with the SGX545 layout (**usse1-fit**: dst = src0 × src1 + src2); the
compiler's own words also set skipinv:

| word (sgx2-asm, from the text) | text | where |
|---|---|---|
| `b000480a a8020886` | `imae.sgn pa0, pa1, #16, sa10 [t2=u32]` | index × 16 bytes + the array's offset (u1 `vst_tmp`) |
| `5346b6d1 a8430086` | `imae pa26, pa26, g45, g17 [nosched t2=u32]` | secondary program: scratch base from the instance (u1 `vld_tmp`; g17 is the per-instance stride on the SGX545 too) |
| `a01f0d00 a8000082` | `imae pa0, r124, pa26, pa0 [t2=u32]` | stride (from `limm r124`) × instance + base |
| `a01f0500 d0000002` | `ima32 pa0, r124, pa10, pa0` | the same when the stride passes 16 bits (u1 `varr_1048576`, `varr_2048`) |
| `b03f010a a00a0842` | `ima16.sgn idx1, r124, #2, sa10 [f1=u8]` | uniform array index into idx1 (c3 `vix_a`) |

So an add is `imae d, a, #1, b`, as the open microkernel writes it on the SGX545
(**usse1-fit**; the `#1` form itself isn't in the corpus).

### test and testmask

Class 0x09 writes a predicate, 0x0f a mask (**usse1-fit**: all 142 words). The condition
fields (h7 combine, h8-9 zero, h10-11 sign), the ALU op (l14-19) and the predicate
destination (h2-3) are where the SGX545 has them, and each GLSL comparison gets the
SGX545's condition (**corpus**):

| shader (u1 `vsel_*`, c3 `fl_*_y`) | h10-11 sign | h8-9 zero | h7 combine | condition |
|---|---|---|---|---|
| `a > b` | 2 | 2 | 1 | gt |
| `a >= b` | 2 | 1 | 0 | ge |
| `a < b` | 1 | 2 | 1 | lt |
| `a <= b` | 1 | 1 | 0 | le |
| `a == b` | 0 | 1 | 1 | eq |
| `a != b` | 0 | 2 | 1 | ne |

The testmask and the test of one comparison carry the same condition fields; the rest of
each word is the same across the six.

- The ALU op is `fsub` (0x0e) for float compares; `test.and.ne p1, #0, #0` (c3
  `dc_always`, `a00c0000 488b0285`) shows the bitwise group (op 0x30) is there too
  (**corpus**).
- Destinations: p0 for branches, p1 for discard with the inverted condition (u1 `fdisc`:
  `if (a.x > b.x) discard` is `test.fsub.le p1`) (**corpus**), as on the SGX545.
- h12-15 holds 0, 4, 8 or 12 in test words (and the SGX545 tables read it as a write
  mask with `chan` in h4-6). What it means on USSE2, given the bitwise classes' repeat
  count, is **unknown**; the compiler's branch tests use 8 or 12.

### gl_FrontFacing: special register g16, bit 0 (oracle, 2026-12-19)

**Status: spec side. Nothing here has run on the GPU.** Twelve fragment shaders in
`gen.py`'s `facing` family (the spec-side workspace): `gl_FrontFacing` in a `?:`, an
`if/else`, `!`, `== false`, `== true`, `&&` with a uniform compare, and `if (...)
discard`, with varying, uniform and literal arms and mediump/highp, plus the same
shaders without it. Everything below is **oracle** (the compiler's words); the meaning
of g16 is the SGX545 **capture** in [ISA.md](../../ISA.md) "Fragment shaders".

**The bit comes from special register g16, bit 0, tested by the program's first
word.** Every shader that uses `gl_FrontFacing` starts with the same class-0x09 test,
`test.and.ne p0, g16, #1` (`600c2801 488b0281`); none of the same shaders without it
has it. With the test layout above the word is bitwise AND (ALU group 0x30), condition
nonzero/AND (ne), src1 the special register g16 (number 0x50 on the c/g bank), src2
immediate #1 and destination p0; h12-15 = 0 and h4-6 = 0. The word is byte-identical
in all eight 10-word forms (`facing-head`: 8 variants, 8 distinct values, every bit
const, no `warn:`) and the 1.17 compiler emits it too (h22 nosched set). **The source
is not an iterated input and no per-draw value is in the test**: the USP list A and
the PA count are the same with and without `gl_FrontFacing` (a varying keeps its
`[4,0,1,4,2,2]` entry and PA count 2; a varying-free shader keeps `[12,0,11,4,4,1]`
and PA count 1), and the test has no sa operand, unlike the SGX545's captured DDK
(which XORed g16 with a per-draw sa9). That g16 bit 0 is the facing bit on the SGX544
as on the SGX545 is **probable** until hardware; the compiler's use of the word is
**confirmed** over the family.

**The compiler materializes the bool and tests it a second time.** After the g16 test
the stock compiler emits a six-word sequence (classes 0x07, 0x0f, 0x01, 0x0a) that
selects between two SA values into internal register i0 (r124) with p0, writing i1
(r125) as well. The two SAs are not the shader's uniforms or literals: their numbers
move with the shader's own constants (sa14/sa12, sa16/sa14 and sa18/sa16 in three
shaders), and the secondary update program writes those same pair numbers to pa (its
first two words in `ff_only`, `ff_sel` and `ff_sel2` write pairs 7/6, 8/7 and 9/8),
which are the main program's sa (**probable**, three shaders; the secondary program's
pa->sa mapping is the hardware finding in [ISA.md](../../ISA.md)). A second class-0x09 test then compares
i0 with a hardware constant and writes the predicate the if-converted store uses:
`test.fsub.ne p0, r124, c0` for the positive form, `eq` against c0 for `== false`,
`eq` against c2 for `== true`; `!gl_FrontFacing` swaps the two source operands
(`ne c2, r124`). Fieldmap over that word, `facing-test` with labels `eq` (0 ne, 1 eq)
and `c` (the constant number), prints `eq[0..0] at h8-h8`, `eq[0..0] at h9-h9
(inverted)` and `c[1..1] at l1-l1` (no `warn:`, two values each, **probable**): the
zero-test field h8-h9 takes 1 for eq and 2 for ne as in the compare table, and l1 is
bit 1 of the src2 number. So the compiler treats c0 as 0.0 and c2 as 1.0 on USSE2
(highp `u.x > 0.0`, `u.x > 1.0` and `u.x > 2.0` name c0, c2 and c4; the SGX545 table
puts 1.0 at c3). `facing-inv` shows the `!` form's operand swap and `facing-disc`
prints `pd[0..0] at h2-h2`: `if (gl_FrontFacing) discard` writes the keep predicate
to p1 with the eq condition, the same test as `== false` writing p0 otherwise.

**What the driver and PDS must provide.** Nothing for the facing bit itself: g16 is an
internal special register and the test uses an immediate mask, so no iterated input,
PDS value or per-draw constant is needed. The program does need the compiler's bool
materialization: its two SA slots are written by the secondary update program (the
driver must run it and let its pa outputs feed the main's sa, as for any secondary
update), and the main uses internal i0 and i1 and one temporary (r0 or a pa register).
A shader whose result depends only on `gl_FrontFacing` and constants (`gl_FragColor =
vec4(gl_FrontFacing ? 2.0 : 3.0)`) is split differently: the compiler moves the select
into the secondary update program and the main is one `or pa0, saN, #0` with no g16
test; the 1.17 compiler makes it identical to a uniform-bool select. Whether the
hardware re-runs the secondary update program per primitive or once per draw decides
whether that split is right for a two-sided draw (**open**; hardware test).

### Branches: br, call, lapc

Flow-control group (h20-22 = 0), as the SGX545 (**usse1-fit**): op h6-8 (0 ba, 1 br,
2 lapc, 5 nop), predicate h24-26 (0 always, 1 p0, 5 !p0 in the corpus), h9 link (call),
h23 syncend. One difference:

- **The target is 20 bits, l0-19, signed, relative to the branch itself.** Backward
  branches have l18-19 set, which the SGX545's 18-bit field leaves out: sgx2-asm writes
  `(p0) br #-6` as `000ffffa f9000040` (l0-19 = 0xffffa). In u1 `vloop_n`
  (`for (i = 0; i < 64; i++) { if (i >= n) break; x += p * q; }`) (**corpus**) the loop
  starts with a `test.ge` of `n` against the counter into p0 and a predicated forward
  branch of +6, which lands on the first instruction after the loop; the body follows;
  the loop ends with a `test.lt` of the counter against the constant 64 into p0 and a
  predicated branch of -6, back to the first test.

  Every forward and backward target in the corpus lands on the instruction the shader's
  control flow needs, counted from the branch's own index (**corpus**: c1 `loop4`,
  `loop_dyn`, c3 `lp_*`, u1 `vloop_*`). 20 bits of instructions cover 8 MiB, the
  `USE_CODE_BASE` window spacing the plan gives for the SGX543/544 (§1.5), where the
  SGX545's 18 bits cover 2 MiB (**guess** that this is the reason; whether the
  hardware sign-extends from bit 19 is for stage 4).
- Call and return (c3 `fn_call`, **corpus**): `000ffff7 f8000240` is `br #-9 [link]` (h9)
  to the function at instruction 0, which ends with `lapc` (`00000000 f8000080`). The
  program's entry is then not instruction 0 (the function comes first); where the HW
  result records the entry is **unknown**.
- `(!p0) br #6 [syncend]` (`00000006 fd800040`, c3 `tx_dep_if`) shows h23 (**corpus**).
- `ba` (absolute): not in the corpus (**unknown** on USSE2). `setl` and `savl`: settled on
  the hardware ("Round 2" below).

### Loads, stores and fences: ld, st, wdf

Classes 0x1d and 0x1e with the SGX545's fields (**usse1-fit**: all 106 words): dst
l21-27 (bank h7: r or pa), base l14-20 with bank h2 + h18, offset in the src1 slot,
data (st) in the src2 slot, h10-11 mode, h4-5 size, h12-15 repeat count - 1, h0 DRC,
h21 moe, h22 nosched on stores. The words below are sgx2-asm's for the text; the compiler's
stores and loads also set skipinv (h23).

| word (sgx2-asm, from the text) | text | shader |
|---|---|---|
| `e0000500 f024f404` | `st.l.d sa0, sa10, pa0 [moe rpt=16]` | u1 `vld_tmp`: `vec4 m[4] = {p, q, r, t}` stored in one instruction, 16 dwords from pa0 |
| `a0000002 f0240404` | `st.l.d sa0, pa0, pa2 [moe]` | u1 `vst_tmp`: one dword to a computed offset |
| `a0005000 f0260404` | `st.l.d sa1, #32, pa0 [moe]` | c3 `ix_comp`: immediate offset |
| `e0400500 e8251484` | `ld.l.d pa2, sa0, sa10 [moe rpt=2]` | u1 `vst_tmp` |
| `e0800800 e8251485` | `ld.l.d pa4, sa0, sa16 [drc=1 moe rpt=2]` | u1 `vst_tmp`: the second DRC |
| `a0000000 e8070004` | `ld.a.d r0, sa0, #0` | k_mem `vkm_0_1`: a float constant from memory |
| `60000000 e8071034` | `ld.a.q r0, sa0, c0 [rpt=2]` | k_mem `vk_odd`: a vec4 constant from memory |
| `00000000 f9200000` | `wdf` | after every load, before the first use |
| `00000000 f9200001` | `wdf [drc=1]` | after the drc=1 loads |

- Modes: `l` (h10-11 = 1) for temporary arrays, base sa0 or sa1 (the scratch address the
  secondary program computes); `a` (0) for constants in memory, base sa0 (**corpus**).
- Loads alternate DRC 0 and 1 and each DRC gets its own `wdf` before its data is used
  (u1 `vst_tmp`), as on the SGX545 (**corpus**). `wdf` is the other group's op 1
  (`f9200000`), the SGX545's word exactly.
- **Difference: size 3 (`q`) is used.** The SGX545's assembler rejects size 3. Here a vec4
  constant loads with `ld.a.q` and repeat 2, then one vector move copies four dwords to
  the output, so size 3 is most likely a 64-bit load into two registers (**corpus**; the
  hardware agrees, "A load of two dwords").
- Address arithmetic: on the SGX545, `ld.a.d #i` reads base + 4·(i + 1) (ISA.md,
  hardware). For the SGX544 it is **unknown**: the compiler reads a lone constant with
  `#0` and stores array elements at byte offsets from imae (index × 16), which fits
  either base + offset or the SGX545's rule with an adjusted base. Stage 4's store test
  settles it: `st.a.d` to a probe page with offsets #0 and #1.
- `st.a` (absolute store), `ld`/`st` sizes `b` and `w`, the range form (h6), pre/post
  increment (h8, h9) and `idf`: not in the corpus (**unknown**).

### Indexed addressing (oracle, 2026-12-16)

How the stock compiler does a dynamic array index, as the words say. The shaders: a
uniform vec4, float and int array `u[4]`/`u[8]`/`u[16]` read at a uniform `int` and at
a value derived from a varying; temporary arrays `vec4 m[4]`, `float m[4]`, `float
m[8]`, `float m[40]`, `float m[640]` and `vec3 m[4]` read and written at a running
index; `mat4 m[2]` indexed; `vec4 v[i]`; mediump and highp. The family is `gen.py`'s
`indexed()` (`idx_ua`, `idx_tmp_v4`, `idx_tmp_f4`, `idx_twr`, `idx_v_ua`).

- **The index register is `idx1` (`i1`).** Every index the compiler builds goes to
  `idx1`, by `ima16`; an index held in a uniform's int also lands there (`ima16.sgn
  idx1, r124, #2, sa10`). **probable** (one index register seen; none in `idx0`).
- **An indexed operand is bank `011`** — the disassembler's `idx`, l7-9 — **and its
  number bits (l0-6) hold index register × 16 + offset**: the index register in l4-5,
  the constant offset (0-15) in l0-3. This is the SGX545's `#dst.ix`/`#src.ix`
  (`IB << (w-2) | (K-1) << (w-3) | OFF`) carried over, **usse1-fit**; the compiler's
  words fit it (`idx1` reads have l4-5 = 2, an offset of 4 moves l2 in the words that
  differ only there). **probable**.
- **What the compiler indexes.** A class-0x00 fma source that reads `sa` (a uniform
  array element): `u[i]`, `u[16]` and float and int arrays, in the fragment and the
  vertex stage. The src1 of a class-0x01 word that names `sa` with `nosched` (h22),
  used for the float temporary arrays (`float m[40]`, its write). Never a
  destination, never `pa`, and a `vec4` temporary's element is not read that way (it
  is `ld.l.d`ed, below). **probable** (no other indexed form seen in any of the
  shaders above).
- **The index is an element counter shifted into the slot's units** by `ima16`'s
  immediate, with the array's base SA added. A uniform vec4 array indexed from a
  uniform `int` gives `ima16.sgn idx1, r124, #2, sa10`; from a varying-derived value
  held in a float temporary array it also gives `#2` (the `a * ua[int(b.x)]` shape,
  float `m[4]`'s index even though its elements are dwords); a temporary `vec4`
  array's element is `ima16 dst=1, src0=124, src1=2, src2=5, ...` and its float
  `imae.sgn pa0, r124, #16, sa9`. **probable**: the slot's own units are not run.
- **Temporary arrays are memory, not a register window.** A `vec4 m[4]` read or
  written at a running index has all its elements stored to the scratch with one
  `st.l.d` of `rpt=7` (`e0004480 f0a47404`; the write-then-read shader stores two
  arrays, in two), the running index is made an integer through a class-0x00 word
  that reads `ffract` (`00033060 40830d8e`), and `imae` (index × 16 bytes + the
  scratch base `sa0`, `b000480a a8820886`) and `ld.l.d`/`st.l.d` reach the element.
  A `float m[40]` is the same with `imae`/`st.l.d` per element and no `ld` before
  the scratch base is known. **probable**: how the class-0x00 word and `ffract` make
  an `int` is **open**.
- **Not settled.** (a) The unit of an indexed `sa` operand: whether `idx1` reads the
  element in dwords (the byte-offset reading, matching the scratch `imae`) is not
  run, so a "sa[idx1+c] reads the c-th dword of the i-th element" statement is a
  **guess**. (b) The probes for (a) (a class 0x00 vector word with its addend
  `sa[idx0+off]`, answered by the exponent of 2.0 read back) could not be assembled:
  `sgx2-isa-encode.h` has no `IX` case for the float classes' src1/src2, and the
  local `sgx2_isa_asm.c` build in use miscompiles the indexed-operand test, so the
  assembler needs a fix in class-file code before the probes can run. (c) The
  sweeps that would decide the fields (the bank, the index register, the offset)
  need indexed words differing in nothing else, which the compiler's register
  allocation has not yet allowed; tools/usse2/manifests/ holds them once written.

**The minimal sequences, as proposed (not run; see (b)).**

- read `sa[base + i*4 + c]` (the c-th dword of a vec4 element, `i` in a temp):
  `ima16.sgn idx1, rI, #2, saB`, then the class-0x00 word with `sa[idx1+c]` in its
  vector form (lane 0, the `.vy` form, so its addend slot takes it).
- write `r[base + i*2]` and read it back: `imae.sgn paA, paI, #16, sa10`,
  `st.l.d sa0, paA, paV [moe]`, `wdf`; `imae.sgn paB, paI', #16, sa10`,
  `ld.l.d paR, sa0, paB [moe]`, `wdf`.
- read `sa[base + i]` (a float): `ima16.sgn idx1, rI, #1, saB`, then
  `sa[idx1+0]` as the vector word's lane-0 source.

### MOE: smlsi

`smlsi` (MOE control group, h20-22 = 1, op h24-26 = 2) brackets repeated and swizzled
operations: `01010101 fa100000` `smlsi #1, #1, #1, #1`, `01014401 fa100002` with a
swizzle on src1 (h1), `0201ffff fa140000` `smlsi #2, #1, #-1, #-1 [nosched]` (h18)
(**usse1-fit**, **corpus**: 10 words). The microkernel's repeated loads and stores need
the increments set the way they run; the open microkernel already does this on the
SGX545.

The low word is a byte per operand: dst b24-31, src0 b16-23, src1 b8-15, src2 b0-7, each a
signed increment unless its swizzle flag (h3 dst, h2 src0, h1 src1, h0 src2) is set;
`00000001 fa100000` is `smlsi #0, #0, #0, #1`. On loads and stores with `[moe]` the
hardware probes in "Loads and stores from a pixel task" and sgx2-spilling.md (fourth
round) give: the base (src0) steps by its increment per iteration, 1 at task start; an
increment of 0 holds it; the offset never steps, immediate or register; the data (a
store's src2) and a load's destination step by theirs. The emulator (`tools/sgxemu`,
`usse2.c`) keeps the four increments per task from the last `smlsi`, applies them to
`[moe]` loads and stores only, and stops a task on an `smlsi` with a swizzle flag or a
nonzero limit, which it doesn't model.

### Register numbering by class: pairs or single (C 2026-12-14)

Some register fields count **pairs**, where field n is r(2n); others count single registers,
where field n is rN. The compiler's own words are consistent under either reading, so only
the hardware tells them apart. Each probe loads r1 and r2 with different values and uses
field 1 (the spec-side workspace, README.txt there). All gave one value on 4096/4096 pixels, with
no faults.

| Class | Source fields | Destination field |
|---|---|---|
| fma (0x00) | pairs | pairs ("fma on hardware") |
| test (0x09), bank r, float op (fsub) | pairs; it compares **lane 0 only** | (writes a predicate) |
| test (0x09), bank r, integer or bitwise op | **single** (2026-12-20, below) | single |
| test (0x09), bank o | **single**: field 1 is o1 | |
| testmask (0x0f), float op | pairs: field 1 read r2 | pairs: field 1 wrote r2 |
| testmask (0x0f), and | **single** (2026-12-20, below) | single |
| ima16 (0x14), imae (0x15), ima32 (0x1a) | single | single |
| pack (0x08, `001d8002 40800c3d` form) | pairs | **single**: field 1 wrote r1 |
| or (0x0a), limm (0x1f) | single (every probe's readback) | single |
| smp (0x1c), ldr | pairs (compiler and earlier runs, not this sweep) | pairs (ldr) |

- **test's lane:** `t_laneA` (lane 0 false, lane 1 true) gave false, and `t_laneB` (lane 0
  true, lane 1 false) gave true. So the predicate comes from lane 0, r(2n), alone.
- **testmask's true value is 1.0** (0x3f800000) with this word (h4-5 = 2), not an all-ones
  mask.
- **The bank decides, not only the class:** test reads o1 for field 1 in bank o but r2 in
  bank r. How pa, sa and the other banks number under each class is open, and so is whether
  fma's o destination counts pairs.
- **Integer ops count single registers in all three classes**, as the SGX545 does.
- **So do the integer and bitwise ops of test and testmask** (hardware, 2026-12-20). The probes
  above used the float subtract alone. `UK_TEST_PROBE=1` builds a microkernel that asks the
  question in its init task, each form with the registers set so that the two readings give
  opposite answers, then the other way round. Three loads gave the same:
  - and (r4, and r5, an odd one), xor with an immediate and with a register, isubu16, isub16,
    iadd32 and shl: all eight by the single registers, none by the pairs;
  - the destination of `test.isubu16.ne p0, r6, r4, #1` with r4 = 9: r6 = 0xffff0008, r12
    untouched. The low half is the result, and **the upper half came back as 0xffff**: a
    handler that uses the result as 32 bits has to mask it. isub16 wasn't measured for this;
  - `testmask.and.ne.dword r6, r4, r4` with r4 = 1 and r8 = 0: r6 = 1, r12 untouched. The true
    value is 1 here, not 1.0;
  - the control, `test.fsub.lt` with fields 4 and 6, was false both ways round, which fits
    neither reading. Why the float test behaves differently in this task isn't known. The
    microkernel has none.
- **Fields 124-127 are the internal registers in a pair-numbered class too.** A testmask
  with destination field 126 wrote 1.0 into the register that `limm r126` and `or o0, r126`
  address (i2). That is not r252: the pair rule doesn't apply to this range. Confirmed
  (`tm_dst_i2`: limm sentinel 0x33333333, read back 0x3f800000 on 4096/4096). Fields 124-127
  of the other pair-numbered classes are probably the same (**inferred**).
- **The 0x05 select, as rewritten** (the spec-side workspace): the compiler's fif select
  `dfd41b85 28c40010` with l21-27 moved from 126 to r10 left r10 unchanged. With mask
  0xffffffff, o0 was 0xffffffff; with mask 0, o0 was 0. So the rewrite did not select into
  r10. Its value operands were never set, and the word may need its condition in i2 (the
  compiler's own choice), not in an ordinary register. **Open.**

### Control flow from the compiler (C 2026-12-14)

The class table above says the test classes (0x09, 0x0f) and the special class's branch
forms keep the USSE1 layout. This section checks that against the stock compiler's own
output on forms the old corpus did not cover, and reads what is new. One construct per
shader, families changing one property at a time, in
the spec-side workspace (`f_if.glsl`, `f_loop.glsl`, `f_disc.glsl`, `f_sel.glsl`,
`f_cmp.glsl`, `f_whilef.glsl`, outputs `o_if` to `o_whilef`): 42 test/testmask words, 11
branch words, 26 nops. Bodies are three ops each and conditions read uniforms and
varyings, so nothing folds. **corpus** and **usse1-fit** are this page's own kinds;
nothing here is hardware.

**What the compiler emits per construct.**

| construct | words | branch? |
|---|---|---|
| `if`, `if/else`, nested `if` (two levels), `?:` | a **testmask** (0x0f) writes a per-lane mask, then a select word | no |
| nested `if` (three levels) | a **test** (0x09, p0) for the outer condition and one `(!p0) br`; the two inner conditions stay testmasks | yes |
| `for`, constant count (2, 4, 8) | a **test** (p0) at the bottom and `(p0) br` back to the head | yes |
| loop with `break` on a uniform | a **test** (ge) + `(p0) br` past the end at the head; a **test** (lt) + `(p0) br` back at the bottom | yes |
| `while`, uniform bound | an entry **test** (lt) + `(p0) br` into the loop; a zero-trip exit (unconditional `br` past the end, vertex; `(!p0) br` to the last instruction, fragment); a bottom **test** + `(p0) br` back | yes |
| `discard` | a **test** writing p1 with the inverted condition, then a nop placeholder | no |
| `any` / `all` of a compare | a **testmask**, the same six conditions as the scalar compares | no |
| `step` | a **testmask**, aluop 2, ge | no |
| `sign` | no test word at all: class 0x07/0x08 moves and class 0x01 ops | no |

The `if` family is if-converted: the select word after the testmask is a class 0x05 word
in `fif`, `fifelse` and `fnest2` (h27-31 = 0x05) and a class 0x07 move in `fsel` and
`fbranch_vice`. Class 0x05 is the move class the bitwise section calls unknown on
USSE2, so the select's own fields are not read here. A `?:` in the vertex stage is
read in the float section ("0x07: the `?:` select"): a testmask, copies of the arms
and two 0x07 selects, with no predicate. Flipping the condition changes only
the testmask's condition bits: `fif` (gt) and `fif_not` (le) differ in the testmask only,
with the same select word `dfd41b85 28c40010` in both; the same holds for `fifelse`
against `fifelse_swap` and for `fnest2` against `fnest2_flip`. The loop-count sweep
(2, 4, 8) changed nothing in the branch words — `000ffff9 f9000040` in all three — so
the count lives in the body, not the branch; that sweep proves nothing about the count
and says only that the branch is count-independent.

**Predicates.** A test (0x09) writes its predicate destination h2-3: p0 in the 13 words
that guard a branch, if or loop, and p1 in all 4 discard words, with the inverted keep
condition (`if (a.x > b.y) discard` writes le, keep = !(a > b)). A testmask (0x0f) never
writes a predicate — h2-3 reads 0 in all 25 — its mask goes to the dst slot. A branch
reads its predicate in h24-26: 0 unconditional (1 word, `fwhile`'s exit), 1 p0 (8 words)
or 5 !p0 (2 words, `fwhile_f`'s entry and `fnest3`'s outer if); the disassembler's pred
table covers all three. The condition fields are the SGX545's: h7 combine (1 AND, 0 OR),
h8-9 zero (1 zero, 2 nonzero), h10-11 sign (1 set, 2 clear), and the six GLSL comparisons
map onto the SGX545's six conditions exactly — lt = set/nonzero/AND, le = set/zero/OR,
eq = none/zero/AND, ne = none/nonzero/AND, gt = clear/nonzero/AND, ge = clear/zero/OR
(the six testmasks of `f_cmp.glsl` share one low word and move only these bits).

The fieldmap over that family, each field varied alone over the six comparisons:

    s: 6 variants, 3 distinct values, class 0x0f
      h7   varies
      h8   varies
      h9   varies
      h10  s[0]
      h11  s[1]
    fields:
      s[0..1] at h10-h11
    confounders: h7 h8 h9
    note: fewer than 4 distinct values; call the fields probable

    z: 6 variants, 2 distinct values, class 0x0f
      h7   varies
      h8   z[0]
      h9   ~z[0]
      h10  varies
      h11  varies
    fields:
      z[0..0] at h8-h8
      z[0..0] at h9-h9 (inverted)
    confounders: h7 h10 h11
    note: fewer than 4 distinct values; call the fields probable

    m: 6 variants, 2 distinct values, class 0x0f
      h7   m[0]
      h8   varies
      h9   varies
      h10  varies
      h11  varies
    fields:
      m[0..0] at h7-h7
    confounders: h8 h9 h10 h11
    note: fewer than 4 distinct values; call the fields probable

Each run is the only field in its range with no `warn:`, so the positions are the
SGX545's; the sign field has three distinct values and the other two have two, so by the
tool's rule these are **probable**, not confirmed. The zero run's h9 line is the label's
artifact: zero takes only the values 1 and 2 in these comparisons, so its two bits are
complements and the second line is the same field.

**The ALU op (l14-19)** takes two values in these words: fsub (14) for the float and int
compares and the `while` and `for` counters of `ffor2`/`ffor8`/`fwhile`, and alu02 (2)
for the `fbrk` counter tests, the `fnest2`/`fnest3` outer tests and `step`. The SGX545
table names no op for 0x02, and the SGX545 corpus's loop counters used it too. No
property varied moved it alone — `ffor2` and `ffor8` use 14 where `ffor4` uses 2 — so
which compare gets which op is the compiler's choice, not a field. h12-15 holds 8 or 12
in these 42 words (the old corpus also had 0 and 4), with no pattern; chan h4-6 holds 0,
1 or 2, and 2 in every testmask — both still **unknown**, as above. h4-5 = 2 in all 25
testmasks is the SGX545's dword type, its only corpus type.

One oddity, recorded and not chased: `fnest2` writes p0 with the test at word 5, and no
branch reads it — the two select words' pred field is 0. Either the p0 is dead or the
class 0x05 word reads it through a field this page does not decode. **open**.

**Branch targets.** The listing's index column is decimal (usse2c writes `%04u`), one
line per 64-bit instruction, and `main N` counts those lines. A br's 20-bit signed target
l0-19 counts **instructions**, **relative to the branch's own index**, sign-extended from
bit 19. Every back-edge lands exactly on the loop head: `ffor2/4/8` br@9 -7 → 2 (the
fadd); `fbrk` br@11 -9 → 2 (the test); `fwhile` br@13 -7 → 6 (the fadd); `fwhile_f`
br@11 -7 → 4 (the fadd). Forward targets land on the instruction past the end — `fbrk`
br@3 +9 → 12 of a 12-instruction program; `fwhile` br@3 +11 → 14 of 14; `fnest3` br@11
+21 → 32 of 32 — or on the last instruction itself, `fwhile_f` br@1 +12 → 13, the color
pack. "Past the end" is the compiler's exit for a loop whose result is already in its
destination register; `fwhile_f`'s zero-trip branch instead lands ON the pack, so past
the end is not the only forward target. A 32-bit-word reading is ruled out: the odd
back-edges (-7, -9) would land mid-instruction. This confirms the reading above ("relative
to the branch itself") and the hardware table ("relative to the branch, sign-extended
from bit 19"). One caveat for the tools: the disassembler reads the IDX column as hex, so
for programs of ten instructions or more its printed target is off (`fbrk`'s br at index
11 prints -> 8 where the true target is 2); the check above is by hand on the decimal
indices. The `ba` form was not exercised: no shader here calls a function.

`fnest3`'s false path (c <= 0.25) jumps past the epilogue that writes gl_Position (words
30-31, the same two vmov words `fif` ends with). Whether that is correct for a shader
whose output is written only there is a dataflow question this page does not answer, and
the class 0x05/0x07 words between 12 and 31 are not decoded here. **open**.

**discard.** `if (cond) discard` compiles to a test writing the keep predicate **p1**
with the inverted condition, then a nop placeholder:

| shader | condition (keep) | h10-11, h8-9, h7 | aluop |
|---|---|---|---|
| `if (a.x > b.y) discard` | le | 1, 1, 0 | 2 |
| `if (a.x < b.y) discard` | ge | 2, 1, 0 | 2 |
| `if (a.x == b.y) discard` | ne | 0, 2, 1 | 2 |
| `if (u.x > 0.5) discard` | le | 1, 1, 0 | 14 |

Then `00000000 f8000140` (nop, h18 clear, h8 set) at index 1, then the color computation
and pack. No instruction in the compiled program kills a pixel. On the SGX545 the
draw-time builder replaces the discard nop with `atst8` predicated on p1 and splits the
program into two phases (ISA.md); the same division of labour is the natural reading
here, though the A31 driver's finalizer is not observable from this harness.
**probable**. The the stock compiler parameter block marks the shader: word 0 is `0x00020924` in all
four discard shaders and `0x00020104` in every non-discard one — bits 5 and 11 (0x820),
the same two bits ISA.md records for the SGX545's compile flags (b5 = visibility
feedback, b11 = discard). **corpus**.

**On the tablet (2026-12-18, sgx2-vector.md "Tablet results").** Our compiled form (the
one-lane `test.fsub.ge p1` and the feedback nop) drew every pixel of a quad whose left
half has p1 false: the p1 test is **not** the kill (**hardware**). The SGX545's atst8 word
at the nop (`f0000184 f9300406`, p1, its sa operands written by limm first) did not kill
under ISPA pass type 0 either (**hardware**), and under pass type 4 the job timed out on
both cores (**hardware**, one run). What kills a pixel on the SGX544 was then **not known** (settled below).

**The stock form (capture: stock-mini session 3, 2026-12-18).** A discarding pixel program has two
phases. It opens with `phas.i #<phase 1>, #<temps / 4> [wait=1]` (low word the next phase's
pc in instructions from the code base window, l0-17; high word `fa440100` with the
temporaries in h0-7, the same count as the DOUTU's); phase 0 runs up to the keep test into
p1 and `(p1) atst8 pa0, pa0, sa3, sa4 [end]` (`f0000184 f9340406`: PRED2 h9-10 = 2, h18
ends the phase, h3 and h6 clear); the nop stays after it, never run; phase 1 is the rest
with no end, and `phas.i #0, #0 [end wait=7]` (`00000000 fa4c0700`) closes the program. No
pcoeff, no depth plane. The draw's secondary loads sa3 = `0x0000e008` and sa4 = 0, and the
ISPA pass type (b25-27) is 4 (punch-through) for the draw; the pixel control word, the PDS
pointers and ISPB are those of an opaque draw (**capture**, the stock driver). sgx2.xml has
the forms (`phas.i`, `phas.i.end`, `atst8`); the compiler emits them (sgx2_compile.c,
above `s2_finish`) and the uploader relocates word 0's target.

**Our two-phase form on the tablet (2026-12-18, sgx2-vector.md "Discard on the SGX544").**
The `kill` quad (left half p1 false) drew its middle row as expected: the left 32 pixels
clear, the right 32 red; red is written only in phase 1, so the phase pointer, the phase
change and the kill acted (**hardware**, one run). The whole target was not right (each
half 1024 clear, 1024 red) and the render timed out on both cores, the GPU reset, as the
one-phase P3 under pass type 4 did. The missing piece was the render's pixel-event program,
not the shader: with the stock render's data words (word 4 a task that only ends,
`phas.i #0, #0 [end wait=7]`; word 6 = 0; the third path's DOUTU reading src2 row 1) the same
`kill` program draws the left half clear and the right half red (2048 / 2048) and the
render completes on both cores (**hardware**, sgx2-vector.md "Discard on the SGX544", T2).
So on the SGX544 **a discard is the stock two-phase form above, ISPA pass type 4, and a
render whose pixel event names an end-only task in word 4** (hardware-confirmed). dEQP-GLES2 discard: 25 of 25
(2026-12-20), and the driver has it on (SGX_DISCARD=0: off).

**usse1-fit per form.**

- test (0x09): **yes** — condition, aluop and pdst decode with the SGX545 tables in all
  17 words, and the operand slots decode too (`fdisc_gt` reads pa2 and pa0). Bits the
  tables do not explain: h12-15, chan h4-6, and h18/h19/h0, which the compiler's words
  set but no table names.
- testmask (0x0f): **yes** — the same fields in all 25 words; h4-5 = 2 (dword) in every
  one.
- br (0x1f, op 1): **yes except the target width** — l0-19 (20 bits) where the SGX545 has
  l0-17 (18 bits); op h6-8 = 1, pred h24-26, link h9 and syncend h23 all match. This is
  the page's known one difference.
- ba (0x1f, op 0): not emitted by the compiler in any shader here; the page's note that
  it is unknown on USSE2 stands.
- the nop placeholder: decodes as nop (h6-8 = 5) with h8 = 1; h8 is set in every corpus
  nop (`f8000940`, `f8040140`) and is not listed on the SGX545. An unknown bit, not a
  difference.

The class table's rows for 0x09/0x0f and 0x1f stand as they are.

Two probes are written to be run, not run (the spec-side workspace): `a_pred.txt`, a test
setting p0 then two predicated `limm o0` guarded by p0 and !p0, to settle whether a
predicated limm honours its predicate (expected o0 = 0x111 honoured, 0x222 ignored); and
`b_br.txt`, a forward `br #2` over one `limm o0`, to settle the target units on hardware
(expected o0 = 0x515 for instruction units relative to the branch, 0x222 for 32-bit word
units, a fault for next-instruction relative).

### Vertex programs from the compiler (C 2026-12-15)

**Status: spec side. Nothing here has run on the GPU.** 48 vertex shaders written to
the spec-side workspace (`v_attr.glsl`, `v_out.glsl`, `v_mix.glsl`,
`v_const.glsl`, one compile per file, one property changed per shader; 44 compiled, the
4 failures are our own invalid GLSL constructors), read with `usse2dis` and the USP
headers read with a script in the spec-side workspace and `od`. The fadd/fmul operand fields below are the
page's hardware-confirmed ones ("fma on hardware", "Ops on hardware"); everything else is
**corpus**, and the few places the words do not add up are marked **open**.

**How the attributes arrive.** In pa (the fadd/fmul source banks read 2 = pa in every
attribute word), one register per component as the mask shows — the words read them as
floats, and F32 is inference (the vertex USP has no format field; list A is the fragment
iteration list) — and in declaration order for equal sizes (the mixed-size case below is
different). Each attribute takes a **four-register slot**: attribute *i* starts at pa(4·i)
and uses as many of its slot's registers as it has components. The USP's vertex input
mask says exactly which registers are live:

| shader | attributes | input mask (USP 0x8c) | PA count (0x44) |
|---|---|---|---|
| va1s2 | vec2 | 0x3 = pa0,pa1 | 2 |
| va1s3 | vec3 | 0x7 = pa0-pa2 | 3 |
| va2s2 | vec2, vec2 | 0x33 = pa0,pa1, pa4,pa5 | 6 |
| va3s2 | vec2 ×3 | 0x333 = pa0,pa1, pa4,pa5, pa8,pa9 | 10 |
| va2s3 | vec3, vec3 | 0x77 = pa0-pa2, pa4-pa6 | 7 |
| va3s3 | vec3 ×3 | 0x777 = pa0-pa2, pa4-pa6, pa8-pa10 | 11 |
| va1..va4 | vec4 ×1-4 | 0xf, 0xff, 0xfff, 0xffff | 4, 8, 12, 16 |

The PA count is the highest live pa register plus one, not the sum of the attributes'
sizes: two vec2 attributes fill one 4-register slot each but the count is 6, because
pa2,pa3 (the hole in the first slot) are never read. The words agree — va2s2's fadd reads
papair0 (pa0,pa1) and its fmul reads papair2 (pa4,pa5), so the second vec2 sits at
pa4,pa5. **corpus** (the mask rule and the count rule over 12 shaders; the word reads in
three of them).

Two mixed-size shaders do not follow declaration order. va1s4mix (`vec4 a; vec2 b;
gl_Position = a + vec4(b, 0.0, 0.0);`) has mask 0xf3 = pa0,pa1, pa4-pa7 and va1s3mix
(`vec4 a; vec3 b;`) has 0xf7 = pa0-pa2, pa4-pa7: in both the **smaller** attribute took
slot 0 and the vec4 took slot 1, and the mask is exactly the attributes' registers with
the slots' holes left out. va1s3mix's words fit that layout (its second fadd reads
pa2,pa3 + pa6,pa7: the vec3's z lane over a.zw, the 0.0 lane being the hole at pa3, which
must read 0 — unverified). va1s4mix's do not fit: under the same layout its second fadd
reads pa6,pa7 + pa0,pa1, so it computes a.zw + b.xy where the shader's z,w lanes are
a.z + 0.0 and a.w + 0.0 — the word adds b.xy instead of the zero the layout would put in
the hole at pa2,pa3. **open**: what decides the slot order of mixed sizes, and where
va1s4mix's 0.0 lanes come from.

**What the USP says.** The header fields that matter for a vertex shader (offsets in this
DDK's USP, header 0x8c bytes):

| off | field | what it holds here |
|---|---|---|
| 0x3c | constant SA base | 10 (vertex); the uniform matrix's 16 dwords go to sa10-sa25 |
| 0x44 | PA count | the highest live pa register + 1 (the table above) |
| 0x4e | list A entries | 0 — list A is the fragment iteration list |
| 0x50 | list C records | 16 for a mat4 uniform (one per component); 2 in the point-size shaders (kind-2 records, values not decoded here); 0 otherwise |
| 0x80 | (unnamed) | 0 without constants and without gl_PointSize; 3 with point size; 16 with a mat4 uniform; 19 with both. "uniform components + 3 per point size" and "list C records + 1 per point size" both fit the 24 shaders tried; not told apart |
| 0x82 | input mask bits | the PA count again (the mask's width, not its popcount: va1s4mix's mask 0xf3 has 6 bits set, the field reads 8) |
| 0x84 | output mask bits | always 0x80 |
| after the lists | input mask | ceil(bits/32) u32s: the live pa registers — what the vertex-fetch PDS must load. At 0x8c when the shader has no constants |
| after it | output mask | 4 u32s, always `ffffffff ffffffff 0 0` |

So the USP tells the driver's vertex fetch which pa registers to fill and how many, and
records nothing about the outputs beyond the always-all-ones mask — the TA's words
(output select, TSP) are the driver's to build, as on the SGX545 (ISA.md, "Vertex
shaders"). A vertex shader with no constants puts its input mask at 0x8c, where a fragment
USP puts list A. **corpus** (24 shaders).

**Where the outputs go.** gl_Position is o0-o3 and the varyings follow it in o registers,
as on the SGX545 (ISA.md: position o0-o3, then the sets in order, point size last).

- A **computed** output is written by an ALU word whose destination bank (h0-1) is 1 = o,
  the pair number in l22-27: vo_v4attr (`v = a + b`) writes o4-o7 with two fadds (pairs 2
  and 3), vo_v2 (`w = a + vec4(1.0)`) writes o8-o11 (pairs 4 and 5), vo_v3sets writes
  o8-o15 (pairs 4-7) for its two computed varyings while its pass-through `v` gets no
  word. The varyings' output registers follow the order the varyings appear — position
  o0-o3, then each varying in turn, as on the SGX545 (ISA.md: position o0-o3, then the
  enabled sets in order) and as the page's 0x07 confirmation that the vmov
  destination-slot field counts varyings 1,2,3,4 in order of appearance implies. Where a
  pass-through varying's value comes from is **open** — no word writes its registers.
  **corpus** (the dst fields; the layout match is the observation).
- A **pass-through vec4** varying (`v = a`) produces **no word at all**: vo_v1
  (`v = a; gl_Position = a;`) is one smlsi and one vmov (the vmov is gl_Position, slot 0),
  and vo_v2's `v = a` has no word while its computed `w` does. A **swizzled** pass-through
  sometimes does: vo_v2s3 (`v = a.xyz; w = a.xyz;`) adds two class 0x08 pck words reading
  the attribute's pa pairs, while vo_v2s2 (`v = a.xy; w = a.zw;`) adds none — two varyings
  each, pck words in one and none in the other, so what decides it is **open**. Whether the
  smlsi (MOE state) or the driver writes a pass-through vec4's registers is **open**; the
  pck words are the page's 0x08 pack class.
- **gl_PointSize** is written by an `fmin` (the clamp the SGX545's corpus also shows,
  ISA.md "gl_PointSize") against a limit in sa (bank 3, the SGX545's driver range): vo_ps
  writes o6,o7 (dst pair 3), and vo_ps_v — which also has a pass-through vec4 varying —
  writes o10,o11 (dst pair 5). o6 with no varyings and o10 with one vec4 varying match the
  SGX545's "set 0 reserved, point size last" layout (ISA.md: vo_ps o6, vo_psv size at o10).
  **corpus** (the words; the match to the SGX545's numbers is the observation).

**The end of a vertex program.** There is no emit word and no end flag. The only class
0x1f words in the 44 programs are `nop [nosched]` (a scheduling nop at the head of some
programs) and `smlsi` (MOE state). The compiler never sets h18 — the same result the
fragment corpus gave ("End of program: h18") — so the finalizer adds the end, and the
program's last word is an ordinary one: a vmov (va1, vo_none, vo_ps), an fadd (va2s2) or
an fop03 (vo_mvp). A fragment program ends with a class 0x08 pack; a vertex
program has no fixed ending word. The SGX545's emit (`emit.<t0..t3>`, ISA.md hw 1f op 3,
whose t1 is the geometry-shader vertex emit) does not appear in any compiled vertex
program here; the core does have that word — the hardware section below confirms
`fb20b108` starts a worker task — but it is a task-emission word for the microkernel, not
part of a shader program. **corpus**.

**The smallest vertex program.** `attribute vec4 a; void main() { gl_Position = a; }`
compiles to **one word**, the class 0x07 move:

    0000  83000000 38801521

Field by field (the class 0x07 fields are the page's "0x07: vector moves"):

- `h27-31 = 7` — the vector-move class.
- `l19-21 = 0` — the destination output slot: 0 is gl_Position (**confirmed** field;
  varying writes that follow count 1, 2, 3, 4).
- `l6` and `h3` = 0, 0 — the field the page confirms as the source component select,
  x = 0; the move here is a full vec4 identity, and the page does not say what the select
  means for a whole-vector move. **corpus** for the field's position, as on the page.
- **No source register number is in the word.** The page's re-run over eight attributes
  (`gl_Position = a<k>` for k = 0-7) gave the same word for all eight: the attribute's
  register never reaches a class 0x07 move. What the move reads from is therefore
  implicit. **Settled 2026-12-26** ("Round 5", the S4): it reads pa0-pa3, as they stand
  when it runs, and writes them to its slot's four outputs.
- `h8`, `h10`, `h23` = 1 and `h6`, `h7`, `h21`, `h22` = 0, as in every 0x07 word.
- `h0`, `h5`, `h12` = 1 (`h13` = 0 here; vo_v1's move, in a shader with one varying, is
  `38803521` — `h13` set, meaning unknown), `l24-25` = 3, `l31` = 1: the bits the page
  lists as changing with the shape of the write and unexplained. **unconfirmed**, as on
  the page.
- No write mask, no end bit. The program is this one instruction; the finalizer's end
  word is what ends the task, not anything in the compiled program.

**A uniform matrix.** `gl_Position = u_mvp * a;` (vo_mvp) compiles to seven
instructions: the `nop [nosched]` every secondary update program starts with; a `movi`
that loads the attribute (pa0-pa3; lanes x,y from pair 0, z,w from pair 1, identity
swizzle) into i0; an fmul of a uniform (sa) pair by a temporary (r) pair into another r
pair; and four class 0x03 words with h20-22 = 3 (fop03), the last two writing o pair 0
(o0,o1) and o pair 1 (o2,o3).

The op itself is not decoded: the page's hardware dots are h20-22 = 0 or 1, and the
class's other ops (h20-22 = 2, 3, 6) are **open**, and vo_mvp's four are h20-22 = 3: the
same fop03 the attribute shaders use (va3, va4, va2s2, va2s3, va3s3 all contain one,
h20-22 = 2). Reading the words with the dot layout (A pair l0-5, A bank l30-31; dst pair
l22-27, dst bank h0-1), the four carry bank 3 = sa in l30-31 — the matrix — and the last
two carry dst bank 1 = o at pairs 0 and 1, gl_Position, which the movi has loaded the
attribute into i0 for; that reading is inference, the op's own layout being open. What the
fadd-family words read before anything writes them — r pair 60 in va3/va4/va2s3/vo_mvp,
o pair 1 in va2s2, va3s2, vo_v2, vo_v3sets and the vc_* shaders — is the same **open**
question the constant-materialization shaders raise: whether those banks mean o under
class 0x01 at all — the page confirms bank code 1 = o for class 0x00 (fma) only, and
class 0x01's bank codes were never probed — or a constant pair the compiler assumes. The
words are recorded as emitted; the meaning stays open.

**Register numbering.** The pa and o fields of the float classes count **pairs**: pair n
is registers 2n and 2n+1 (the fma hardware section, confirmed, and class 0x01 keeps the
fma's fields). The attribute words agree with the mask on the pa side: va2s2's second
attribute sits at pa4,pa5 in the mask, and the fmul reads it as papair2 — pair 2, the
slot's first pair. On the o side the dst pair numbers are hardware-confirmed for the fma's
destination (pairs 1-4, "fma on hardware") and for class 0x01's dst (l22-23, M7/H9-H13);
the o bank as a **source** under class 0x01 is the open question above. The integer
classes count singles, as the page's "Register numbering by class" says, and nothing in
the vertex programs touches them.

### kmscube vertex position (observed, C 2026-12-15)

**Status: spec side. Nothing here has run on the GPU.** kmscube's smooth cube vertex
shader (our copy of the public demo), its source string compiled as written by the
stock compiler (the spec-side workspace: 25 words), and small shaders of the same
multiply (`gen.py`, the `kmscube` family). The multiply is read with the page's own
hardware layouts (0x01: src l30-31 l6-11, addend l28-29 l0-5, dst h0-1 l22-27, mulmod
h2, lane1 l18; 0x03: srcA l30-31 l0-5, four product selects l6-17, second operand in
i0/i1 (l28) or the B swizzle l18-21, lane mask h7-8, dst l22-27). Two manifests cover
what is varied (`kmc-src`, `kmc-bsw`); each prints no `warn:` line. All **corpus**.

**The words of `mw * p` change with what surrounds them.** The same two lines
(`gl_Position = mw * p + u2; o0 = p;`) compile to a class 0x01 product followed by
four class 0x03 words when the other attribute is read, and to one class 0x01
product, three class 0x03 words and one class 0x01 product when the varying is a
value the shader builds; summing a uniform into the position before the multiply
gives another shape again. So the compiler schedules and fuses the multiply by its
context, and only the following survive every shape:

- **The product words are class 0x03 with the matrix in sa as srcA** (bank 3, an even
  pair), in every shape tried (six).
- **The four words of one program's product read four source pairs in memory order:**
  5, 6, 1, 0 (`kmc_mvp`, words 3-6; `kmc-src` over the same words read as one label).
  **probable**.
- **The position reaches a product through the identity B swizzle and a move of the
  attribute into an internal register (class 0x08, sometimes class 0x07)**, never as a
  source pair of its own. **probable**.
- **A swizzled position moves the product selects, not the source pair:**
  `p.zwxy * mw`, `p.wzyx * mw`, `p.yzwx * mw` all read the source pair `src = 3`,
  `6`, `9` (two labels over the same three programs; three values each, l13's bit 1
  alone moves, the pair bits l6, l9, l12, l15 vary as confounders). **probable**.
- **The modelview and the normal matrix get their own rows:** in kmscube's program the
  position products read matrix words 4 and 6 (source pairs 9, 11), the modelview
  products read another slot's words 6 and 4 (pairs 11, 9 differ from the MVP's in the
  same word), and the normal products the same slot's words 1, 3, 5; so each uniform
  its own groups. The uniform's name never reaches any word: three names give the 25
  words identical (**confirmed**).

**gl_Position and w.** The program writes o0-o3 and no other output but gl_PointSize
(o6, the fmin clamp, "Where the outputs go" above); the fragment program is one
pack. w is taken from the position's own lane or from the matrix's w column,
whichever the product select shows, and nothing divides it: no rcp or rsq is in
any shape. **corpus**.

**What the forensics do not settle.** Which select reads pos.x and which pos.w in a
given word (the select semantics of l6-17 are the dot's, and the words' selects vary
with the shape); where in a matrix slot its column 0 begins (a source pair alone
cannot say, and a transposed matrix compiles to the same-shaped words); and how the
normal products relate to the modelview's, which the same shader's 25 words show
differently under one scheduling.

### 0x05: select (C 2026-12-14)

Class 0x05 is the SGX545's move class, and on USSE2 the word it carries is the **select**
an if-converted `if`, `else` or `?:` needs after its testmask. This section is the field
reading of that word; nothing here has run on the GPU.

**What the word is.** Every shader the stock compiler if-converts emits, in order: a
**testmask** (0x0f) computing a per-lane mask into a register, then a **class 0x05 word**
that picks between two values by that mask. The control-flow lab's `fif` is the smallest
example — `0007 bfd38008 78c08aa0` (testmask, gt) then `0008 dfd41b85 28c40010` (select) —
and the same pair closes `fifelse`, `fnest2`, `fnest3`, `fcmp_*` and every one of the
lab sweeps below. So the select is a mask-driven two-way pick, not a compare: the compare
already happened, one word earlier.

**The condition is the mask register, and it is a destination.** The select's l21-27
holds the same register the testmask wrote its mask to. That was checked over every
testmask whose next word is class 0x05 in the flow lab and the sweeps: 22 of 23 match,
the exception being `fstep`, whose select is not the same construct. The pairs are
`fif` 126/126, `fifelse` 125/125, `fcmp_*` 125/125, `o_c` 125/125. r124-r127 are the
internal registers i0-i3, so the mask goes to i2 or i1 and the select reads it back out
of that register and writes the chosen value into it. **probable** — one field, read off
the compiler's own words, never varied on hardware.

**The comparison is not in this word.** Flipping the operator changes only the testmask:
`fif` (gt) and `fif_not` (le) share one select word, `dfd41b85 28c40010`, and the six
`fcmp_*` shaders of the comparison family all compile to the same select
`efb42785 28c40010`. `fifelse` against `fifelse_swap` and `fnest2` against `fnest2_flip`
behave the same way. So the select carries no sign, zero or combine bit of its own — it
cannot say which of the two values wins, and does not need to. That sweep **proves
nothing about the select's own fields** and is recorded only as the negative that the
condition lives entirely in the testmask.

**Register numbers count single registers, not pairs.** This is the one field the corpus
settles cleanly. l21-27 reads 126 and 125 in these words. Pair numbering would make
field n mean r(2n), which needs r252 and r250 — past the end of a 128-register file — so
the reading is impossible, and l21 is set in most words (125 is odd), which puts the
field's low bit on the register itself rather than on a lane. A second, independent
reading agrees: a `-s` sweep of one UniFlex source's register number over 2..11 prints,
under fieldmap, `n[0..3] at l1-l4` — the number unhalved, 2..11 landing in the field as
2..11. So class 0x05 numbers like `or` and `limm`, not like fma or the test class.
**probable**, from two readings that do not depend on each other.

**What is not named.** The two value operands. No sweep moved them: eight shaders whose
only difference was which of twelve uniforms the initial value came from compile to
byte-identical select words, because the stock compiler allocates its own temporaries and the shader's
register numbers never reach the word. `-D` is the documented way to vary a destination
and the tools' own notes record that the stock compiler ignores it. So the operands' positions stay
**open**, and so does what h4, h8, h12-15 and h18 mean — h4 and h8 are set in most words
and h18 tracks whether the destination is a temporary or an output, none of it varied.

**usse1-fit: no.** ISA.md's hw 05 puts a form in h8-10 (0 mov, 1-5 `movc`, 6 and 7
`op0xf3`) and a movc condition in h7 with h22. Here h8-10 reads 0 in 28 of the class's
words, and a plain mov cannot select. The SGX545 does have the right *idea* — ISA.md
records the idiom `movc.nz.i32 d, d, c52, c48` after every testmask, which is this word's
shape — but the SGX545's fdual and movc encodings do not explain these bits. The class
table's verdict for 0x00-0x05 stands: it differs.

Two probes are written to be run, not run (the spec-side workspace): `a_sel_a.txt` and
`a_sel_b.txt`, the same select whose mask register holds 0xffffffff in one and 0x00000000
in the other, so that the two expected outcomes of one word can be told apart on the
pixel task.

**l14-17 separate two selects that read two uniform pairs (oracle, 2026-12-15).**
Two selects whose arms read two uniforms in opposite order (`cv` against `cvc`,
one statement each) compile into words that differ in **l14-l17** alone where the
low half is shared, set in one and clear in the other. **probable** over 2 values.
What these 4 bits hold is **open**; the value fields are not them.

**One word, and the value's constant stays inside it (oracle, 2026-12-15).** The
select is one 64-bit word in every shape tried. In the vertex shape `float(a.x < b.y ?
k.w : C) + a + b` it is word 5, and the words either side are the same for every C.
Inside it, a registered C moves a few bits that nothing else moves (the registers'
own bits differ too): 1.0 against 2.0 moves **l6, l7**; 2.0 against 0.0 (the bank's
zero) moves **l6 and h3**; 0.0 against the uniform's k.z moves **l0, l1, l8, l31,
h3, h17**. Each pair is **probable** over 2 values; no field is pinned here, and
nothing follows C's bytes. A fragment's copy of the shape is byte-identical for four
C, because a fragment's two live values go through the chain below first.

**A value's origin is what the select sees, not its GLSL expression (oracle).**
`fif`'s `dfd41b85 28c40010` is byte-identical for a product of two attributes
written back through a temporary and for a varying product with a uniform in it
(three shaders). A varying or an attribute reaches the select through a chain read
once; a value the compiler built by joining a uniform's own lane to another source
(a sum, or a swizzled register, identity swizzle included) takes a re-registering
step first, and the select of it is nested. What it keeps of the GLSL expression is
the value's **type**: two products with the same operands differ in their opcode
alone, `0x01` against `0x03` (two shaders). **corpus**.

**The probes test the mask, not the values.** `a_sel_a` and `a_sel_b` are two
hand-written end-of-tile programs, not a spec. They take the compiler's select
`dfd41b85 28c40010`, point its l21-27 from i2 (what the testmask writes) to r10, fill
r10 with all ones (a) or zero (b) and put sentinels 0x11111111 and 0x22222222 in other
registers. They expect o0 to differ between a and b, which is the test for "the
condition is a value read from the destination register". None of the sentinels is in
a register the select names, so they say nothing yet about which source is the true
value or how a value is compared with zero. A next pair would put the sentinels in
the two registers the select's operand fields name, and a third would hold r10 at 1.0
and the other field at 0.0 or at 2.0, which tells a zero test from a low-bit test.

- **A 1.0/0.0 from a compare (oracle, 2026-12-15).** The stock form is that testmask,
  and it writes its value into a **register** the consumer then reads. In the vertex
  stage `float(step(u.x, u.y))` stored as gl_Position is a single lit store `c3000140
  38801521`; the same value summed and stored is the testmask `a0b38285 7880c922` in
  the update program, then one word `a14d4501 40810c3e` that adds the constant and
  keeps the testmask's register number. In the fragment stage, where the device takes
  its store on the output's own register, `step` as the whole value is written to a
  temporary in `bf041005 08a40784` and the output by one `mov` (two words, nothing
  between them). As one source of `s * v` there, `step` is `cf110005 18b18780` and the
  multiply reads that register in the next word. So the compiler puts the 1.0/0.0 into
  the register the consumer uses, in the same word as the compare, with no second
  source or nop after it. The 1.0 is the mask's value once the compare is done.
- **`float(a < b)` is `step` (oracle, 2026-12-15).** `vec4(step(u.x, u.y))`,
  `vec4(float(u.x < u.y))` and `vec4(u.x < u.y ? 1.0 : 0.0)` compile to
  byte-identical programs, the form above. **corpus**.

## The float classes

#### Control flow on hardware (C 2026-12-14)

Probes in the spec-side workspace, each run on the copy's pixel task (4096 pixels).

- **Branch target: confirmed.** A forward `br #2` at index 1, over a `limm o0` at index 2, to the end at index 3. o0 kept its sentinel (0x515) on all 4096 pixels: the target counts 64-bit instructions from the branch itself. No fault.
- **Predicates: confirmed.** These probes use `test.fsub.lt p0` (the compiler's fwhile word, its operands rewritten), then `limm o0, #0x111` guarded by p0 and `limm o0, #0x222` guarded by !p0. The blit's `--probe-dump` counted every value.
  - **A test writes p0.** Comparing r0 with itself (2 < 2, false) gave 0x222 on all 4096 pixels.
  - **limm's predicate field gates it per pixel:** h9-11 = 1 is p0, and 5 is !p0.
  - **p0 isn't cleared between tasks.** With no test, the two limms read leftovers: 0x111 on 3967 pixels, 0x222 on 129. A program must write a predicate before reading it.
  - **A float test's source fields count register pairs: field n is r(2n), at least in bank r.** This is not the SGX545 reading. (An integer test's count single registers: "Register numbering by class".)
    - **Field 1 = r2:**
      - r0 = 2, r2 = 3 gave all true;
      - r0 = 3, r2 = 2 gave all false;
      - fields 1 and 1 gave all false (3 < 3).
    - **Field 1 is not r1:** with r1 loaded and the fields different, the result was mixed per pixel and didn't follow the values (`a_pred`, `a_pred_ctl`, `q_b`). It was reading r2, which held leftovers.
    - **Open:** whether the test also looks at r(2n+1) (a two-lane test, as fma works on pairs), and how the other banks number.

### 0x00-0x01: the float multiply-add family (oracle, 2026-12-13, revised 2026-12-13, sources swept 2026-12-13)

The compiler's float multiply-add family — `a*b+c` (fma), `a+b` (add), `a*b` (mul) — is
re-encoded in USSE2 and does not decode with the SGX545 tables. Each of the three
compiles to **two 64-bit words**, while a plain move (`gl_Position = p`) stays one word
(class 0x07), so the float ALU instructions are wider than the SGX545's single word. An
fma's two words share one high word; add's and mul's two high words differ. The modifier
bits sit in the high word and the operand fields in the low words. All **corpus**.

**The opcode.** The class field (h27-31) is the primary opcode: **0x00 = fma (`a*b+c`),
0x01 = add (`a+b`) and mul (`a*b`)**. Within class 0x01, **low word bit 12 (l12) selects
add (1) from mul (0)**. **confirmed**: add, mul, fma with attribute sources and the same
three with an immediate all agree, and `p*q - r` compiles to the same words as
`p*q + (-r)`.

**The two words.** Word 0's low word carries the first product operand (bits 0-18 in the
attribute cases, all 0 with word 1 carrying it) and word 1's low word carries the addend
or the second product operand, again in sequence: word 0's low word also holds a small
opcode-like value in bits 16-18 that changes with what the source is (attribute 1,
temporary 19, uniform 8 — one variant each, **probable**). Word 1's low word: **l11-12 =
1** for the operands in these words (l12 is the add/mul bit), **l19-27 = 1**, **l30-31 =
2**; word 0's: **l21 = 1** (attribute first operand), **l22 = 0** (l22 = 1 in add/mul's
word 0 — unconfirmed, one variant). These come from the words below; nothing else in
either word was varied.

**The destination is a temporary, and its number was never read.** The compiler always
writes the fma's result to a temporary and leaves it there: when the last statement is
`gl_Position = a*b+c` (or `x = a*b+c` with `x` the only value read), the fma is the
program's last word and no move follows it, so the destination is the temporary alone
(**corpus**, 10 such programs; run apart from a constant-loading front end it no longer
packs). Making the result a varying does not change the fma word: with one varying
(`v0 = a0+a1`), two (`v0=a0; v1=a0+a1`), or six, the fma word is the same
the compiler emitted for `gl_Position` (**corpus**); what differs is a separate class
0x07 move, whose h13 holds the varying's number inverted (fieldmap over k = 8, 9, 10
varyings). So a single temporary's number must be in the fma's own words and constant
across these shaders, while nothing was found that varies it.

The earlier reading, "word 1 l23-26, destination inverted (15 - n)", came from eight
shaders putting the result in `v0` to `v7`. Their moves shortened, reordered or packed
the programs, so the word fieldmap was pointed at was not the fma in every variant:
this lab's first re-run printed only l23-24 as following the number, with l25-26 as
confounders. A fixed-shape attempt with the result in v0 to v7 likewise could not hold
all programs at one form. **Not settled**; no field is pinned.

**Abs.** Holds as before: both `abs`-of-a-product-operand shaders (`abs(a0)*a1` and
`abs(a1)*a0`) turn on the **same** bits — **h6** (the product's abs) together with
**word 0, l13** — while `abs` of the addend turns on **h4** alone; h18 is not set by
these. **probable** for h4 (0/1 pairs, two values each; the pairs move other bits too,
so l13 is not pinned); l13's meaning is not known. h6 is also the only bit an
`abs(a0) * a1 + a2` and a plain `a0 * a1 + a2` differ in over a 6-value re-check with
no `warn:` (`fmaW-abs`), so h6 is **confirmed**. h18 as the second operand's abs is only **probable**: `fmaW-absq` fits l7, l13 and h18 alike, so it does not single h18 out
(paragraph below).

**The destination temporary: not isolated.** An fma word has room for one nine-bit field
(bits 0-18 with 30-31, or the high word), and a temporary in it moves with its source and
the allocator, not only with itself. In a one-block shader (`u = a0*a1 + a2;
gl_Position = u * k;`) the multiply's l19-27 seemed to follow the temporary (by eye only: its fieldmap check `fmad4-src-read` prints nine warnings and no field, so this is unproven), but the fma's operand
fields change too (the multiply's attribute load comes first or second), and the
allocator moves. No program shape tried gave three or more temporaries in runs without
`warn:`:

- An fma whose operand is another fma written just before, unused afterwards, is folded
  into it and holds no temporary.
- Two fmas that could share one addition block go there, mostly written over each other,
  and lose their temporaries.
- Only an attribute product (`p*q`, which becomes an attribute load) or a non-attribute
  source makes an fma take a free temporary, and which one is the allocator's choice: two
  folded fmas swapped in an otherwise identical program (`a0*a1+a2` and `a1*a2+a2`) moved
  the temporary by one with no fma word changing.
- Every shader where the fma's result is the last meaning was folded into an attribute
  form or shrunk to one block, never kept.

Manifests (compiler workspace, the spec-side workspace): `fmad4-src-read` (a label read back
through a source field; every run warns), `fmad4-dst-a` (chains of 3 to 8 fmas: the word
is not the fma, it warns), `fmad4-dst-b` (two variants, the multiply's word and class
change, it warns). The shaders are `vfmad_tdst_*` and `vfmad_chain*` in `gen.py`.

Manifests: `fmad3-dst` (the destination experiment), `fmad3-neg0/1/2`,
`fmad3-abs0/1/2` (fixed-shape 0/1 pairs), `fmad3-src00/01/02`, `fmad3-src2u` (the
sources, run with `OUTDIR` the spec-side workspace).

**The product's two operands are multiplied into one word, whichever side is written
first.** Swapping them gives identical words: `a0*a1` and `a1*a0` compile to the same
exchange. So there is no separate field for "first source" and "second source":
one low-word field holds whichever operand the compiler put first, and the other is the
addend. It followed a k-th operand where it could be kept separate, but the compiler's
allocation did not stay fixed: a k-th product operand changes the length in the uniform
cases and moves more bits in the attribute cases. So both source words remain **not
settled**, and with them which word 0/1 bit is a bank.

**The uniform source is a 4-word load.** When a source is a uniform the compiler emits
first a four-word load of the uniform (`limm` control word with class 0x03, words
0xaf998002/0x40c00dbc — not this class's; note: that pair's h27-31 reads 0x08, not 0x03, so "class 0x03" names some other word of the load or is a slip, unchecked) and the fma then takes the loaded
temporary as a source. No uniform register field was found to sit in the fma's own words:
varying the uniform's index and the uniforms declared before it moved no fma word, but
the load's class and the program's length differed. Re-run here as separate 0/1 pairs
(`fmad3-src00/01/02`, `fmad3-src2u`) they print no `warn:` and pin no bit, so that
stays **not settled**.

Manifests: `fmad3-dst` (the destination experiment), `fmad3-neg0/1/2`,
`fmad3-abs0/1/2` (fixed-shape 0/1 pairs), `fmad3-src00/01/02`, `fmad3-src2u` (the
sources, run with `OUTDIR` the spec-side workspace).

**The modifier bits (oracle).** One-bit fields at the top of the high word carry the
product's and addend's modifiers, in both the one-word and the two-word forms (below).
**h2 = multiply**: 0 in a plain multiply-add, 1 where the product is formed in the same
form as a multiply-add rather than loaded — `k * k + k`, `k * p + p` and `k * p * p`
(`fmaW-fill`: h2 moves against its inverse). **h3 = addend negated** (`a0 * a1 - a2`).
**h5 = product negated** (`-a0 * a1 + a2`). **h6 = the first product operand's abs**
(`abs(p) * q`), h18 is probably the second's (`p * abs(q)`; not unique in `fmaW-abs`, `fmaW-absq`). h4 sits
between h3 and h5 and is not pinned (it was probable for the addend's abs). **confirmed**
for h3, h5, h6 (h18 not unique; 4-6 distinct values, the set alternating the two values, no
`warn:`); **probable** for h2 (its pair changes the program's length too). Where the
two-word form keeps the product's operand's abs/negate is unknown.

**How wide the fma's encoding is (oracle + corpus).** Every fma this corner compiled
writes one or two words. The shaders: the ones above; a 20-shader set varying the
addend's register (`a0*a1+a2`, `a0*a1+a1`, `a1*a2+a3`, `a2*a3+a0`, `a3*a3+a3` and
`k0*k1+k1`); products of uniforms or a uniform with an attribute, and products of
constant immediates; `-`/`abs` on either operand; a one-lane result, `a0.x*a1.y+a2.x`;
a long program with four values live before the result is stored. **One-word form:** a
single class 0x00 word, at the end of the program, whose product is of attribute
operands (`a0000084` for `a0*a1+a2`). **Two-word form:** a class 0x00 word
(`e0840140`-`f0401186` shaped, the product) followed by a class 0x08 word with h27 set
(`f100…`, `a084…` shaped, the add and the next-instruction control). Which form appears
depends on what precedes the fma, not on the operation.

So the encoding is not a low word of 18 bits plus unused l19-31: in either form l0-l31
all change across samples (`a0000084`, `f0000145`, `e0004142`, `a1c41141`). Bits that
hold still over the whole census (394 distinct two-word-form pairs, 88 one-word-form
words, about 170 class-0x08 words, from this corner's outputs and the earlier
`fmad2`/`fmad3`/`fmad4` runs):

- class 0x00 word (either form): **l21 is 0** in every sampled word; nothing else of
  l0-31 is constant. **corpus**, not fieldmap.
- class 0x08 word: **h23 = 1** and **h27 = 1** in every sampled word; **l27-l30 = 0**.
  **corpus**. Its h2-h4 move only with the class-0x07 copy beside it, in the first word
  of a program, and are not read.

**One field does follow: the source** (oracle). Raising a source's index by one between
otherwise identical programs moves **l28 and l30**: the addend `r` to `q` (`fmaW-aa851`:
`a0000084`, then `a0000082`), a product operand's change (`fmaW-src1`), and the
four-value `fmaW-load` pair alike. Each of those also moves the class-0x07 copy in the
first word's slot (l0-l8, l13: `fmaW-lane` shows the same bits for an unrelated change).
The uniform-product form `e00411c0` has l30 = 1, so bit 1 of a source's number is l30.
Any field spanning *l30-l31* absorbs source changes and so can never follow a label,
which rules out the earlier "word 1 l30-31". **probable**: l31 is 0 in every sampled
word, and no fieldmap goes past a 0 label bit, so whether a 4-bit source number's other
bits are l28, l29 and l31 is unknown.

*Superseded in part by the sweep below, 2026-12-13: those manifests compared two
different shaders, so more than one thing moved at once. The l28/l30 reading is kept
only for the shapes it was measured on.*

**The register numbers, swept one source at a time** (oracle, 2026-12-13). The shader
stayed fixed -- `gl_Position = a0 * a1 + a2` over 24 attributes -- and a single UniFlex
source was rewritten before the stock compiler saw it (`usse2c -s K:S:TYPE:NUM`), one run per value,
so only that source's register number changed. The addend is the ADD's source 1; the two
product operands are the MUL's sources 0 and 1. Each sweep ran N = 3..18, clear of the
operands the shader keeps, and every run printed no `warn:` and no confounder. fieldmap's
own lines, each the only field that run found:

| what moved | word 0 | word 1 |
|---|---|---|
| the addend's number | `add[0..4] at l1-l5` | `add[0..4] at l1-l5` |
| the MUL's source 0 | `m0[0..4] at l13-l17` | `m0[0..4] at l7-l11` |
| the MUL's source 1 | `m1[0..4] at l7-l11` | `m1[0..4] at l13-l17` |

So the addend's number is **confirmed** at l1-5 of either word, and the two product
operands are **confirmed** at l7-11 and l13-17 -- but the pair trades those two slots
between its words, so the two words do not read them the same way. Only the number was
ever varied, never a bank, so these are plain fields and not registers; which bank they
name is **open**.

**How wide the number is** (oracle, 2026-12-13). Re-swept over 64 declared attributes
(`qfma/wide64.glsl`) with the addend's number run through 3, 4, 5 ... 31 with both
parities present: fieldmap prints `N[0..4] at l1-l5`, no `warn:` and no confounder, so
the number is **confirmed** as five bits. The compiler stops accepting attributes at 32,
so N = 32 and above do not compile and bit 5 cannot be tested; whether the field is
wider than five bits stays **unknown**, and l6 is 0 in every word sampled.

**The sources' bank bits are not pinned either** (oracle, 2026-12-13). The hypothesis
that l0, l6, l12 and l18 are per-source bank or extension bits was tested by holding the
number fixed and varying only the source TYPE with `-s K:S:TYPE:NUM`. Of the types the
rewrite accepts, only four compile at all -- 0 temporary, 3 constant, 5 immediate and
0xf input; 0xa, 0xb and 0x10 fail and 9 produces an unrelated program. The sweep is
confounded, because the stock compiler re-resolves a source once its type changes and moves the
number field with it: the addend's number stays 2 for input and constant but reads 0 for
temporary and 6 for immediate, and the immediate type changes the word's class outright.
Four of the six runs print a `warn:` and the other two carry confounders, so no bank bit
is confirmed and none is even probable. The constant type does move l0 in word 0 and l1
in word 1 against the input type, two values each, which is the only lead here. **open**.

**The bits below the number fields, swept by source kind** (oracle, 2026-12-14). The
question this answers is what l0, l6 and l12 mean, the single bits just below the three
confirmed number fields (addend l1-5, product operands l7-11 and l13-17), and whether l18
moves with them. The method is natural compiles only, one source kind at a time, with the
program's shape held: the same expression in the same surroundings, only one source's kind
changing. The label is the source's own UniFlex type and number read from the `-d` dump,
not what the shader intended. Three families, all with no `warn:`.

**The addend's kind moves l0, and l0 is not a number bit.** Holding the product at
`a0 * a1` and the shape at `vec4 m = a0*a1; vec4 s = m + X; gl_Position = s;`, the addend
X ran over an attribute, a uniform-array element and a constant (12 shaders, four distinct
word 0 values, no `warn:`). fieldmap over the addend's UniFlex type prints

```
src: 12 variants, 4 distinct values, class 0x00
fields:
  src[0..0] at l2-l2 (inverted)
confounders: l0 l3 l28 l29 h13 h15 h16
```

so the only field it finds is l2, and l0 is a **confounder** there: it moves, but follows no
bit of the label. A second family held the addend a constant and ran its value over 38
literals, which is the sweep where the addend's number does move:

```
v: 38 variants, 38 distinct values, class 0x00
fields:
confounders: l0 l1 l2 l3 l4 l29 h13 h16
```

No field at all: l1-l4 follow the value, and l0 moves beside them without following it.
l6, l12 and l18 are constant in both families. So **l0 moves with the addend's kind but is
not the sixth bit of its number** -- the confirmed number sweep over 64 attributes keeps l0
at 0 for every N from 3 to 31, while here l0 is 1 for uniform addends and for some constant
addends whose l1-5 reads 2. It is also the same in both words of the pair, so it belongs to
the source, not to the word. Its meaning is **open**: two values, about half and half over
the census (131 of 270 class-0x00 words), and no family separates it from the constant's own
value or from the allocator's slot choice.

**The product's kind moves l6, with the product's number moving beside it.** Same shape, the
addend fixed at the constant `0.25`, the product's first source run over three attributes,
four uniform-array elements and four constants (12 shaders, five distinct values, no
`warn:`). fieldmap over that source prints

```
p: 12 variants, 5 distinct values, class 0x00
fields:
confounders: l6 l7 l8 l9 l30 l31 h12 h17
```

l6 moves and so do l7-l9, the product's number field, so l6 is a **confounder** and no field
is confirmed. Read by eye over the dump, l6 is 0 for every attribute product and 1 for most
uniform products, but two constants split it (0.5 leaves it clear, 0.125 and 3.0 set it) at
the same l7-11 value, so it is not the product's bank alone either. Widening the family to
twelve sources over attributes, uniforms and constants makes it worse, not better: the same
manifest over that wider set prints eight confounders and no field, and one variant lands in
class 0x01, which fieldmap warns on. **l6 is open**, though the evidence points at the
product's side of the instruction rather than the addend's: l6 is 0 in all 12 variants of
the addend family and 0 in every constant-addend word.

A uniform's index cannot test any of this. Sweeping `ka[0]` through `ka[15]` as the product
source, with the addend fixed, gives **byte-identical words for all 16**: the uniform's
index reaches neither l6 nor l7-11 nor the class. That sweep moves nothing and proves
nothing, as the page says of the earlier uniform runs.

**l12 is which word of the pair, in this class.** No family moved l12 on its own: it is 0 in
all 12 variants of the addend family's word 0 and in all 12 of the product family's word 0,
and 1 in both families' word 1. Over the whole census of this corner (1198 rows, 270 of them
class 0x00) it splits that way too: all 113 class-0x00 words at index 0 have l12 clear, 111
of the 113 at index 1 have it set, and the 44 words further in split 22 and 22 because they
are pairs starting later in the program. Grouped per shader over the 133 shaders that have
a class-0x00 word, 130 hold an equal number of clear and set l12; 127 read the pair as `0`
then `1` exactly, and the six that do not are two single-word shapes, three shaders with two
pairs each, and one shape whose two words both read `0` and whose high word carries h23. So in class 0x00 **l12 marks the second word of the pair**, and
it is not a source bit at all. That is a different meaning from class 0x01's, where the page
settles l12 as add (1) against mul (0); the two classes read the same bit differently.

**l18 does not move.** It is set in 2 of the 270 class-0x00 words in the whole census, and
those two are the same word (`af4c720a`) from one shader's fourth instruction, so it is one
variant, not a family. No family here set it, and it never moved together with l0, l6 or l12
in any of them. **open**, and effectively 0 in this class.

Manifests (compiler workspace the spec-side workspace): `manF3/man.txt` and `manF3/man_ty.txt`
(the addend's kind, over `oF3/g*.txt`), `manK/man.txt` (the addend's constant value, over
`oK/kk*.txt`), `manPE/man.txt` (the product's kind, over `oPE/e*.txt`), `manPC/man.txt`
(the wider product set, over `oPC/n*.txt`), `manPN/man.txt` (the uniform-index sweep, over
`oPN/v*.txt`). Shader sources are `f3.glsl`, `k.glsl`, `pe.glsl`, `pc.glsl`, `pn.glsl` in
the same folder. The earlier type sweep that found no bank bit is `qfma/manty_*`.

The trade is not the same in every shape. Where the fma's result is a temporary
(`vec4 u = a0 * a1 + a2; gl_Position = u * k;`) both words read source 0 at l13-17 and
source 1 at l7-11, the way word 0 does above; the trade appears only in the shape whose
destination is an output. **probable**, two shapes only.

**The destination register number is still not pinned.** The destination temporary is
readable -- it is the UniFlex instruction's own word 1, which steps 0, 1, 2, 3 through a
program's instructions -- but no shader family moved it on its own. Every shape tried
that puts the fma's result in a temporary also changes what the fma reads or how many
words the program has, and fieldmap warns on a length change. Two fmas in one program
(`u = a0*a1+a2; v = a3*a4+a5; gl_Position = u+v`) do land in different temporaries, 1
and 3, but their operands differ too, so nothing separates the two. **not settled**, as
before.

The harness cannot step it either. `-x OFF:MASK` XORs a word of the stock compiler **parameter**
block, and usse2c applies it after `uniflex_pass(insts)` has already run, so it reaches
the device-info and limits words and never the UniFlex program where the destination
temp lives; `-s` writes sources only and `-u` rewrites opcodes only.

**A new option, and a negative result** (oracle, 2026-12-13). usse2c grew `-D K:NUM`,
which sets the K-th UniFlex instruction's destination register number -- word 1, applied
in the same place and at the same time as `-s`, before both compiles. Setting it to the
value the compiler already chose gives byte-identical output, `NAME.txt` and `NAME.usp`
alike, so the option is a no-op when it changes nothing.

Sweeping it over 1..8 on `vec4 u = a0*a1+a2; gl_Position = u*k;` -- moving the
destination and the instruction that reads it together, so the data flow stays valid --
gives **byte-identical output for every value**. fieldmap over the pair's two words
prints eight variants, eight distinct label values, no `warn:` and **no field at all**:
every bit of both words is constant. So the stock compiler re-allocates its own temporaries and
ignores the UniFlex destination number; it never reaches the finished word. Setting the
destination alone, without following it, collapses the program to two class 0x01 words
and the fma disappears. Since the real destination never changed, this sweep says **nothing** about where the
destination field is; it stays **open**. The next attempt must make the allocator pick a different temporary (e.g. more live values in GLSL), not rename it in UniFlex.

**Letting the allocator choose** (oracle, 2026-12-13). The next attempt makes the
register allocator pick the temporary instead of renaming it in UniFlex. Fourteen
shader shapes were compiled and their UniFlex dumps read, so every variant's destination
is a confirmed number rather than a guess.

Two things came out. First, **the fma's words are stable**: seven shapes with the
expression `vec4 u = a0*a1+a2;` in different surroundings -- `gl_Position = u*k;`,
`u*k+a3;`, `u*k+ka[0];`, `v+a3;`, `o0 = u+a3;`, `o0 = a3*a4;`, a varying write -- all
produce the same pair `a0800084 00a09186` / `a00010c5 00a09186`, and in all seven the
UniFlex dump agrees that the MUL takes temp 0 and the ADD takes temp 1. So the words do
not depend on what the program does afterwards.

Second, and this is the honest result: **I could not move the destination while holding
the sources.** Every shape that forces a higher temporary -- one more live value, a
varying write, an extra sum -- makes the compiler choose a *different* fma instead, out
of `a2*a3+a4`, with destination 2 and words `a0404188 00a09186` / `a00051c9 00a09186`.
That group agrees with itself across three shapes, but it differs from the first group
in the destination *and* in the sources at once. With both moving together nothing can
be attributed to the destination, so **the destination field stays open and no field is
claimed**. What would settle it is a shape where the same expression lands in two
different temporaries; GLSL ES 1.00 does not give me one.

Bits that move only inside a family and were not chased: l23, l22, l14, l12, h0, h1.

Manifests (compiler workspace the spec-side workspace: the `gen.py` `vfma_*` shaders compiled
there, the manifest copies and older `o1`/`o3` outputs beside them): `fmaW-aa851` (l28,
l30), `fmaW-src1` (l28, l30), `fmaW-load` (l28, l30), `fmaW-shot` (h3, over 5 values),
`fmaW-abs` (h6), `fmaW-absq` (h18, with l13), `fmaW-sub3` (h3), `fmaW-neg5` (h5),
`fmaW-fill` (h2), `fmaW-lane` (l13, h15), `fmaW-h12` (l2 and l13), `fmaW-addend` (l7-l9,
other encodings of the addend); every one with no `warn:`. (`fmaW-mult2` warns and was
dropped.) `fmad3-neg0` and `fmad3-abs0` as 4-value repeats print stray bits from runs
that start before the "main" line; only their 0/1 reading is used.

The register-number sweep's own manifests are in the compiler workspace
the spec-side workspace: `man5_add_w0/w1`, `man5_m0_w0/w1`, `man5_m1_w0/w1`, over the outputs
`sw5/addN.txt`, `sw5/m0_N.txt`, `sw5/m1_N.txt` (N = 3..18), one shader per value with a
single UniFlex source rewritten. The width re-run is `manw31.txt` over `w31/wN.txt`
(N = 3..31, 64 attributes). The type sweep that found no bank bit is `manty_{add,m0,m1}_w0/w1`
over `ty2/{add,m0,m1}_tTYPE.txt`. The destination sweep is `mandst_w0/w1` over
`dsw2/pN.txt` (`qfma/ds.glsl`, `-D 2:N -s 3:0:0:N`). The shader sources are
`qfma/src32.glsl` (the swept
shader), `qfma/wide64.glsl` (64 attributes), `qfma/dst.glsl`, `qfma/e.glsl` and
`qfma/f2.glsl` (the destination attempts).

### fma on hardware (C 2026-12-14)

Class 0x00 words run as the `--copy` round's pixel task (sgx544-a31.md, "Instruction probes
on the copy"). Each probe loads floats into r0-r3 (and pa0 or pa1) with `limm`, runs one
fma, and reads the result either directly from o0 (dst o, pair 0) or through
`or o0, rN, #0` after two nops. Every result below was uniform over 4096/4096 pixels with no
fault. Probe files: the spec-side workspace. The starting word was the
compiler's `a0000084 00a09185` (`gl_Position = a0*a1 + a2`), with the bank bits cleared.

**One word is one fma over a register pair.** A class 0x00 word computes two lanes. Lane 0
uses the first 32-bit register of each operand's pair and lane 1 the second, and the two
lanes write the destination pair's two registers. So every register number in the word
counts **pairs**: pair n is the 32-bit registers 2n and 2n+1. The compiler's two-word
vec4 fma is two of these words, one per pair (xy, then zw). That explains the corpus
puzzles above: the "l1-5 = attribute N" sweep was pair 2N, l0 and l12 are pair-number
bits and not flags, and l12 "marking the second word" is that word's operand being one
pair further on. **confirmed**

The word, low then high, as the hardware ran it:

| field | bits | meaning | status |
|---|---|---|---|
| addend | l0-5 | pair number | **confirmed** (bit 0 on hardware, F4/F5; bits 1-2 on hardware, G1-G5; bits 3-5 by the corpus sweep) |
| srcb | l6-11 | product operand, pair number | **confirmed** (bit 0, F6/F8) |
| srca | l12-17 | product operand, pair number | **confirmed** (bit 0, F7/F8) |
| sela | l18 | srca: lane 0 reads the pair's lane 1, and lane 1 reads 0 | **confirmed** (F24/F28; F35/F39/F41) |
| — | l19, l20 | no change in either lane | **open** (F25/F26, F33/F34) |
| selb | l21 | srcb: lane 0 reads the pair's lane 1; lane 1 unchanged | **confirmed** lane 0 (F27/F29); lane 1 **confirmed** (F36/F40, G15) |
| dst | l22-27 | destination pair number | **confirmed** for l22-24 (F14/F16, G6-G8); l25-27 **probable** (two compiler words read pairs 5 and 6) |
| addend bank | l28-29 | 0 r, 2 pa | **confirmed** (F19, F22) |
| srcb bank | l30-31 | 0 r, 2 pa | **confirmed** (F20, F22) |
| dst bank | h0-1 | 0 r, 1 o, 2 pa | **confirmed** (r F14/F16, o F2-F8, pa F23/F48) |
| srca bank | h2 | 0 r, 1 pa | **confirmed** (F21, F22) |
| negadd | h3 | addend negated | **confirmed** (F37, F49) |
| absadd | h4 | addend's absolute value | **confirmed** (F44, F46) |
| negprod | h5 | product negated | **confirmed** (F38, F49) |
| absb | h6 | srcb's absolute value | **confirmed** (F42/F43) |
| absa | h18 | srca's absolute value | **confirmed** (F45, F47) |
| class | h27-31 | 0x00 | — |

h7-17 and h19-26 were held at the compiler's values (0x123 and 0x14) throughout and are not
decoded. Bank code 1 in l28-29/l30-31 (o, in the generic table) was not tried.

**What this corrects.** h2 is srca's bank, not the "multiply form" bit the corpus read
(a product formed from attributes has its operand in pa). The abs bits are tied to the
operand slots, not to "first" and "second" operand: h6 is the l6-11 operand's and h18 the
l12-17 operand's. h4 is the addend's abs, which the corpus had as probable.

**The runs that pin it** (set A: r0 = 2, r1 = 3, r2 = 0.5, r3 = 5; set B: r0 = 1.5, r1 = 7,
r2 = 10, r3 = -1). Values are o0 or the register read back, as floats:

| # | word | values | result | reading |
|---|---|---|---|---|
| F2 | `00000000 00a09181` | A | 6.0 | o0 = r0*r0 + r0: banks 0 are r, dst o pair 0 |
| F3 | `00000002 00a09181` | A | garbage (2/4096) | l1 = pair 2 = r4, unreadable |
| F4 | `00000001 00a09181` | A | 4.5 | addend = r2 (pair 1) |
| F5 | `00000001 00a09181` | B | 12.25 | the same, second set |
| F6 / F7 | `00000040` / `00001000`, `00a09181` | A | 3.0 / 3.0 | srcb / srca = r2 |
| F8 | `00001041 00a09181` | B | 110.0 | all three at pair 1: 10*10 + 10 |
| F14 | `00400000 00a09180`, 2 nops, read r2 | A | 6.0 | dst r pair 1, lane 0 |
| F15 | the same, read r3 | r3 = 0.25 | 12.0 | lane 1 = r1*r1 + r1 |
| F16 / F18 | the same, read r2 / r3 | B | 3.75 / 56.0 | both lanes, second set |
| F17 | the same, read r0 | A | 2.0 | r0 untouched |
| F19 | `20000000 00a09181` | r0 = 2, pa0 = 100 | 104.0 | addend from pa |
| F20 | `80000000 00a09181` | same | 202.0 | srcb from pa |
| F21 | `00000000 00a09185` | same | 202.0 | srca from pa (h2) |
| F22 | `a0000000 00a09185` | pa0 = 4 | 20.0 | all three from pa |
| F23 / F48 | `00000000 00a09182`, read pa0 | A / B | 6.0 / 3.75 | dst pa |
| F24 / F27 | l18 / l21 alone | A | 8.0 / 8.0 | a product operand reads r1 in lane 0 |
| F28 | `00040040 00a09181` | A | 3.5 | l18 acts on srca: r1*r2 + r0 |
| F29 | `00200040 00a09181` | A | 12.0 | l21 acts on srcb: r0*r3 + r0 |
| F39 / F41 | `00440000 00a09180`, read r3 | r1 = 3 / 7 | 3.0 / 7.0 | l18, lane 1: the product is 0 |
| F37 / F38 | h3 / h5 | A | 2.0 / -2.0 | addend / product negated |
| F42 / F43 | `00000040 00a091c1` | r0 = -2, r2 = 4 / r0 = 2, r2 = -4 | -10.0 / 10.0 | h6 is srcb's abs |
| F44 / F46 | `00000000 00a09191` | r0 = -2 / -0.5 | 6.0 / 0.75 | h4 is the addend's abs |
| F45 / F47 | `00000040 00a49181` | r0 = -2, r2 = 4 / r0 = -3, r2 = 2 | 6.0 / 3.0 | h18 is srca's abs |
| F49 | `00000000 00a091a9` | B | -3.75 | h3 + h5 |

**A read straight after an fma sees the fma's last result.** An `or o0, rN, #0` placed
directly after the fma returned the fma's lane-1 value, 12.0, for every N tried: r0, r1,
r2 and r3 (F9-F13). With two nops between them each register reads its own value: r2 = 6.0,
r3 = 12.0, and r0 = 2.0, which the fma never wrote (F14, F15, F17). So the hardware does not
hold off a dependent read here. Code must space them out itself. **confirmed** that two nops
are enough; **open** whether one is, and whether the write or the read side is what lags.

**Correction (C 2026-12-14): there is no hazard; F9-F13 all read r3.** Their `or` word is
`20000180 50810009` in all five files, which is src1 = 3, so each read r3 whatever its
comment says, and r3 held the fma's lane 1. Re-run with the right numbers, a read straight
after the fma returns the right register: r2 = 3.75, r0 = 1.5 and r3 = 56.0 (H6-H8, set B).
See "Ops on hardware" below for the rule. **confirmed**

**sela's lane 1 reads zero.** With l18 set and the destination at pair 1, lane 1 came out as
the addend alone: 3.0 with r1 = 3 (F35, F39, the second with r2 = 5 loaded so a lane-2 read
would show) and 7.0 with r1 = 7 (F41). selb's lane 1 gave the plain r1*r1 + r1 (F36, F40).
So these two bits are not one shared swizzle; their full encoding (with l19-20 and the
undecoded high bits) is **open**.

#### The fma's high bits (C 2026-12-14)

**On hardware (C 2026-12-14).** Eight probes (the spec-side workspace). Inputs r0-r3 = 2, 3, 0.5, 5;
the fma `00400000 00a09180` writes pair 1 (r2, r3) from pair 0 and gives r3 = 12.0 (3*3 + 3). Each probe
changes one bit:

- h7 cleared: r2 keeps 0.5. h8 cleared: r3 keeps 5.0. So **h7 and h8 are the write mask** for lanes
  0 and 1. **confirmed**.
- h21 cleared: r3 = 9.0. h12 cleared: 9.0. h15 cleared: 11.0. With a bit clear, that source's lane 1
  reads its lane 0, i.e. a broadcast. So **h21 = srca, h12 = srcb, h15 = addend: vec (1) or
  broadcast scalar (0)**. **confirmed** for h15. Both product sources here are pair 0, so the
  srca/srcb split rests on the compiler families (**probable**).
- h13 set: r3 = 9.0, not the 11.0 an addend lane select would give. So **h13 is not the
  addend's lane**: it moves a product source's lane 1, and which one is open (both read pair 0).
  The compiler reading below is **withdrawn** for h13.
- A second probe (`h13_split`) gives the two product sources different pairs: srca pair 0 (r0 = 2, r1 = 3), srcb pair 1 (r2 = 5, r3 = 7), addend pair 0, destination pair 2.
  - The control word gives lane 1 = 24.0 (3 * 7 + 3).
  - With h13 set it gives **21.0**: not 17.0 (srca moved) and not 18.0 (srcb moved), but 3 * 7 + 0.
  - The first probe fits the same reading, 9.0 = 3 * 3 + 0.
  - So with h13 set, **lane 1's addend reads 0.0** and the products are untouched. This is **probable** (two probes, one value each). The line above that has it moving a product source is wrong.
- l19-20 set: 12.0, unchanged. **Inert** in this probe.

All 4096/4096, no faults.

**h24-26 on hardware (superopt2 probe f16, the A31, 2026-12-28).** 33 pixel-task probes, no faults,
in the implementation-side run folder `runs-2026-12-27/superopt2/probe` (`gen.py`, `res/`). r2 held
the F16 pair (1.5, -2.25), r3 (3.0, 0.125), and r4, r5 held 2.0, 3.0 as F32. Each word was
`fma r6, A, B, C` with one operand r2 and h24-26 = 0 to 7:

- **h26 set makes the word an F16 fma over one register.** Lane 0 reads every source's low half and
  lane 1 its high half. The two F16 results go into the destination's first register, low and
  high; the second register is never written. This holds whether r2 is srca, srcb or the addend.
  An F32 operand is read as two halves too: 2.0 is (0, 2.0). So `fma r6, r2, r4, r4` gave r6 =
  (0, -8.0), and `fma r6, r4, r4, r4` gave (0, 8192). **confirmed.**
- **The write mask under h26.** h7 alone writes the result register. h8 alone writes nothing, and
  r6 and r7 keep their marks. A broadcast srca (`r2.x`, h21 clear) gives lane 1 the low half,
  (0, 3.0). The round 2 probe `f2fu` aimed at fusing put its operands in the wrong slots and fit
  either answer. Round 4 settled it (below): **the F16 fma is fused**.
- **Past the F16 range a result clamps to the largest finite value of its sign.** 300 *300 gave
  65504 and -300* 300 gave -65504, with no infinity. **confirmed** (one probe).
- **h25 set skips the word**: with values 2 and 6 nothing was written. h24 alone changed nothing
  seen. The F32 results for 0, 1 and 3 were the same.
- **The color pack reads F16 halves with h9-11 = 5**, the conversion's source code, from a pa
  pair: (1.0, 0.5), (0.25, 0.125) gave bytes ff 80 40 20. Lane k > 0 takes register n + (select >>
  1) and half (select & 1). Lane 0's register comes from the second operand's pair-number low bit,
  as in the conversion (probes3): `pa2` made lane 0 read pa1's low half. h16 changed nothing.
  **confirmed.**

**Round 4 (superopt3 probe f16, the A31, 2026-12-28).** 12 more pixel-task probes in
`runs-2026-12-27/superopt3/probe` (`gen.py`, `run4.log`), no faults:

- **Fused, rounded to nearest.** `fma r6, r2, r8, r4` with r2 = (64.0625, F16(1/3)), r8 = (64.0625,
  3.0) and r4 = (-4104, -1.0) gave (2^-8, -2^-12): the exact products less the addend. A product
  rounded to F16 first would give (0, 0). 1 * 1 + 0.75 ulp gave 1 + 2^-10 (and its negation the
  negated value), so the one rounding is to nearest, not toward zero. **confirmed.**
- **Subnormals are kept**, in and out: 2^-14 *0.5 gave 2^-15 (bits 0x0200), and 2^-24* 1 gave
  2^-24. **confirmed** (one probe).
- **Negates work per lane.** `-r2` gave (-2.5, -3.5) for (1.5, 2.0) * 2 + 0.5, and `-r4` on the
  addend gave (2.5, 3.5). **A pa source** is read the same way: `fma r6, pa0, r8, r4` gave (3.5,
  4.5). **confirmed.**
- **The F16 pack from r.** `pck r6, r2.xyzw, r4 [h9_11=5]` gave 0x204080ff from r2 = (1.0, 0.5),
  r3 = (0.25, 0.125), and with `r2` as the second operand lane 0 read r3: the same lane-0 rule as
  for pa, the second operand's pair number's low bit. **confirmed.**
- **BGRA through the selects**: `pck r6, pa0.xyxw, pa2 [h9_11=5]` gave bytes 40 80 ff 20 (lane 0
  pa1's low half by the second operand, lanes 1-3 by their selects). **A pack over its own
  source** (`pck pa0, pa0.xyzw, pa0 [h9_11=5]`) wrote pa0 = 0x204080ff, the same as into r6.
  **confirmed.**
- **An F16 fma's result packs straight**: r6 = (0.25, 0.125) * 2 + 0, packed `r6.xyxy` = 80 40 80
  40. **The clamp**: (2.0, -1.0, F16(0.5/255), +inf) packed to ff 00 00 ff, so +inf saturates to
  0xff (the F32 pack's non-finite case was never run; NaN is **open**).

usse_sim models these as `fma16_op` and `color_pck_f16`, with self-tests taken from the probe
values. The compiler does not use either yet. An F16 fma does two lanes per word over one
register, against the F32 fma's two lanes over a pair. A pack straight from an F16 texel would also
remove the conversion moves. Both need the mediump plumbing first.

The compiler settles three of the four groups left open above, on the PC only; the hardware
has not run any of them. Each family below varies one property and holds the rest fixed, and
the tables come from `fieldmap.sh` over the runs in the spec-side workspace
(`w.glsl`, `g.glsl`, `s.glsl`, `bc.glsl`, `zz.glsl`, with the `oW`, `oG`, `oS`, `oBC`, `oZZ`
outputs and the `man_*.mf` manifests).

**h7-8 is the write mask, one bit per lane.** Varying only the destination swizzle of
`gl_Position`, with the sources held at `a0*a1 + a2`, moves exactly these two bits:

| destination written | h7 | h8 |
|---|---|---|
| `.x` (pair 0 lane 0) | 1 | 0 |
| `.y` (pair 0 lane 1) | 0 | 1 |
| `.xy`, `.yx` | 1 | 1 |
| `.z` (pair 1 lane 0) | 1 | 0 |
| `.w` (pair 1 lane 1) | 0 | 1 |
| `.zw` | 1 | 1 |

`fieldmap.sh man_wm2.mf wm` over the seven one-word variants prints 6 distinct values with no
warning, and the only fit is:

```
  wm[0..1] at h7-h8
```

So h7 enables the destination pair's lane 0 and h8 its lane 1 -- the same pair-local mask the
dot products use at h7-8 ("The dot products on hardware"). The pair bit is not in the mask:
it stays in l22 with the destination number. **corpus only**; two mask probes in
the spec-side workspace are the hardware test.

**h12, h15 and h21 say whether a source is a vector or a broadcast scalar.** Broadcasting one
operand of `gl_Position = a0*a1 + a2` to `vec4(a.x,a.x,a.x,a.x)` and leaving the other two as
they were clears one bit each, and the three operands take three different bits:

| broadcast | h12 | h15 | h21 |
|---|---|---|---|
| none (`a0*a1 + a2`) | 1 | 1 | 1 |
| a2, the addend | 1 | 0 | 1 |
| a1, srcb | 0 | 1 | 1 |
| a0, srca | 1 | 1 | 0 |
| all three | 0 | 0 | 0 |

`fieldmap.sh man_bc.mf abc` over the eight variants prints 8 distinct values with no warning,
and the only fit is `abc[1..1] at h12-h12 (inverted)`, `abc[0..0] at h15-h15 (inverted)`,
`abc[2..2] at h21-h21 (inverted)`. h21 is the srca bit and sits in the h19-26 group, not in
h9-17; that is why h19-26 reads 0x14 for a vector srca and 0x10 for a broadcast one, which is
the whole of the census's 0x14/0x10 split. A broadcast source needs no second lane of its
pair, so these look like lane enables -- but they are **not** the three 3-bit lane-select
fields the census first suggested: h9-11 never left 0 in any family, and h12-14 and h15-17
carry only their low bit. The same broadcast to a single lane instead moves a *pair number*
bit -- `fieldmap.sh man_ln0.mf lane` puts `lane[0..0] at l18-l18` for srca, `man_ln1.mf` puts
`lane[0..0] at l20-l20` for srcb, `man_ln2.mf` puts `lane[0..0] at h13-h13` for the addend,
each 4 distinct values with no warning -- so a broadcast selects which register of the pair
the value comes from, and h13 is the addend's half of that. **corpus only**; the probes
`h12_srcb.txt`, `h15_addend.txt`, `h21_srca.txt` and `h13_addend_lane.txt` are the hardware
test.

**h7-17 and l19-20 are otherwise not decoded.** The rest of h7-17 (h9, h10, h11, h14, h16,
h17) and l19-20 vary across the corpus, but no family here moved them on their own: h16 and
h17 come with a constant addend, where the compiler materializes the constant in a register
and the number fields move with it, and l19-20 was never varied. h23 is set in every fma word
and never cleared, so it stays unnamed. The probes `ctl_base.txt` and `l1920.txt` bound the
last two. **open**, hardware pending.

**h23 is skipinv here too (hardware, tablet, 2026-12-20).** It is 1 in every word of the float
classes (0x00, 0x01, 0x03, 0x06, 0x07, 0x08), as skipinv nearly always is in the others. A
dependent read whose coordinate came from moves with skipinv clear took the right mip level along
triangle edges; one whose coordinate came from `frcp` and `fmul`, h23 set, did not (dEQP
texture_functions, biased against projected). The backend clears both on what feeds a read
(`s2_mark_helpers`). The classes 0x00, 0x03, 0x07 and 0x08 follow by the pattern, not by a run.

### USSE1 to USSE2 float op map (C 2026-12-14)

The question this answers: USSE1 (the SGX545) gives the float operations five classes --
0x00 the 3-source multiply-add family, 0x01 the scalar functions, 0x02 the dot products,
0x03 min/max, 0x04 the derivatives, 0x05 the moves, 0x07 efo, 0x08 pack. Where did they
go on USSE2, where the fma family above is re-encoded? The compiler is asked for one
operation per shader inside a fixed frame, with a control shader that has none, and the
words that differ from the control are the operation's. Every shader is compiled twice,
once as a fragment shader and once as a vertex shader, and a field is **confirmed** only
when the two agree.

| USSE1 op | USSE1 class | USSE2 class + opcode bits | status |
|---|---|---|---|
| fmad | 0x00 h9-10 | 0x00 (see the section above) | confirmed (elsewhere) |
| fadd / fmul | 0x00 h9-10 | 0x01, l12 = 1 add, 0 mul | confirmed (elsewhere); add **on hardware** (M10, H9, H11) |
| fsub | 0x00 (fmad, negated) | 0x01, l12 = 1 with h5 set | confirmed; **on hardware**: h5 negates srcb (M11) |
| frcp | 0x01 h9-10 = 0 | 0x06, h9-10 = 0 | confirmed; **on hardware** (two value sets) |
| frsq | 0x01 h9-10 = 1 | 0x06, h9-10 = 1 | confirmed; **on hardware** (two value sets) |
| flog2 | 0x01 h9-10 = 2 | 0x06, h9-10 = 2 | confirmed; **on hardware** (two value sets) |
| fexp2 | 0x01 h9-10 = 3 | 0x06, h9-10 = 3 | confirmed; **on hardware** (two value sets) |
| fsqrt | 0x01 h9-10 = 4 | **no word**: rsq (1) then rcp (0) | confirmed |
| fmin | 0x03 h9 = 1 | 0x01, l12-14 = 5 | confirmed; **on hardware** (two value sets) |
| fmax | 0x03 h9 = 0 | 0x01, l12-14 = 6 | confirmed; **on hardware** (two value sets) |
| fdp2 | 0x02 | 0x03, h20-22 = 0 with sel2 = 4 (lane 2 reads zero) | **on hardware** (two value sets); see "The dot products on hardware" |
| fdp3 | 0x02 | 0x03, h20-22 = 0 | **on hardware** (two value sets) |
| fdp4 | 0x02 | 0x03, h20-22 = 1 | **on hardware** (two value sets) |
| fdsx / fdsy | 0x04 h9 | 0x01, l12-14 = 3 / 4 | probable; hardware ran them, 0 on uniform input only |
| fsubflr (fract) | 0x00 h9-10 = 3 | 0x01, l12-14 = 2 | probable |
| floor, ceil | no USSE1 op | 0x01, l12-14 = 2; same word as fract, see below | probable |
| abs, neg | modifiers, not ops | h6 (abs) and h5 (neg) on the source | confirmed |
| mov / movc | 0x05 | 0x07 (the move) and 0x09/0x0f (the compare) | probable |
| efo | 0x07 | not asked for | — |
| pck | 0x08 | not asked for | — |

**Where the rest went.** Three of USSE1's float classes were emptied into the two that
the fma family already claimed, and one op got a class of its own. The scalar functions
(frcp, frsq, flog2, fexp2) are class **0x06**, which the class table above had recorded as
fmad16 and as "decodes, meaning not checked" -- so the SGX545's hw1 sub-op field lands in
the *same* place on USSE2, h9-10 of the high word, and `1.0/x`, `inversesqrt`, `log2` and
`exp2` differ in nothing else (four vertex shaders, four fragment shaders, all agree).
fsqrt has no word of its own: it is rsq followed by rcp, eight class-0x06 words in the
fragment case and three in the vertex case, so it stays a sequence rather than one class.

min/max and the derivatives are class **0x01**, the class that carries add and mul
(the dot products are class 0x03, as the table says). Within it, **l12-14** is the
sub-op: `101` min, `110` max, `010` fract and the floor family, `001` add, `000` mul.
abs and neg are *not* in that field -- in a fixed shape they are a source modifier in
the high word (h6 and h5), which is why an `abs(a) + b` and an `a + b` differ
in one bit and nothing in the low word. The dot width was first read as l15, with l14
for the two-component case; those are lane-select bits, and the width is h20
(**corrected on hardware**, "The dot products on hardware" below).

**The derivatives are in the same three-bit field, not at l13 and l14 one bit each**
(census, 2026-12-14). Every class-0x01 word of the lab outputs was counted by its
l12-14 value: 706 words at `000`, 284 at `001`, 95 at `010`, 31 at `011`, 29 at `100`,
23 at `101`, 17 at `110`, and none at `111`. The 31 words the dFdx shaders produced all
read `011` and the 29 the dFdy shaders produced all read `100`, so dFdx is sub-op 3 and
dFdy sub-op 4; l13 is set in all 31 and l14 in all 29, which is the page's earlier
reading of them, but as the low two bits of this field and not two separate bits. Sub-op
`111` never appears. Both derivatives were seen in a fragment shader only, so they stay
**probable**.

The census also weighs the floor family's h5: 93 of the 95 `010` words leave it clear and
the two that set it are `floor(u) + v`, where it is the addend's negate rather than a
floor/ceil choice. So **h5 does not pick floor from ceil**. Which bit does was settled
afterwards by the rounding lab below: **no bit does**, because sub-op 2 is one operation.

### A sampled texel as a float: unpack at the sample (oracle, 2026-12-15)

**Status: spec side, 2026-12-15. Nothing here has run on the GPU.** A plain
`texture2D` whose coordinate is a varying costs no word: the PDS samples, and the texel
arrives in one pa register already packed U8 (4 channels in one 32-bit register; the
hardware record is sgx544-a31.md, round 45). This section asks how that packed value
becomes floats for arithmetic. All **oracle**: The stock compiler on the PC, our own
shaders, compiled into the spec-side workspace (families `c.glsl`, `c2.glsl`,
`j.glsl`, `g.glsl`, `tr.glsl`, `st2.glsl`, `st3.glsl`, `chk.glsl` and `i8.txt`; manifests
`texunp-src`, `texunp-fmt`, `texunp-ldep`).

**The answer: there is no unpack word.** Nothing in any shader here converts U8 to
float with a field of its own — no class converts 8-bit lanes to floats. Instead the
sample **writes floats**: the same shader read arithmetically carries `wdf`'s control
word h16-31 = 00080000 (`...f9200800`) where the same read moved straight to
`gl_FragColor` carries 00000000 (`...f9200000`). Moving the texel does not move those
bits, only using it does (a read times `vec4(1.0)`, which folds away, keeps them 0).
The bits are in the `wdf`'s high word, not in the sample's (the 0x1c word is
`e0000000 e001c484` and is the same before and after), so they are the wait's control
and not a field of the sample itself. The table in "0x08: conversions and the color
pack" reads a varying arriving as U8 to the color output the same way: a `highp`
`gl_FragColor = v` ends in a pack that converts float to unorm, `mediump` and `lowp`
give one other word, and no instruction pre-converts the varying. So a float result
out of `texture2D` (any precision: a highp, mediump and lowp `texture2D(s, v)` all
give main 0) is produced at the sample, and the shader's first float instruction takes
a float (below). **probable** for "the sample writes floats": one bit field, in one
family, and the readback has not been done. What the field's other values mean, and
whether a lowp `texture2D` in a lowp expression (main 0, so untold here) gives U8
lanes instead, are **open**.

**Which register the conversion reads (hardware, 2026-12-20).** 39 register-only pixel programs of
our own (`SGX_FS_WORDS`, runs-2026-12-20/gl3/probes/f16src and f16src2; every pixel the same, no
fault) gave r0-r31 a value of its own in each half and ran the move from one of them. X is the pair
in the field l8-13, Z the pair in the field l1-6:

| source format, h9-11 | selects | what is read |
|---|---|---|
| 5, F16 | x, y | the low and the high half of register 2X + (Z & 1) |
| 5, F16 | z, w | the same two halves again |
| 0, U8 | x, y | bytes 0 and 1 of register 2X where Z is even, 2 and 3 where it is odd |
| 0, U8 | z, w | the same of register 2X + 1 (only Z even was run) |

Z's bank does not matter (a pa source with Z in r read the same). So the usual form, one pair in both
fields, reads the register beside the one meant whenever that pair is odd: r2 reads r3 and r6 reads
r7, while r0, r4 and r12 read themselves. Our compiler did that until this date: a texel's blue and
alpha were wrong where their copy was in an odd pair. It also means that pa1 can be read with no copy
(X = 0, Z = 1), which the compiler does not use yet.

**The source format the compiler uses.** A class-0x08 word in these programs is either
the pack or the compiler's scalar `movi` (its l23-27 = all ones, idst in l21-22). The
`movi` in the `dep` family (index 3 of 6) takes the texel into the fma, and with the
fma's sources varied (texel times texel, times a uniform, times a varying, plus a
uniform, plus a varying; five programs, five values, no `warn:`), nothing in it
follows — l29 and l31 only move with a varying against a uniform elsewhere in the same
register (a program with `v.xy * v.zw` and `* v` writes pair 1 where `* u` writes pair 2,
and the `movi` reads pair 2 in both). The copy to a temporary is where precision shows:
with the texel copied to a highp, mediump or lowp temporary before the fma (`fmt`: one =
highp, two = mediump, three = lowp, three programs, no `warn:`; label value 1 +
precision), the move's word is `af998002 40c00dbc` (highp), `af998000 40c10bbc` (mediump)
and `af9d8000 40c101bc` (lowp), and the fma beside it keeps the high words and changes
only its movement (0f998002, 0f998000, 0f9d8000). The code in the move's word (h9-11,
l18, l1, h16) is one field: `fmt[0..1] at h9-h10 (inverted)` and `fmt[1..1] at l1-l1
(inverted)` and `at h16-h16` in label order, h9, h11 and l18 in another, and given the
compiler's own move to a mediump or lowp temporary from the census (`a01d8000 40810a3e`
for both), the run's confounders (l18, h11) are that field's top bits and the fit is an
accident of three labels. So the run says only that the three words differ at h9-h11,
l1, l18 and h16; which bits are the format code is **open**. mediump's and lowp's
format codes are the docs' F16 and C10 (ISA.md), so the two are told apart in the
compiler's words; a copy to a mediump *or* lowp temporary gives the fma a source in
that format, and the fma taking it is class 0x08 rather than the float 0x00-0x01.
Without a copy the texel reaches the fma as the `movi` writes it, and nothing in the
fma or the `movi` then says which format that is. That it is f32 is a reading of the
sample's behavior (the paragraph above): **probable**. That the texel's lanes in the
`movi` are U8 is its text in the census move (`dest` four U8, `src` four U8, from
docs/ISA.md); **probable**, since this run never read the lanes.

**What the compiler picks for the three precisions.** Float arithmetic reads the
sample's floats as they arrive, at f32, in mediump and lowp as in highp (the census's
`f_add` and this section's dependent-read and copy frames all use the highp fma forms).
A lowp *shader's* float multiply of two sampled texels is not the fma path:
`texture2D(s, v) * texture2D(s, v)` is `90400000 08244186` at mediump and highp and
`a0000000 90807982` at lowp, a class-0x00/0x01 word at one precision and a class-0x10
word at the other, and this section has not decoded either. A `texture2D` times a
uniform or a varying is a float fma at lowp and highp alike. (Superseded in part, 2026-12-15: a texel times a uniform or a varying at mediump and lowp is the F16 class 0x02, not the fma -- see "F16 arithmetic" below. A texel times a texel is still the class-0x00/0x01 word at mediump and highp.) So the compiler keeps the
*sampled* texel in floats and switches the arithmetic to the lowp classes by the
shader's precision, not the texel's format.

**The channel order of the packed texel.** The component swizzles of a texel moved
straight to `gl_FragColor` come out as pack words whose lane selects name the source
components: `.xxxx` is `a0000000 4081003e`, `.yyyy` `a0094001 4081003e`, `.zzzz`
`a0128002 4081003e`, `.wwww` `a01bc003 4081003e`; `.wzyx` and `.bgra` (the same
shader, byte for byte) are `a0220003 4081000e` then `a0200001 40810032`, exactly what
a move of a vec4 in RGBA gets (the table in "0x08"). The compiler treats the texel as
an RGBA vec4 and names lanes x y z w, only at the output pack's byte conversion, never
per input channel. So **the compiler's words do not say which of the packed texel's
bytes is red**: the unpack, byte by byte and lane by lane, is the sample's, and a
texel's byte order in memory is the texture state's (docs/ISA.md's "per-channel
format"). Our RGBA8888 uploads and BGRA output are a matter of those two, not of the
shader's words; **open** on the compiler side.

**The dependent read's `wdf`.** A dependent read (`texunp-ldep`, four programs, no
`warn:`) ends its `wdf` in 0000000 or 00080000; on the same side of the runs the
0x1c word's destination moves (`e0000000` against `e0200000`, the sample landing in
pair 1) with the coordinate computation's sources. That destination is the fma's
destination: with the coordinate fma's own sources varied and the rest of the frame held
still, the fma writes pair 0 when it reads a varying and a uniform
(`.xy * u.xy + .xy`) and pair 1 when it reads two varyings (`.xy * .xy + .xy`) — the
compiler's choice of register, **probable**. Round 45's pixel programs do not settle the
readback either (their texels were used through a pack to the output).

The disassembler names nothing new: the copy and the fma are its `movi` and pack forms,
and `wdf`'s high word is not a field any form names.

### F16 arithmetic: class 0x02, two lanes per word (oracle, 2026-12-15)

**Status: spec side, 2026-12-15. Nothing here has run on the GPU.** The question: a
texel used arithmetically, and a mediump varying, arrive as F16 pairs (sgx544-a31.md,
round 46). How does the compiler do F16 arithmetic with them, and what does it emit to
convert to and from float? All **oracle**: The stock compiler on the PC, our own
shaders, compiled into the spec-side workspace (`keep/*.glsl`, the shaders;
`build.sh` recompiles them into `out/`; manifest `f16-src-half`, run with the lab
folder as `OUTDIR`).

**Findings, in short.**

1. A fragment shader at mediump or lowp does F16 arithmetic in **class 0x02**, **two
   lanes per word**, and a full-vec4 op is one 0x02 word. `texture2D(s, v) * u` from a
   mediump varying and a mediump sampler is `e0040140 10a44786`: one word, then the
   color pack.
2. **There is no F16-to-F32 conversion word.** A highp use of a texel or a mediump
   varying is a class 0x08 `movi` (the move the page reads as a copy) plus the
   ordinary F32 class 0x01 op.
3. **There is no F16 add or F16 fma word.** An F16 add is the 0x02 word with l12 = 1;
   a fused multiply-add over a texel (`texture2D(s,v) * u + u`) is F32, class 0x00.
4. The F16 **move to the color output** is the ordinary class-0x08 pack
   (`a0040000 40810a3e` for a one-lane F16 value), the same word the F32 path ends in;
   nothing extra packs the pair. So the compiler never converts: it either writes the
   texel/varying straight out (`gl_FragColor = v`, main 0 and 1 word) or stays in F16
   for the whole expression and packs once at the end.
5. A **mediump varying arriving with a sample** (DOUTI b29) is one operand, pair 1
   (l15-21 bits 16-1), bank 3 (l30-31); the sampler's texel is the other, bank 2
   (l28-29). `t * v2` gives `a0040001 10a44786` and `u * t` `e0040140 10a40786`: the
   operand that moves is the varying, and it is the pair-number-plus-one that follows
   it. The high word's h17-h24 (the sampler's coordinate format) read 0x825 = `10a44786`
   for a mediump sampler over a texel used in F16, against two other values: the
   highp-statement fragment (`t * u` highp, which is F32) reads 0x824 (`8f04003c
   08a44784`, a different operand pair), and **two** three-lane F16 words read 0x82a
   (`10c4478a`: `u.xy * t.xy` and `u.r * t.g`); a four-lane word with the same pair
   fixed by a constant lane is 0x826 (`10a40086`). So bits 1 and 3 of that value move
   with how many lanes the word serves, and what they say is **open**.

**The one- and two-lane forms.** A one-lane expression (`vec4(t.r * u.r)`) is a class
0x02 word of `b0000004 10802082`-shape, and a two- or three-lane one (`u.xy * t.xy`) a
packed form (`b0040004 10a4b186`); v32 of such words is 2 or 4, and what that says is
**open**. The four-lane form is `e0040140 10a44786` with v32 = 6.

**The class 0x02 word, fields** (offsets are the compiler's, s0 = the constant, s1 = the
sampler's texel; a field is one bit unless a run says otherwise). Confirmed means four
or more distinct values and no `warn:`; probable means two or three.

| field | bits | what | status |
|---|---|---|---|
| op | l19-20 | 0 mul (the shade kernel), 1 add, 2 sub (the shade kernel, `e0111100 10c000aa`); in the compiler's one-lane kernel the same bit sits at h2, and h3 is it in the four-lane "unshade" kernel | **probable** (four-lane: mul/add/sub in one shape, `op[0..1] at l19-l20`, `op[1..1] at h5-h5`, `op[0..1] at h21-h22`; one-lane: `u.r * t.r` against `u.r - t.r` moves the same three bits, in two values only) |
| s0 high half | l15, l18, l21, h18 | set when the constant is read from the high half (u.a) and clear for the low (u.x) | **probable** (`f16-src-half`, three values; one bit drives all four positions) |
| s1 high half | l2, l8, l16, l19, l28, l30, h2, h13, h21 | the same for the sampler's texel (t.g vs t.r), and for the uniform when it is the first operand (u.g vs u.r, u.a vs t.r) | **probable** (two or three values per run, `l15`-style confounders from the lane) |
| pair numbers | l15-21 bits 16-1 (s1), l0-6 and l8-14 (s0) | the F16 pair each operand reads | **open** (no sweep) |
| operand banks | l28-31 (s1), and s0's | 0 varying/input, 2 sample, 3 uniform/constant in these words (s1 l30-31 = 3, s0 l30-31 = 0 for a varying, 3 for a uniform) | **open** (nothing banked r/o) |
| second row | the word after a two-row form | the second lane, an F16 move of operand s0 with l28-31 = 2 (the sampler's pair) | **open** |
| kernel | h30-31 | 0 for the one- and two-lane kernels, 3 for the four-lane one | **probable** (constant over each program, two outcomes) |
| class | h27-31 | 0x02 | — |

So `texture2D(s, v) * u` reads pa0-pa1 (the pair at l15-21 bits 16-1) as s1 and u's
pair as s0, lane 0 of each in the low half, and multiplies them. A mediump varying
shares the form: `t * v2` gives `a0040001 10a44786` (operand s0's number 1) and `t * u`
`e0040140 10a44786` (uniform). The `.r * 2.0` case is **not** an F16 kernel over a
texel: it is a lowp class-0x12 sopwm (`b000004a 908079c2`) or a constant class-0x0a
word (`e0000500 5081000a`), so an immediate folds into the lowp path.
**F16 add and fma.** An add uses the same word, `e0091100 10a00086` for `t.r + u.r`
against `e0090100 10a00086` for the multiply (one bit); in the shade kernel an add
looks like `e0041140 10a44786`. The three operations in one shape differ in op bits
and operands only (one shape, `texture2D(s, v).r` against `u.r`), and no word carries a product and an addend
at once: a mediump F16 word never appears in a `t * u + u` program, which is class 0x00
(fma, `f0000145 04a09286`). Whether the hardware's 0x02 has an fma form this compiler
never picks is **open** (the SGX545's fmad16 suggests it may).

**F16 to F32.** `highp float x = texture2D(s, v).r` read highp and used
(`x * u.a`, `x + u.r`) is `a0040000 40810186` (class 0x08, the `movi` the page calls a
copy, the texel's pair as source) then the F32 class-0x01 word; `sin` adds a 0x12 word
and the pack. A mediump varying read by a highp statement gives the same `movi`
(`a0040000 40810186`) then `b0000004 08801082`. So the conversion is the move's
reading of the F16 pair as F32 **probable**: the compiler picks the move only for
highp, but nothing here reads the lanes back, and the same `movi` shape in highp and
mediump (below) leaves the compiler's format code open. **No F32-to-F16 conversion was
seen either**: nothing converts a highp value down into an F16 expression in this
corner.

**The pack.** `gl_FragColor = <F16 value>` is one class 0x08 pack,
`a0040000 40810a3e` for one lane (`a01d8000 40810a3e` for four), the same word the
mediump and F32 paths end in. A mediump `gl_FragColor = a` that is only a varying
costs one word (`a01d8000 40810a3e`) against the highp `a01d8002 40800c3e`: h9/h10 = 1
is the mediump F16 value and h9 = 1, h10 = 0 the highp one (**probable**, one pair;
consistent with the pack's precision discussion above). Whether the pack's source is
already F16, so that the h9-h10 code tells the pack not to reconvert, stays **open**.

**Vertex: no F16 arithmetic there.** In a mediump vertex shader every float op seen
(fma, add, mul, by uniform, attribute, varying, immediate, 2.0) is the F32 class
0x00/0x01, byte-identical to the highp program; the only precision effect is an
attribute load different at h15 (`b0040005` mediump against `b0040004` highp,
**probable**, one pair). So either the compiler computes vertex positions at highp or
it has no F16 vertex math; the page's lowp census says the same.

**Rules for a compiler.** (A) Stay in F32: a texel or a mediump varying read by a
highp statement becomes F32 through the class-0x08 move with the pair as source and no
modifier, and everything else is the ordinary F32 path; the pack re-encodes at the
end. (B) Stay in F16: a mediump/lowp fragment expression over texels and varyings is a
class 0x02 word per two lanes, the op in l19-20, the high-half selects at the bits
above, the varying in pair 1 bank 3 and the sample in bank 2, then one pack. Which
of the two our compiler needs depends on the hardware only in that the 0x02 word's
meaning is still unrun: the o0 probes to run first are a 0x02 mul of two pa pairs with
l19-20 = 0 and 1, and the same word with l15, l18, l21 and h18 each flipped, to see
the half each lane reads.

**Open.** The per-lane samples (`texture2D(s, v).r * u.a`) run in the compiler's
"slow" kernel with one lane per word, and nothing above pins their form. The pair
numbers and the operand banks of the four-lane form were never swept. The color
pack's exact reading of an F16 source is not settled either. So for our compiler, path
(A) is the one this corner supports.

Manifests (`tools/usse2/manifests/`: `f16-src-half`, the constant's half, three words).
Until those run on hardware, neither
reading should drive the compiler: the form our compiler emits today (F32 throughout,
with the class-0x08 move as its only unpack) is the one this corner shows the compiler
takes for every highp use, so path (A) needs no word that has not run.

Manifests (`tools/usse2/manifests/`): `texunp-src` (the move's source kinds, five
values), `texunp-fmt` (the copy's precision: `fmt[0..1] at h9-h10 (inverted)`,
`fmt[1..1] at l1-l1 (inverted)` and `at h16-h16`, with l18 and h11 as confounders,
**probable**, because three variants cannot confirm; with the labels taken in a
different order the three bits follow the low label bits instead, so the run says the
three words differ at h9-h11, l1, l18 and h16 and no more), `texunp-ldep` (the
dependent read's `wdf` and destination).

#### Class 0x02 on hardware: the four-lane F16 multiply and add (superopt4 probe r5, 2026-12-28)

Implementation side, the A31's pixel task (16-register window), no faults. The words were built from the
field table above, not copied: source A pair 1 (r2, r3), source B pair 2 (r4, r5), destination pair 3,
l18 set, the four-lane form's high word with h0-1 = 0. a = r2, r3 held the F16 halves (1.5, -2.25),
(3.0, 0.125) and b = r4, r5 held (2.0, 4.0), (0.5, -1.0). Run folder
`runs-2026-12-28/superopt4/probe` (`gen.py`, `run5.log`).

- **One word is a vec4 F16 multiply** (`00c40081 10a44784`): r6, r7 = (3.0, -9.0), (1.5, -0.125).
  Lane k of a pair is half k of its four halves: the first register's low and high, then the second
  register's low and high. The result fills the destination pair the same way. **confirmed.**
- **l12 set makes it an add**: (3.5, 1.75), (3.5, -0.875). **confirmed.**
- **Banks.** Source A from pa (bank 2, pair 0 = pa0, pa1) gave the multiply's values. The destination in
  pa (h0-1 = 2, pair 3 = pa6, pa7) held them too. Source B from bank 3 reads sa: with sa20, sa21 as the
  draw left them (0x40800000, 0x3f800000), lanes 1 and 3 gave -2.25 *2.25 and 0.125* 1.875 and lanes 0
  and 2 zero, the products of those halves. **confirmed** for r and pa, **probable** for sa (sa21's
  value comes from two reads, not a direct one).
- **B's half selects, one bit a lane, set = the register's high half**: lane 0 l15, lane 1 l18, lane 2
  l21, lane 3 h18. The four-lane form has l18 and h18 set and l15 and l21 clear, so each lane reads its
  own half. l15 set gave lane 0 = 1.5 *4.0; l18 clear gave lane 1 = -2.25* 2.0; l21 set gave lane 2 =
  3.0 * -1.0. h18 was already set in the base word, so flipping it on changed nothing. **confirmed** for
  l15, l18 and l21, **probable** for h18. Source A's half selects were not swept (the oracle table's
  l16, l19 and high bits are the candidates).
- So the oracle's "two lanes per word" is the one- and two-lane kernels; the four-lane form does a vec4 in
  one word. No fma form, negate or write mask was tried (superopt5's r6 below did: write mask, abs and
  negate, B's three-bit lane selects with constants, A's coded swizzle).

A compiler can use it for mediump vec4 products and sums over F16 texels and varyings: texel * uniform is
one word, then the F16 pack (h9-11 = 5) from the destination pair. The F16 constant must be an F16 pair in
r, pa or sa. Our compiler does not use it yet.

#### Class 0x02 on hardware: the four-lane word's other fields (superopt5 probe r6, 2026-12-28)

The same base word and values as above (`00c40081 10a44784`: r6, r7 = r2, r3 times r4, r5), each
candidate bit flipped alone: l13, l14, l16, l17, l19, l20 and h2-h26 (`runs-2026-12-28/superopt5/probe`,
`gen.py` GEN=r6, `r6.list`; A31 pixel task, no faults but h20). Lanes are named x y z w (the four
halves of a pair, as above); the destination pair is marked beforehand, so an unwritten lane shows the
mark. Values below are lane 0, 1, 2, 3 of the result.

- **B's lane select is three bits a lane, not one**: lane 0 l15-17, lane 1 l18-20, lane 2 l21 h2 h3,
  lane 3 h18 h21 h22 (low bit first). Values 0-3 read B's x, y, z, w; **4 reads 0.0, 5 reads 1.0,
  6 reads 2.0, 7 reads 0.5**. The base word's selects are x y z w (lane 1: l18; lane 2: h2; lane 3:
  h18 h21). Seen: l16 lane 0 = 1.5 *0.5 (z); l17 lane 0 = 0 (4); l19 lane 1 = -2.25* -1.0 (w);
  l20 lane 1 = -2.25 (5, times 1.0); h2 clear lane 2 = 3.0 *2.0 (x); h3 set lane 2 = 6.0 (6, 3.0*
  2.0); h21 clear lane 3 = 0.125 *4.0 (y); h22 set lane 3 = 0.125* 0.5 (7). **confirmed** for the
  field places and 0, 1, 2, 3, 4, 5 and 7; **probable** for 6 (its product equals lane 2 reading x
  of a 2.0).
- **Write mask: h7, h8, h9, h10 = lanes 0, 1, 2, 3** (set in the base word; each cleared left its
  lane's mark and wrote the others). **confirmed.**
- **Source modifiers**: h4 = abs of A (lane 1 became 9.0 = |-2.25| *4.0, the rest unchanged),
  h5 = negate A (every lane's sign flipped: -3.0, 9.0, -1.5, 0.125), h6 = abs of B (lane 3 became
  0.125* |-1.0|). **confirmed** for h4 and h6 (the one lane with a negative operand moved),
  **probable** for h5 (negate of A or of the result: the same values here).
- **A's swizzle is one coded field, h12-h16, not a select a lane.** The base word's value is 4
  (h14 alone) for x y z w. Seen: 0 (h14 clear) x x x x; 5 (h12 set) y z w w; 6 (h13 set) x y z z, below; 12 (h15 set) y z x z; 20 (h16 set) not a swizzle of A (lane 0 0x2633,
  lane 1 NaN: another source). **confirmed** that the field moves A's lanes; the code table beyond
  0, 4, 5 and 12 is **open**. So a compiler keeps A in x y z w order and swizzles through B.
- **l12-14 look like an op field** (l12 set is the add, above): l14 alone gave B - A (0.5, 6.25, -2.5,
  -1.125), l13 alone B - floor(A) (1.0, 7.0, -2.5, -1.0). **probable** (one input set each).
- h13 set (A swizzle code 6) fits A x y z z, class 0x03's order table, as codes 0, 4, 5 and 12 do:
  **probable**.
- No visible change: h11, h23, h25. h17 set: every lane 0 (0x80000000, 0). h19 and h26:
  nothing written; h24: lane 0 not written; h20: the task faulted (7 dmesg lines, recovered). **open.**

#### Class 0x02 on hardware: the op field l12-14, every value (superopt6 probe r7, 2026-12-28)

The base word of the two sections above (`00c40081 10a44784`: r6, r7 = A (r2, r3) op B (r4, r5), each lane its
own half) with l12-14 set to each of 0-7, over two input sets: set 1 A = (1.5, -2.25, 3.0, 0.125), B = (2.0, 4.0,
0.5, -1.0); set 2 A = (2.75, -1.5, 0.25, -3.25), B = (1.0, 0.5, -2.0, 8.0) (fractions and negatives in every
lane). A31 pixel task, no faults (`runs-2026-12-28/superopt6/probe`, `gen.py` GEN=r7, `r7.list`). Lanes x y z w:

| l12-14 | set 1 | set 2 | op |
|---|---|---|---|
| 0 | 3.0, -9.0, 1.5, -0.125 | 2.75, -0.75, -0.5, -26.0 | A * B (`fmul16`) |
| 1 | 3.5, 1.75, 3.5, -0.875 | 3.75, -1.0, -1.75, 4.75 | A + B (`fadd16`) |
| 2 | 1.0, 7.0, -2.5, -1.0 | -1.0, 2.5, -2.0, 12.0 | B - floor(A) |
| 3 | 0.5, 6.25, -2.5, -1.125 | -1.75, 2.0, -2.25, 11.25 | B - A |
| 4 | 0.5, 6.25, -2.5, -1.125 | -1.75, 2.0, -2.25, 11.25 | B - A |
| 5 | 1.5, -2.25, 0.5, -1.0 | 1.0, -1.5, -2.0, -3.25 | min(A, B) |
| 6 | 2.0, 4.0, 3.0, 0.125 | 2.75, 0.5, 0.25, 8.0 | max(A, B) |
| 7 | -4.625 in every lane | -24.5 in every lane | dot(A, B), all four lanes, in every lane written |

**confirmed** for every value (two input sets each, four lanes each). 3 and 4 gave
the same values on both sets; what tells them apart (rounding, a modifier's meaning, NaN handling) is **open**.
floor in op 2 rounds towards minus infinity (-1.5 -> -2, -3.25 -> -4), so it is not a truncation. Op 7 is a
four-lane F16 dot product broadcast to every written lane: one word for a mediump `dot(vec4, vec4)`. With B's
constant selects it should also give a three-lane dot (w select 0.0) or a sum of A's lanes (all 1.0): not run.
What a compiler can use: `fsub16` (op 4, reversed operands: B - A), `fmin16` / `fmax16` (ops 5 and 6: a clamp to
0.0 or 1.0 through B's constant selects should be one word each (selects with these ops not run)), `fdp4_16` (op 7), and B - floor(A) (op 2; the fract of
A is A - floor(A), which this form does not give in one word). Only F16 values in the normal range ran.

#### Class 0x02 with B in the secondary bank, over a texel's F16 pairs (superopt7, 2026-12-28)

`fmul16 pa0, pa0.xyzw, b3_K.xxxx` (A = the texel's two F16 registers in pa as the sampler returned them,
R G then B A halves; B = an sa register holding the uniform's four F16 lanes packed per draw; ASW code 4,
write mask h7-10 all set) then `pck o0` (h9_11 = 5) as a two-word pixel program: glmark2 terrain_overlay's
`texel * opacity` ran on the A31 and the S4 with the same 512x512 checksum and center pixel (89 133 88 168) as the
seven-word F32 program, so **B reads bank 3 (sa) like class 0x01's B, and A and the destination
take pa**: **confirmed** (two devices, 8 runs each). The B lanes follow the texel's register order (lane 0 = the
texel's B for a BGRA return; the compiler maps the uniform's components {2, 1, 0, 3}). Time 5.28 -> 2.20 ms on
the S4, 8.46 -> 3.62 on the A31 (8 blended draws of 512x512). The emulator gives blue 89 where the hardware gives 88, for both
programs alike (so not the fmul16): a 1-LSB difference in the emulator's sampling or pack, **open**.

#### The rounding family: sub-op 2 is one op, and the compiler builds the rest (C 2026-12-14)

**On hardware (C 2026-12-14): sub-op 2 computes fract, and floor is built from it.** Probes on
the tablet ran the compiler's two sub-op-2 words over r0 = 2.75, with the destination set to
o0 (bank h0-1 = 1, pair l22-27 = 0: the compiler's words have pair 60 there):

- the word from the `fract` program, `00042000 08a44f81`: o0 = 0.75 (0x3f400000) on 4096/4096
  pixels;
- the word from the `floor` program, `00002000 08824f81`: also 0.75, on about 1000 of 4096
  pixels, with r1 unset and then also with r1 = 2.75. The rest vary per pixel, so one of its
  sources (the fields where it differs from the fract word: l18, h17, h18, h21) reads
  per-pixel data. Which one is open.

So the op is fract, in both programs, and the compiler builds `floor(x)` as `x - fract(x)`
with the class-0x01 word after it (negprod set), and `ceil(x)` as `-floor(-x)`. The
fieldmap results below (no selector bit) agree. The disassembler's `ffract` name stands.
**confirmed** for the fract word (two runs with different sentinels, uniform), **probable** for
the floor program's word.

**Correction (C 2026-12-14): ceil is built from floor, not encoded the same.** The whole
programs differ. In the spec-side workspace (`floor(a0) * a1 * a2` against `ceil(a0) * a1 * a2`),
`ceil` adds a multiply before the shared rounding word that negates the input
(`9f040001 08a51fa4`, negprod = 1), and the multiply after it has the opposite negate to
`floor`'s (`8f0400bc 08a44f84` negprod = 0, against floor's `0f040f3d 08a44fa4` negprod = 1).
So `ceil(x)` is compiled as `-floor(-x)`, with the negates folded into the neighboring
words. The rounding word itself (`4f00203c 08824f80`) is a floor. That `fract`'s word
differs from it only in operand bits fits fract = x - floor(x) folded into one word, or a
separate fract variant. Which one is still open. The text below compares only the one
word, and its "same word" means that.

The question was which bits of l12-14 = 2 pick fract from floor from ceil from trunc.
The answer is that there are no such bits: **`floor` and `ceil` compile to the same word,
and so does `fract`'s own word in some frames.** Three frames were run, each a family of
shaders identical except for the one function, with the same operand and the same
component, vertex and fragment, over 19 shader files and 96 class-0x01 sub-op-2 words:

- **The multiply frame.** `vec4 w = vec4(op(a0)); gl_Position = vec4(w.xyzw) * a1` --
  `op(a0)` and `a1` in every shader, one function changed. The op's word is byte-identical
  for `floor` and `ceil` (`4f00203c 08824f80` in five independent shader sets that used
  this frame), and differs from `fract`'s (`0f042f3c 08a44f84`) only in the operand and
  immediate fields, not in any selector: the differing bits are l8-l11, l18, l30, h2, h17,
  h18 and h21, none of them a sub-op or a mode bit. The sets are `fe.glsl`, `fg.glsl`,
  `fl.glsl`, `fk.glsl` and `fm.glsl` under the spec-side workspace, each its own file with its
  own compile. **probable**, not confirmed, because the same shader shape was not held
  across two stages: only vertex shaders gave a fixed shape whose word could be read, the
  fragment stage's float work landing in the secondary program (read there, and the same
  conclusion, but by census rather than by a held shape).
- **The add frame** (`op(a0) + a1`) gives `floor` `8f0420bc 08a44fa4`, `ceil`
  `800420bc 08a44185` and `fract` `0f042f3c 08a44f84`. Here the three do differ, but only
  because the stock compiler scheduled the add differently around each: `floor`'s word carries h5 and
  the addend's negate, `ceil`'s carries a `limm` of 1.0 in the same slot the other two use
  for a uniform load. All three still read l12-14 = 2.
- **The subtract frame** behaves the same way as the add frame.

The compiler's own op list carries `FRC` (13), `FLR` (14), `RND` (17) and `CEIL` (18), so
the four functions are four distinct UniFlex ops, but `run.sh`'s `-u FROM:TO` rewrite
settles what reaches the word: rewriting `FRC` to `RND` in the multiply frame turns
`fract`'s word into `floor`'s and `ceil`'s (`4f00203c 08824f80`), while rewriting `FLR`
or `CEIL` to `RND` leaves all three words unchanged -- so `RND` is not a fourth rounding
mode the word can name, and `FLR`/`CEIL` already share one word. The four rewrites and
the baseline, one table: a script in the spec-side workspace over `orn/`.

**trunc is not an op at all.** GLSL ES 1.00 has no `trunc`, and the compiler's expansion
of one written as `sign(x) * floor(abs(x))` is `ABS`, `FLR`, `SGN`, `MUL`, `SUB` -- five
UniFlex ops over several words, with `SGN` in class 0x07, not class 0x01. The earlier
`ktrunc` shader (`u - floor(u)`) produced a single sub-op-2 word
(`08a44784`), the same word `fract` produces: it measured `fract`, not `trunc`.
`sign` never yields a sub-op-2 word (`SGN` compiles to three class-0x07 words). `mod`
does reach sub-op 2, but as part of its own expansion: `DIV`, `FLR`, `MUL`, `SUB`, so
`mod` is a sequence with a floor inside it, not a fourth rounding mode.

So the l12-14 census reading stands, and the "floor family" is **one** operation, not a
family that a bit picks within.

The field itself was pinned twice with no `warn:` and four distinct values, once per
frame, and both print the same three lines. Over its outputs, word 2
(`m61.txt`: `sub=0 cmul.txt 2`, `sub=1 cadd.txt 2`, `sub=5 cmin.txt 2`, `sub=6 cmax.txt 2`,
the four two-source ops at one program length):

    sub: 4 variants, 4 distinct values, class 0x01
      l12  sub[0]
      l13  sub[1]
      l14  sub[2]
    fields:
      sub[0..2] at l12-l14

and over `ofg` word 0 (`m70.txt`, the same four at the other frame's word 0):

    sub: 4 variants, 4 distinct values, class 0x01
      l12  sub[0]
      l13  sub[1]
      l14  sub[2]
    fields:
      sub[0..2] at l12-l14

What could not be pinned is a bit *inside* sub-op 2, and that is the finding: every
manifest of the three functions alone prints `1 distinct values`, with no `warn:` and no
confounder, because the word really is the same. `m62.txt`, `m71.txt` to `m74.txt` are
those runs. A field is **confirmed** only when it is the sole fit with no warn, and a
three-variant run under four distinct values would be **probable** at best in any case,
so nothing here is added to the confirmed set.

Manifests (compiler workspace the spec-side workspace): the shaders are `fe.glsl` to `fp.glsl`
(one function per shader, fixed frames); `m61.txt` and `m70.txt` are the fieldmap runs
that pin the field itself, `m62.txt`, `m71.txt` to `m74.txt` the ones that look for a
bit inside sub-op 2 and find none. `tab.sh`/`tab.awk` print a shader's main-program
words by class and sub-op; `sectab.sh`/`sec.awk` do the same for a fragment shader's
secondary program, where the fragment stage's float work lands.

#### The rounding op's operands: fract is not a mode of it (C 2026-12-14)

The question left above open was whether `fract`'s different word means a separate
mode bit inside sub-op 2, or the floor op fed different operands. **It is operands.**
Three readings agree, and none of them leaves a bit unexplained that could be a mode.

**The rewrite is the decisive one, and it was read again here.** `-u 13:17`
(`FRC` to `RND`) in the multiply frame turns `fract`'s word into `floor`'s and
`ceil`'s byte for byte (`4f00203c 08824f80`), with the program's length unchanged at
five words and the neighboring words' positions unaltered. A mode bit cannot do
that: rewriting the opcode the compiler *asked for* cannot reach a bit the hardware
word uses to pick a mode, unless the compiler's choice is what fills those bits.
`-u 14:13` (`FLR` to `FRC`) goes the other way and gives `floor` the `fract` word
(`0f042f3c 08a44f84`), and `-u 18:13` (`CEIL` to `FRC`) does the same to `ceil`. So
the word follows the UniFlex op's *identity* through the operands the stock compiler picks for
it, not through a selector the op carries. Two more rewrites land on the same word
without going via `RND`: `-u 13:18` and `-u 13:16` both give `fract`'s shader
`floor`'s word, so it is not `RND` alone that collapses them.

**The differing bits are operand and bank bits under the hardware's class-0x00
table.** Read against the field table the hardware settled for fma
("fma on hardware", above), the two words differ in ten bits and every one has a
name there:

| bit | floor | fract | the fma field it lands in |
|---|---|---|---|
| l8-l11 | 0 | 1 | srcb's number, l6-11 |
| l18 | 0 | 1 | sela, srca's lane select |
| l30 | 1 | 0 | srcb's bank, l30-31 |
| h2 | 0 | 1 | srca's bank |
| h17 | 1 | 0 | not decoded (h7-17 was held at the compiler's value throughout the fma runs) |
| h18 | 0 | 1 | absa, srca's absolute value |
| h21 | 0 | 1 | not decoded |

Sub-op l12-14 = 2, dst pair l22-27 = 60, dst bank h0-1 = 0, addend bank l28-29 = 0,
and every modifier (h3, h4, h5, h6) are **equal** in the two words. `addend` l0-5 =
60 is equal too, so nothing about the input's own slot changes.

**The input is named once, and named the same.** Two experiments were run to test
the "x - floor(x) folded into one word" reading, which would need the input named
twice with a negate. Neither happened:

- Feeding the op from a temporary computed just before rather than an attribute
  (`vec4 w = vec4(aK * 2.0); gl_Position = vec4(floor(w) * a1);`, K = 0..3, and the
  same with `fract`) moved no bit of the rounding word. The word is
  `4f00203c 08824f80` for `floor` and `0f042f3c 08a44f84` for `fract` in all four,
  identical to the attribute form.
- `fract(a0)` against `fract(a1)`, `fract(a2)`, `fract(a3)`, and the multiply's
  operand against `a1`, `a2`, `a3`: **all eight shaders give byte-identical
  rounding words**, `floor` always `4f00203c 08824f80` and `fract` always
  `0f042f3c 08a44f84`. No second field tracks the input.

And the negate reading fails on the modifiers directly: `negadd` h3 and `negprod` h5
are **clear in both words**, so no addend is being subtracted inside the word.

So the folded reading is out, and with it the separate-mode reading: sub-op 2 is one
operation whose word the compiler fills from the operands it chose, and `fract` is
that same operation with a different operand set. **probable**, not confirmed -- the
table above is the class-0x00 field table applied to class 0x01, and the hardware
probe written for it (the spec-side workspace) has not been run.

What is still open is the pair of bits h17 and h21, which the fma runs never varied
and so have no name. They move with everything else, so they are as likely to be
part of the operand block as a mode; nothing here separates them. The probe is the
check, and it is written to be run, not run.

**Probe** (the spec-side workspace, nine instructions, not run). Both
words with the operand and bank fields rewritten so the input is read from r0
(pair 0) and the result written to o0 (dst bank 1), the sub-op left alone, two nops
between each ALU word and the next because a read straight after one returns its
lane-1 value. x = 2.75 = `0x40300000`. Expected floor `0x40000000` (2.0) and fract
`0x3f400000` (0.75). Which field rewrites are certain and which are guesses is
written into the file's own comments: the destination bank and the two operand
pair numbers follow the hardware's confirmed fields; `l12-17` is **not** rewritten
because l12-14 is the sub-op and clearing the whole field would zero it.

Manifests and shaders (compiler workspace the spec-side workspace): `hwfields.sh`
prints the field-by-field reading above; `probe.sh`/`probe2.sh` build the probe's
words; `g1.glsl`/`h1.glsl`/`h2.glsl` are the operand-tracking shaders;
`srcsweep.sh`/`srcsweep2.sh`/`ssweep.sh` sweep the op's source number and bank with
`-s`; `m1.txt` to `m6.txt` are the fieldmap runs.

The fieldmap over the two functions, `m2.txt` (word 2 of `g0`/`g1`/`g2`/`g3`: the
op fed from a temporary computed just before, the multiply's operand `a1` in one
pair and `a2` in the other, so the only thing that varies is the function), prints
every differing bit as following the label and no field:

    op: 4 variants, 2 distinct values, class 0x01
      l8   op[0]
      l9   op[0]
      l10  op[0]
      l11  op[0]
      l18  op[0]
      l30  ~op[0]
      h2   op[0]
      h17  ~op[0]
      h18  op[0]
      h21  op[0]
    fields:
    note: fewer than 4 distinct values; call the fields probable

No `warn:`. It is the same ten bits as the table, and it names no field: a
two-variant run cannot, and the tool says so. Over the opcode rewrite instead,
`m6.txt` (the `fract` shader compiled six times, the opcode rewritten to 13, 14,
15, 16, 17 and 18) prints all ten as confounders and no field either, because six
distinct values over ten bits is more bits moving than the label has. Neither run
adds a confirmed field; the reading above comes from the field table and the
rewrites, not from a fieldmap fit.

**Is the order kept?** No. USSE1's order runs fmad (0x00), scalar (0x01), dot (0x02),
min/max (0x03), derivative (0x04), move (0x05), efo (0x07), pack (0x08) -- one class per
kind of work. USSE2 keeps only the endpoints: fma and add/mul still sit at 0x00 and 0x01,
moves at 0x07 and pack at 0x08, but everything in between collapses. The dot products,
min/max and derivatives leave their own classes and join the add/mul class 0x01, where a
three-bit field picks between them, and the scalar functions move *down* into 0x06, the
fmad16 slot. So the grouping is by word width and destination rather than by operation:
one class for the multiply-add family and its two-source relatives, another for the
one-source scalar functions. The USSE1 sub-op *values* survive where the class survived
(h9-10 for the scalar functions, unchanged), which is the one thread worth holding on to.

A few example words, one pair each. The scalar functions, from vertex shaders, differing
only in the operation asked for:

    vrcp   80000003 30800001      vrsq   80000003 30800201
    vlog2  80000003 30800401      vexp2  80000003 30800601

min against max, fragment shaders, differing in l12-13 only:

    fmin   8f0451fc 08a44784      fmax   8f0461fc 08a44784

dot3 against dot4, differing in l15 (and, in the fragment case, h20 which moves with the
program's shape):

    fdp3   81112206 18818102      fdp4   8151a207 18918082

`sin` and `cos` are not one op: each expands to about thirty words across classes 0x00,
0x01, 0x03, 0x07, 0x08 and two class-0x12 words, with no class-0x06 word anywhere, so
there is no hardware sin/cos to map. `pow` likewise expands, to rsq, rcp, exp2 and log2
words plus a class-0x01 multiply.

Manifests (compiler workspace the spec-side workspace): the shaders are `opmap.glsl` (the
fragment set), `vops.glsl` (the vertex set and the derivatives), `ctrl.glsl` (add, mul,
fma, sub controls) and `ops2.glsl` to `ops14.glsl` (the fixed-shape pairs); the outputs
are `out2` to `out17`, one directory per shader set, each `NAME.txt` from
`tools/usse2/run.sh`. `pairs.sh` prints a shader's words beside the UniFlex op the `-d`
dump names for it; `pairsall.sh` does the same over every set; `bd.sh` prints which bits
differ between two words. `opcodes.txt` is the compiler's own opcode list
(`usse2c -l`), and the `-d` dump's word 1 is its decimal opcode number.

The census above ran over every lab output instead -- the spec-side workspace and
`.../*/*/o*/*.txt`, 2242 files, the 1185 class-0x01 words among them -- so its counts
include the fma corner's own shaders and the u1 corpus, not only this corner's.

### The lowp classes (C 2026-12-14)

The class table above carried 0x10-0x12, 0x18 and 0x19 as "unknown": on the SGX545
these five classes are the lowp (C10 fixed-point) math -- sop2, the sop3 family,
sopwm, dot3/dot4 and fpma. Three questions per class: which GLSL operations reach
them, whether the layout is the SGX545's (**usse1-fit**), and which fields do not
fit. The method is the census of this page: one operation per shader in a fixed
frame, the same frame in three precisions and both stages, the words decoded with
the SGX545 tables, and one fieldmap run per class. **corpus** and **usse1-fit**
here are the page's own kinds; nothing is hardware.

**The verdict is usse1-fit for all five.** Every one of the 38 distinct words of
these classes in the corpus decodes with the SGX545 tables and no unexplained bit
(0x10: 1 of 1, 0x11: 4 of 4, 0x12: 25 of 25, 0x18: 6 of 6, 0x19: 2 of 2), and the
operands match the shader: `add_l` a sopwm add of two varyings, `mad_l` an fpma of
the same three, `dp4_l` a dot4, `mix_l` a sop3l with `c1=1-s0 c2=s0`. The census
words decode the same way. So no bit of these classes is unexplained by the SGX545
layout, and the layout column of the table changes from "unknown" to usse1-fit.
Two things stay open below; neither is a bit the SGX545 tables fail to explain.

**The census** (the spec-side workspace, 42 shaders: add, mul, mad, mix, clamp,
dot and the blend `a * u + b * v`, each in lowp/mediump/highp, fragment and vertex;
`pairs.glsl`, 21 more varying one property). The `-d` dump names the operation by
its UniFlex opcode number (`opcodes.txt`): ADD 0, MUL 2, DOT4 6, LRP 19, MIN 21,
MAX 22. Fragment, lowp -- one or two words per op, where the same op in
mediump/highp takes three to six float-class words (0x00/0x01/0x03 plus a 0x08
pack):

| shader | UniFlex | words | decode (SGX545 tables) |
|---|---|---|---|
| `a + b` | ADD | 1 | sopwm, c1=one c2=one, add |
| `a * b` | MUL | 1 | sopwm, c1=s2 c2=zero |
| `a * b + c` | MUL, ADD fused | 1 | fpma, c0=s0 c1=s1 c2=s2 a0=s0a sat |
| `mix(a, b, u)` | LRP | 1 | sop3, c1=1-s2 c2=s0 |
| `clamp(a, 0.0, 1.0)` | MAX, MIN | 1 | sopwm, cop=max aop=max, against #0 |
| `dot(a, b)` | DOT4 | 1 + pack | dot4, a1=zero a2=x3 |
| `a * u + b * v` | MUL, MUL, ADD | 2 | sopwm mul, then fpma |

The corpus adds the rest of each class: sub/div/min/max/sat/neg/pow/mod are sopwm;
mod is also a sop3 (`a153254e 89904226`, `cop=sub`); normalize is an lrp1
(`40101c40 89a21006`); dot3 comes from a three-component dot and dot4 from a
four-component one. Class 0x10 (sop2) is reached by the masked fragment output
write -- `vec4(a.x, 0.0, 0.0, 1.0)` compiles to `90000038 81810006`,
`sop2 pa0, pa0, c56 [c1=one c2=zero a1=zero a2=one]` -- in lowp **and** highp alike
(the census's `m_x` and `h_x` give the byte-identical word), and by lowp dFdx. It
is not a lowp-only class on USSE2, unlike the SGX545's use of sop2 for `mov_l`.

**Vertex, and a sweep that proves nothing.** In the vertex stage lowp add, mul,
mad, dot and blend compile to programs byte-identical to their mediump versions --
the precision request changes nothing, so these five prove nothing about the
vertex stage and no field is read from them. Only clamp and mix differ: vertex
clamp reaches sopwm and vertex mix the sop3 family (`b811204a 898071a6`, sop3,
from LRP). The vertex clamp is the stranger one: the dump asks MAX and MIN, and
the one 0x12 word is a sopwm *move* (`a0002000 91817802`, c1=one c2=zero), with
no max or min field anywhere in the recorded words.

**The fields.** One fieldmap property per class, each variant pair differing in
that one thing and nothing else; a `warn:` invalidates a run, and **confirmed**
means the sole fit, no warn and four distinct values.

sopwm's operation, over the corpus's add/sub/min/max (all one-word programs, the
same low word): **confirmed**, and where ISA.md puts it -- cop at h20-21, aop at
h9-10, both 0 add, 1 sub, 2 min, 3 max:

    op: 4 variants, 4 distinct values, class 0x12
      h9   op[0]
      h10  op[1]
      h20  op[0]
      h21  op[1]
    fields:
      op[0..1] at h9-h10
      op[0..1] at h20-h21

dot's width, over dot3 and dot4 from the census and the corpus (same low word,
the high words differing in one bit): **probable** -- two distinct values cannot
be confirmed -- and h24 is the SGX545's 4-vector bit:

    w: 4 variants, 2 distinct values, class 0x18
      h24  ~w[0]
    fields:
      w[0..0] at h24-h24 (inverted)
    note: fewer than 4 distinct values; call the fields probable

The sop3 family's source kind -- a mix with a varying factor against one with a
uniform factor: **probable**. h10, the SGX545's form bit (sop3l takes h10=1), is
one of seven bits that move, the rest being the operand slots the factor's bank
and number change with it:

    src: 2 variants, 2 distinct values, class 0x11
      l1   src[0]
      l3   src[0]
      l16  ~src[0]
      l28  src[0]
      h7   src[0]
      h10  ~src[0]
      h14  src[0]
    fields:
      src[0..0] at l1-l1
      src[0..0] at l3-l3
      src[0..0] at l16-l16 (inverted)
      src[0..0] at l28-l28
      src[0..0] at h7-h7
      src[0..0] at h10-h10 (inverted)
      src[0..0] at h14-h14
    note: fewer than 4 distinct values; call the fields probable

fpma's source kind, over `a*b+c`, `a*u+c` and `u*v+c`: **probable**, and the
finding is the constant -- every bit of the high word is the same in all three
(`c8800806`: c0=s0 c1=s1 c2=s2 a0=s0a sat), so the control never varies in these
shapes and only the operand bits (low word) move:

    src: 3 variants, 3 distinct values, class 0x19
      l3   varies
      l9   src[1]
      l10  src[1]
      l15  src[0]
      l16  varies
      l28  varies
      l30  src[1]
    fields:
      src[1..1] at l9-l9
      src[1..1] at l10-l10
      src[0..0] at l15-l15
      src[1..1] at l30-l30
    confounders: l3 l16 l28
    note: fewer than 4 distinct values; call the fields probable

sopwm's source kind was run the same way and is **invalid**: `u * v`, both
uniform, compiles its sopwm into the secondary program and leaves only an `or`
move in main, so the run warns and pins nothing:

    warn: s_mul_uu.txt word is class 0x0a, the first variant 0x12

The pairs that did stay in main say the source kind moves only the operand
slots: `a*b` and `a*u` share the high word `90807982` and differ in the low;
`a * 2.0` keeps the same high word's shape with h6 set (c1 becomes s2a, the
constant loaded to sa10). The mix pairs add the form rule above -- a varying
factor gives sop3l (`a0112140 89803526`), a uniform factor sop3
(`b010214a 898071a6`, the same word for u, v and w).

**What stays open.** (1) The fragment lowp ALU words are recorded with no output
pack after them -- `f_add_l` is one word, while its highp counterpart ends in a
class-0x08 pack -- and their destinations decode as pa (bank 2), the SGX545's
meaning. How gl_FragColor receives the result is not explained by the recorded
words; the highp path shows the pack is normally there. (2) lowp
`clamp(a, 0.0, 1.0)` compiles to the single sopwm max(a, 0) above, in the census
and in the corpus's `sat_l` alike: the upper bound `min(., 1.0)` is not in the
words, and the vertex clamp loses its max and min altogether (above). Whether
the C10 output conversion saturates, or the compiler drops the bound, is not
settled by the words. (3) sop3x has never been seen; its encoding is the
SGX545's and nothing more.

Manifests and outputs (the spec-side workspace): `lowp.glsl` and `pairs.glsl` the
shaders, `out/` and `outp/` their words, `m_op.mf`/`m_w.mf`/`m_src.mf`/`m_fp.mf`/
`m_sm.mf` the fieldmap manifests and `f_op.txt`/`f_w.txt`/`f_src.txt`/`f_fp.txt`/
`f_sm.txt` their runs. The forms are in `tools/usse2/usse2dis/usse2.def`
(sop2, the four sop3 forms, sopwm with its operands, dot3/dot4, fpma) with the
eleven test words in `tests/known.txt`.

### Ops on hardware (C 2026-12-14)

The op map's words, run as the `--copy` round's pixel task on blitta40 (window 12: r0-r7
are temporaries, pa0 = r10). Each probe loads floats with `limm`, runs one word with its
banks and numbers rewritten to r, and writes o0 directly (dst bank 1, pair 0) or writes a
register pair that an `or o0, rN, #0` reads back. Every result was uniform on 4096/4096
pixels with no fault. 82 runs; probe files and the log are in
the spec-side workspace (`log.txt` holds each o0). The default value set is
r0-r5 = 4, 0.5, 2, 16, 8, 0.25.

**Class 0x06, the scalar functions, reads one scalar and writes it to the masked lanes of
a pair.** Its fields differ from the fma's:

| field | bits | meaning | status |
|---|---|---|---|
| mask | l0-1 | l0 writes lane 0, l1 lane 1; both lanes get the same value; 0 writes nothing (S2, S5, S8-S11) | **confirmed** |
| src | l7-12 | pair number (l7: S3, l8: S7; the rest by the compiler's pa pairs 4-6) | **confirmed** l7-8 |
| src bank | l30-31 | 0 r, 2 pa (S20) | **confirmed** |
| srclane | h3 | 1 reads the pair's lane 1, 0 lane 0 (S12, S13) | **confirmed** |
| dst | l21-26 | pair number (l21: S8; the compiler writes pa pairs 7 and 8) | **confirmed** l21, width **probable** |
| dst bank | h0-1 | 0 r, 1 o (S8, S1) | **confirmed** |
| op | h9-10 | 0 rcp, 1 rsq, 2 log2, 3 exp2 | **confirmed** |

l6 changed nothing (S6). The compiler's vertex word `80000003 30800001` is
`1/pa0` to both lanes of o pair 0.

| # | word | input | expected | got |
|---|---|---|---|---|
| S1 | `00000003 30800001` | r0 = 4 | rcp 0.25 | 0.25 |
| S3 | `00000083 30800001` | r2 = 2 | rcp 0.5 | 0.5 |
| S7 | `00000103 30800001` | r4 = 8 | rcp 0.125 | 0.125 |
| S12 | `00000001 30800009` | r1 = 0.5 | rcp 2.0 | 2.0 |
| S13 | `00000081 30800009` | r3 = 16 | rcp 0.0625 | 0.0625 |
| S20 | `80000001 30800001` | pa0 = 0.125 | rcp 8.0 | 8.0 |
| S14 / S15 | `00000001 30800201` / `00000081 30800209` | r0 = 4 / r3 = 16 | rsq 0.5 / 0.25 | 0.5 / 0.25 |
| S16 / S17 | `00000101 30800401` / `00000101 30800409` | r4 = 8 / r5 = 0.25 | log2 3 / -2 | 3.00000024 (0x40400001) / -1.99999964 (0xbffffffd) |
| S18 / S19 | `00000081 30800601` / `00000001 30800609` | r2 = 2 / r1 = 0.5 | exp2 4 / 1.41421356 | 4.0 / 1.41421366 (0x3fb504f4) |

rcp, rsq and exp2 of exact cases are exact; log2 is off by 1 to 3 units in the last
place, and exp2(0.5) by one. **confirmed** for all four ops.

exp2 of a negative integer is not always exact: in pixel and vertex programs (job-es3e, 2026-12-24),
floor(size × exp2(-l)) came out one less than size × 2^-l for l = 3, 5, 6 and 7, and not for
l = 1, 2 or 4, so exp2(-3), exp2(-5), exp2(-6) and exp2(-7) are a little short of the power of
two. By how much is not measured (any amount short gives the same floor), and l past 7 was not
reached. **probable** (from images, through the driver's seamless cube filter; the emulator takes
one unit short where |l| has more than one bit set). A program that needs 2^-l exactly makes it
from the exponent or raises exp2's result a little first (sgx_program.c `offset_coord`,
`level_size`).

A pixel sample's state is the 2 x 2's: the sampler takes the four texture words from the
2 x 2's first covered pixel (in memory order) for all four pixels. Seen in images (job-es3c's
e3q4c, dEQP-GLES3 `2d_array.combinations.*_mirror_repeat` and `*_repeat_mirror`, 2026-12-24):
reads whose state differed between the pixels (a 2D array's layer, per pixel) gave the
2 x 2's first pixel, alone on the lower layer, the next pixel's layer, while a 2 x 2 on the
triangle seam whose first pixel alone is covered kept that pixel's. **probable** (from the
images through the driver and the emulator's model, which then gives the tablet's
invalid-pixel counts in all eight sections). A program whose state differs between pixels
makes one read per state (sgx_program.c `lower_tex_array`).

**Class 0x01 keeps the fma's operand fields, without srca.** The sub-op sits in srca's slot
(l12-14), and the two sources are the fma's addend (l0-5, bank l28-29) and srcb (l6-11,
bank l30-31); the destination is l22-27 with bank h0-1.

| field | bits | meaning | status |
|---|---|---|---|
| addend | l0-5 | pair number; reads per lane | **confirmed** (M1, M3, H12) |
| srcb | l6-11 | pair number | **confirmed** (M3, M10) |
| lane1b | l18 | set: srcb's lane 1 reads the pair's lane 1; clear: it reads lane 0 | **confirmed** (H12 4.25 = r0 + r5, H13 0.75 = r1 + r5) |
| dst | l22-27 | pair number | **confirmed** l22-23 (M7, H9-H13) |
| negb | h5 | srcb negated: add gives addend - srcb, min gives min(addend, -srcb) | **confirmed** (M9, M11) |
| h3 | h3 | no change in lane 0 of an add or a min (M6, M12, M13): **not** the fma's negadd here | **confirmed** (no effect); meaning **open** |

| # | word | values | expected | got |
|---|---|---|---|---|
| M1 / M2 | `00045002` / `00046002`, `08a44185` | r0 = 4, r4 = 8 | min 4 / max 8 | 4 / 8 |
| M3 / M4 | `00045081` / `00046081`, `08a44185` | r4 = 8, r2 = 2 | min 2 / max 8 | 2 / 8 |
| M5 | `00005002 08a44185` (l18 clear) | M1 | min 4 | 4 |
| M9 | `00045002 08a441a5` | M1 | min(8, -4) = -4 | -4 |
| M10 / M11 | `00041002 08a44185` / `...a5` | r0 = 4, r4 = 8 | add 12 / sub 4 | 12 / 4 |
| H11 | `00401002 08a44184`, read r2 | r0 = 1, r4 = 10 | 11 | 11 |
| H13 | `00441002 08a44184`, read r3 | r1 = 0.5, r5 = 0.25 | 0.75 | 0.75 |

min and max are **confirmed** on hardware (two value sets each). The compiler's min/max
words set l18, so a vector min reads both lanes of srcb.

**The derivatives run but could not be checked.** `00003000 08a44185` (fdsx) and
`00004000 08a44185` (fdsy) of r0 = 5 both gave 0.0, and fdsx of pa0 (the texture sample,
`a0003000`) gave 0.0 too (X1-X3). A derivative of a uniform value is 0, so this shows only
that the op does not pass its input through. This task has no per-pixel input: pa0 is the
same sample on every pixel, and no coordinate register is known. **probable** stays.

**The dot products are not decoded.** The compiler's dp3 and dp4 words with their banks
cleared (`00112200 18818181`, `0011a080 18918181`), and the bare `00002000 18818181` and
`00008000 18000001`, all wrote o0 with a value that differs per pixel (32-34 of 4096 alike),
with r0-r7 all loaded and also with all eight set to 1.0, and with two nops before the end
(D1-D10). So some operand reads outside the temporaries even when every number field
visible here is 0. Class 0x03 carries many ops (h20-22 takes the values 0, 1, 2, 3 and 6
across the lab outputs) and its operand layout is **open**.
**Settled since (C 2026-12-14):** the dot reads its second operand from an internal register
that a class 0x08 move fills, so these probes read leftovers. See "The dot products on
hardware" below.

**The hazard rule: none.** A dependent read may follow an ALU write directly:

- fma to r pair 1 (`00400000 00a09180`), then `or o0, rN` straight after: r2 = 3.75,
  r3 = 56.0, r0 = 1.5 (H6-H8, set B; set A by F9/F10, which read r3 = 12.0);
- with one nop between them: r2 = 6.0, r3 = 56.0 (H1, H4);
- with an independent `limm r5` between them: r2 = 6.0 and 3.75 (H2, H5);
- add (class 0x01) to r pair 1, read straight after: r2 = 12.0 and 11.0, r3 = 0.75
  (H9, H11, H13).

The "hazard" the fma section recorded was a mis-encoded read (see its correction).
**confirmed** for class 0x00 and 0x01 (0 instructions; two value sets each).

**fma fields, finished where the window reaches:**

- **Destination l23 and l24 are pair-number bits.** l23 alone wrote r4 (6.0, G6); l22+l23
  wrote r7 (56.0, G7); l24 wrote r8 (3.75, G8). **confirmed** l22-24.
- **Source numbers bits 1 and 2.** srca pair 1, srcb pair 2, addend pair 3: 2*3 + 5 = 11
  (G1); srca 3, srcb 1, addend 2: 5*2 + 3 = 13 (G2); all three pair 3: 30 (G3); srcb pair 4
  (r8 = 7): 2*7 + 2 = 16 (G10); srca and srcb pair 4: 51 (G9); addend pair 4: 11 (G4).
  **confirmed** bits 0-2 of all three.
- **The r pairs number the whole register window.** Addend pair 5 read pa0 (= r10): 2*2 + 9
  = 13 (G5). **confirmed**
- **o is a source bank (code 1).** Addend bank 1 with o0 = 5 and then 3: 9 and 19 (G11,
  G13); srcb bank 1: 12 and 16 (G12, G14). **confirmed**
- **selb's lane 1 reads its own lane.** `00a00040 00a09180` (srcb pair 1, l21, dst pair 2),
  read r5: r1*r3 + r1 = 3*5 + 3 = 18 (G15). With F36/F40, **confirmed**.
- l19, l20 and the high bits h7-17, h19-26 are still **open**.

### Integer ops on hardware (C 2026-12-16)

These probes ran as the `--copy` round's pixel task on blitta40, as in "Ops on hardware" above
(window 12, r0-r7 temporaries). Each probe has the same shape:

- a sentinel `limm o0, #0xa0a0`;
- `limm` loads into r0-r2, plus a second sentinel 0x12345678 in r4 and r5 for the testmask
  probes;
- the word under test, writing r3 (r4 for testmask);
- `or o0, r3, #0` (or `r4`) to read the result back.

Every result was uniform on 4096/4096 pixels with no fault. 35 probes. The probe files
(text `.s`, words `.txt`), the runner and `log.txt` are in
the spec-side workspace. These ops are what the native-integer path (`SGX_NATIVE_INTS=1`)
selects. Its dEQP run failed every case that uses integer sub, negate, mul or div, or
integer/boolean `==`/`!=`, and passed add, ++/--, the ordered compares and the logical ops.

**ima32 is dst = src0 × src1 + src2, but src1 is only its low 16 bits, zero-extended.**
src0 and src2 are full 32-bit values. The low word of the result is exact for those
multipliers. **confirmed**

| # | word | r0, r1, r2 | result | reading |
|---|---|---|---|---|
| I1 | `00600082 d0800000` | 3, 5, 7 | 22 | s0 × s1 + s2 (not s0 + s1 × s2 = 38, nor s0 × s2 + s1 = 26) |
| I2 | `00600082 d0800080` (h39, S2NEG) | 3, 5, 7 | 8 | 3 × 5 − 7: S2NEG negates src2 |
| I3 | `00600082 d0800000` | 0x10000, 3, 0 | 0x30000 | src0 is 32 bits |
| I4 / I5 | `.. d0800000` / `.. d0800200` (.sgn) | −2, 3, 0 | 0xfffffffa | a negative src0 gives −6 with or without `.sgn` |
| I6 | `00600082 d0800000` | 3, 0xffffffff, 0 | 0x0002fffd | 3 × 0xffff: src1's high half is dropped and it is not sign-extended |
| I7 | `00600082 d0800000` | 3, 0x10000, 0 | 0 | 3 × 0: only src1's low 16 bits count |
| I8 | `00600082 d0800200` (.sgn) | 3, 0xfffffffe, 0 | 0x0002fffa | 3 × 0xfffe: `.sgn` doesn't sign-extend src1 |

So, with the multiplier in src1:

- `x × 1 + y` (iadd) is right.
- `x × −1` and `x × b` for a negative b, or for b of 0x10000 and up, are wrong.
- `isub` and `ineg` can use S2NEG instead: `ima32 d, a, #1, -b` and `ima32 d, 0, 1, -a`.
- A 32-bit `imul` is two ima32s: t = a × (b >> 16) + 0, t <<= 16, then d = a × b + t, since src1
  takes b's low half. **confirmed** (the compiler's, `s2_imad`; dEQP-GLES3's integer operators)
- `x × k + y` for a constant k below 0x10000 is one ima32, k in src1. **confirmed**
  (mesa/tests/sgx_intbench.c `imul`: the same pixels as the two-ima32 form)
- Neither the `hi` nor the `cin` field widens the multiply (below).

**ima32's `hi` field (h36-38) changes nothing, and `cin` (h42-43) adds 1.** Same harness
(blitta40, window 12). Each probe changed only the field, starting from I1's word
`00600082 d0800000`. 63 probes; all uniform on 4096/4096 with no fault unless the table
says otherwise. Probe files and the log are in the spec-side workspace. **confirmed**

| field | r0 × r1 + r2 | o0 for every field value |
|---|---|---|
| hi = 0..7 (`d08000h0`) | 3 × 0x10000 + 0 | 0 |
| hi = 0..7 | 0x12345678 × 0x00020003 + 0 | 0x369d0368 (× 3 only: 32 × 16) |
| hi = 0..7 | 0xffffffff × 0xffff + 0 | 0xffff0001 (low word only) |
| hi = 0..7, read r4 (preset 0x5a5a5a5a) | 0xffffffff × 0xffff + 0 | 0x5a5a5a5a: no high word in dst + 1 |
| cin = 1, 2, 3 (`d0800400`, `800`, `c00`) | the three above | 1, 0x369d0369, 0xffff0002 |
| cin = 1, 2, 3 | 1 × 1 + 0xffffffff | 1 (0 with cin = 0) |

- `cin` is a carry-in of 1 for any nonzero value. It adds 1 after the src2 add, and the
  carry out of bit 31 is lost.
- `hi` has no visible effect on dst, on dst + 1 or on the result's width.
- **i1 holds no high word on the SGX544.** `ima32 … [nosched]` (h54) with `or o0, i1, #0`
  straight after it gave a non-uniform o0 for every `hi` value: the most common value was
  0x00020003 on 81-320 pixels. That is a src1 value from earlier probes, i.e. stale. It
  wasn't 0xfffe (the high word of 0xffffffff × 0xffff).
- src1 bank: an `o1` operand read o0's sentinel (3 × 0xa0a0 = 0x1e1e0 on 3575/4096), and an
  `i0` operand gave noise. The immediate form (`#-1` assembles to 0x7f) gives 3 × 0x7f =
  0x17d: a 7-bit immediate that is not sign-extended. None of them is wider than 16 bits.
- So no setting found gives a 32 × 32 low product or the high product. A 32-bit `imul`
  needs the two-ima32 form above, or 16-bit halves.

**testmask writes nothing for an integer or bitwise ALU op.** testmask.xor.eq/.ne.dword
left r4 at its sentinel for every pair:

- equal (5, 5);
- unequal (5, 6);
- differing only in the top bit (5, 0x80000005).

So did testmask.and.eq, .or.eq, .iadd32.eq (5 and −5, and 5 and 7) and .xor.eq.byte
(words `005c8001 78c081a0`, `005c0001 78c081a0`, `005c4001 78c081a0`,
`00570001 78c081a0`, `005c8001 78c08180`). **confirmed** (the register and pair
numbering are the same as for the fsub runs, which did write).

testmask.fsub.eq.dword (`00538001 78c081a0`) wrote 1.0 (0x3f800000) for 1.0 = 1.0, and
0.0 for 1.0 against 2.0. It also wrote 1.0 for the integer pairs 5, 5 and 5, 6: as floats
those are denormals, which compare equal (flushed to zero). **confirmed**

So integer equality cannot be a testmask on USSE2, and fsub of raw integer words is wrong
for small values. An equality mask from the bitwise classes and shifts:
x = a ^ b; ne = (x | −x) asr 31, where −x comes from the S2NEG ima32 above. **guess**
(not run)

**The bitwise test ALU in a loop exit against a run-time bound is wrong on hardware
(observed, cause unknown).** The vertex-loop probe (`sgx_loop544`, SGX_NATIVE_INTS=1,
2026-12-17) compiled `ige i, bound` as the direct `test.and.ge` on the `lt_parts` sign
result. Against a run-time bound it exited at once (zero trips); the `test.and.lt` form
was the same. With `SGX_VLOOP_MASKTEST` (the 0 / ~0 mask with `test.and.ne`) the dynamic
loops instead ignored their bound, running 101 trips whether the bound was 3 or 101.
The same direct `test.and.ge/lt/eq/ne` form in ordinary `if` conditions (`l`-`o` probe
variants) passed. The constant-loop probe `k_const101_tiny_grid` also failed (got 3,
want 255); `e`, `f` and `g` passed. `SGX_VLOOP_NOHOIST`, `SGX_VLOOP_NOLICM` and
`SGX_VLOOP_NOIMM` changed none of these results. `tools/usc/usse_sim.py` predicts both
forms should pass, so the simulator is wrong here (TODO in that file). The old mask +
`test.fsub.ne` form works and is what the compiler keeps. **observed, cause unknown**

**Shifts by a register count and the inverted bitwise forms work.** **confirmed**

| # | word | r0, r1 | result |
|---|---|---|---|
| H1 / H2 | `00600001 60800000` shl | 0x80000001, 1 / 31 | 0x00000002 / 0x80000000 |
| H3 / H4 | shr | 0x80000001, 1 / 31 | 0x40000000 / 0x00000001 |
| H5 / H6 | `00600001 68800008` asr | 0x80000001, 1 / 31 | 0xc0000000 / 0xffffffff |
| H7 | asr | 0x40000001, 31 | 0 |
| N1 | `00600001 50800800` and.inv | 0xff00ff00, 0x0ff00ff0 | 0xf000f000 = a & ~b |
| N2 | `00600001 50800808` or.inv | same | 0xff0fff0f = a \| ~b |
| N3 | `00600001 58800800` xor.inv | same | 0x0f0f0f0f = ~(a ^ b) |

### The dot products on hardware (C 2026-12-14)

The dot words run as the `--copy` round's pixel task on blitta40 (window 12: r0-r7 are
temporaries, pa0 = r10), as in "Ops on hardware" above. Each probe loads floats with
`limm`, fills an internal register with a class 0x08 move, runs one dot word and writes o0
(or a register pair read back with `or o0, rN`). Probe files and the log are in
the spec-side workspace (`log.txt`; the compiler runs are its `o1`-`o9`). Every
result below was uniform on 4096/4096 pixels with no fault, unless noted. 75 runs (76 counted: run 47 ran nothing, E14 had 11 instructions and is void); battery 3.76 V throughout, no fault.

**A dot reads one operand from the registers and the other from an internal register.**
The compiler's dot is two words: a class 0x08 move that copies one vec4 into an
internal register, then the dot. (The vertex `dot(a.xy, b.xy)` uses a class 0x07 word in
place of the move; that word is not decoded here.) The dot word names only the first operand (A) by
register number; the second (B) is an internal register, which the move fills. Nothing
else is set up: a dot after the move alone gives the right sum.

- The move is a class 0x08 word whose destination is bank 0 (h0-1) with number 124 + k in
  l21-27, so l23-27 are all set: 124 writes i0, 125 i1. (124 is the number the `limm`
  section saw as i0's alias.) The corpus also writes 126.
- Its four lanes come from two register pairs: x and y from the pair numbered in **l8-13**,
  z and w from the pair numbered in **l1-6**. The pack's four lane selects (l0 + l7,
  l16-17, l14-15, l19-20, see the 0x08 section) pick from those four lanes.
- The compiler's vertex word `af998206 40c00dbc` (`dot(a0, a1)`) is "i0 = pa4..pa7": l8-13
  = 2 (pa4, pa5) and l1-6 = 3 (pa6, pa7). In a shader with four dots (`o2/b4`), a second move
  `afb9860e 40c00dbc` writes i1 (l21 = 1) from pairs 6 and 7, the attribute at pa12.
- Each pair has its own bank, as the fma's sources do: **l30-31** for the x,y pair and
  **l28-29** for the z,w pair, 0 r and 2 pa. With r0-r3 = 1, 2, 4, 8 and pa0, pa1 = 100,
  1000, a move with only l31 set read (pa0, pa1, r0, r1) and the dot gave 2120; only l29
  set read (r0, r1, pa0, pa1), 8405 (M1, M2). With pa0, pa1 = 3, 5: 33 and 57 (M3, M4).
  **confirmed**

The dot word, low then high:

| field | bits | meaning | status |
|---|---|---|---|
| A | l0-5 | pair number; lanes x, y read that pair, z, w the next one | **confirmed** bits 0-1 (pairs 0, 1, 2: E7, F3); bits 2-3 by the compiler (the only fit) |
| A bank | l30-31 | 0 r; the compiler's words have 2 (pa) | **confirmed** r; pa **corpus** |
| sel0-sel3 | l6-8, l9-11, l12-14, l15-17 | which lane of A each product takes: 0 x, 1 y, 2 z, 3 w, 4 zero | **confirmed** (E10-E12, F4; 4 at lane 0, E28, and lane 2, E23) |
| B order | l18-21 | the order B's lanes are read in, from a table (below) | **confirmed** for the values listed |
| B | l28 | 0 reads i0, 1 reads i1 | **confirmed** (E8/E9, E26/E27) |
| dst | l22-27 | pair number, as in the fma | **confirmed** l22-23 (pair 3: E16, E17) |
| dst bank | h0-1 | 0 r, 1 o, 2 pa | **confirmed** r and o |
| mask | h7, h8 | h7 writes lane 0 of the pair, h8 lane 1; both get the same sum | **confirmed** (E16, E17, E19; E15, E20, E21 leave the other lane alone) |
| absa | h5 | A's absolute value | **confirmed** (E25, E30) |
| neg | h6 | the sum negated | **confirmed** (E24, E29) |
| absb | h14 | B's absolute value | **confirmed** (F1, F2) |
| width | h20-22 | 1 sums four products, 0 three | **confirmed** (E13, E22); the class's other ops set h21 or h22 |
| — | h11 | the compiler sets it on some dots; no change in the sum (M5) | **open** |

h15 and h23 are set in every dot word and were left as they were; l29 never appears in a
dot. The two-lane dot is the three-lane one with sel2 = 4: the compiler's `dot(a.xy,
b.xy)` reads lane 2 as zero.

**B's order, l18-21.** With A = B = (1, 8, 64, 512), the sum read in base 8 names the
lane of B that each product took (and a second run with A reversed settles the order):

| l18-21 | B lanes read | l18-21 | B lanes read |
|---|---|---|---|
| 0 | x x x x | 8 | x y x y |
| 1 | y y y y | 9 | x y w z |
| 2 | z z z z | 10 | z x y w |
| 3 | w w w w | 11 | z w z w |
| 4 | x y z w | 12 | y z x z |
| 5 | y z w w | 13 | x x y y |
| 6 | x y z z | 14 | x z w w |
| 7 | x x y z | 15 | x y z x |

Product k takes B's lane in column k. Each value was run twice, with A in order and
reversed (T1-T14, K5-K8), and each pair of sums allows one order only; 9 and 10 were
also run with a second value set (K1-K4: 69 / -30.75 and 78 / 94.5). **confirmed**

The compiler picks 4 for almost every dot. It uses 9 and 10 when the moved operand's
swizzle is one of those two orders, so the move stays an identity, and 15 for the
three-lane dots it builds from two-lane data.

**What the probes read before (D1-D10, in `ophw/`).** Those probes ran the dot with no move, so B was
whatever i0 held: the previous task's leftovers, different on almost every pixel. i0
keeps its value across runs: a dot with no move (E4) read the i0 the run before had
written (12, 18, 0, 2) on 4032 of 4096 pixels. That is why D6 and D10 gave the same value
with different words: both are three-lane dots with B order 0 (x x x) and A lanes that
all read 1.0, so both gave 3 times i0.x. D8, whose A lanes read 1, 1 and 4, gave exactly
twice that (0xecc08759 against 0xec408759). No source reads iterated data or pa by
default, the bank codes are the fma's and A counts in pairs as the fma does. What the
dot was missing is the 0x08 word before it, which fills B.

**The probe for a dot** (W1, W2): `limm o0` as the sentinel, r0-r3 = 3, 0.5, -2, 10, then

```
0f998002 40c00dbc    i0 = (r0, r1, r2, r3): move, x,y from pair 0, z,w from pair 1, banks r
0011a200 18918081    o0 = dot4(r0..r3, i0): A pair 0, sel x y z w, B order 4, mask lane 0
```

gave 113.25 = 9 + 0.25 + 4 + 100, and with r0-r3 = 1, 2, 4, 8 it gave 85 (W2). E16 and E17
read the sum back from both lanes of r pair 3, and E22, with h20 clear, gave 13.25, the three-lane
sum. The log names the runs in lower case.

| # | move | dot | values | expected | got |
|---|---|---|---|---|---|
| E5 | `0f998202` (x,y pair 2, z,w pair 1) | `0011a200 18918081` | r0-3 = 1, 8, 64, 512, r4 = 3, r5 = 5 | 3 + 40 + 4096 + 262144 | 266283 |
| E6 | `0f998200` (pair 2, pair 0) | same | r0-5 = 2, 3, 0.5, 4, 10, -1 | 20 - 3 + 1 + 12 | 30 |
| E7 | `0f998202` | `0011a201` (A pair 1) | E6 | 5 - 4 + 5 - 4 | 2 |
| F3 | `0f998206` (pair 2, pair 3) | `0011a202` (A pair 2) | r4-7 = 2, 3, 5, 7 | 4 + 9 + 25 + 49 | 87 |
| E8 / E9 | i0 = pairs 0,0; i1 (l21) = pairs 1,1 | l28 = 1 / 0 | r0-3 = 1, 2, 4, 8 | 100 / 25 | 100 / 25 |
| E26 / E27 | i0 = pairs 1,1; i1 = identity | l28 = 1 / 0 | r0-3 = 3, 0.5, -2, 10 | 113.25 / 103 | 113.25 / 103 |
| E10 / E11 / E12 | `0f998200` | sel wzyx / yzwx / zyxw | r0-5 = 1, 2, 4, 8, 16, 256 | 1156 / 1066 / 593 | 1156 / 1066 / 593 |
| F4 | identity | sel wzyx | 3, 0.5, -2, 10 | 30 - 1 - 1 + 30 | 58 |
| E28 | identity | sel0 = 4 | 1, 2, 4, 8 | 4 + 16 + 64 | 84 |
| E23 | identity | three lanes, sel2 = 4 | 3, 0.5, -2, 10 | 9 + 0.25 | 9.25 |
| E13 / E22 | | h20 clear | E10's / E23's | 532 / 13.25 | 532 / 13.25 |
| E24 / E29 | | h6 | B = (-2, 10, -2, 10) / 1, -2, 4, 8 | -103 / -85 | -103 / -85 |
| E25 / E30 | | h5 | B = (-2, 10, -2, 10) / 1, -2, 4, 8 | 95 (A abs; B abs 107) / 77 | 95 / 77 |
| F1 / F2 | | h14 | as E25 / B = (1, -2, 1, -2) | 107 / 17 | 107 / 17 |
| E31 | | h5 + h6 | 1, -2, 4, 8 | -77 | -77 |

**What is open.** The move's mask (h2-5) and a move with a lane swizzle were not run on
hardware; h11, h15 and h23; the third select bit of sel1 and sel3 (l11, l17), by pattern
only; whether a dot can read i2 or i3 (l29 is never set in a dot, though the corpus
moves into 126); the class 0x07 word the vertex `dot(a.xy, b.xy)` uses in place of the
move; and the other class 0x03 ops (h20-22 = 2, 3 and 6 in the corpus), which also read
l28-29.

**In a vertex program a movi straight after another word is not reliable (H 2026-12-18).**
The probes above ran as pixel tasks. In vertex programs on the tablet (our driver,
`powervr_sgx-cmb8.ko`), a dot whose movi came straight after an ALU word gave a different
sum on some vertices from one draw to the next. The check draws 144 triangles twice with
the same program, red and then green, and counts the red pixels left
(`runs-2026-12-18/inv`, `invt`). With a `dot` in the vertex program, 20-150 red
pixels were left in every draw. With the same arithmetic as fmul/fma words, none were left,
and none with no arithmetic at all. The dEQP cases that draw the same pattern with two
programs (`shaders.invariance.*.subexpression_precision_*`) failed for the same reason, though
the two programs computed the position with the same words.

| word before the movi | red pixels per draw |
|---|---|
| an fma writing a pair the movi reads | 30-106 |
| the same, with a nop put in front of every movi | 0 |
| a nop only where the word before writes a source pair of the movi | 0 for that program; 33-120 for dEQP's, whose movi follow an fsub, an frcp, an fmul, an fma or a dot |
| the same, and also where the word before reads the internal register the movi fills | 16-139 |
| a nop between the movi and its dot (with or without one before the movi) | 11-140 |
| the movi as the program's first word, reading pa | 0 |

So a vertex movi needed a word that is not ALU work in front of it, it seemed. **Cause
(H 2026-12-20, `runs-2026-12-19/iregfix2`):** the movi's place. With every movi of the
program put at one word of its eight-word line (64 bytes, the driver's phas.i counted), dEQP's
seven `shaders.invariance.*.subexpression_precision_*` cases gave:

| the movi's word of its line | word before | cases right |
|---|---|---|
| 0 to 6 | as compiled: fdp4, fma, fmul, frcp, fsub, no nosched | 7 of 7 |
| 7 | the same | 0 of 7 |
| 7 | a plain nop | 0 of 7 |
| 7 | a nop with nosched | 7 of 7 |
| 7 | the bit on the word before, or after a word with no such bit a nop with it | 7 of 7 |

It is the loss sgx2-vector.md "The word before an internal write at a line end" describes, and a
pixel program's movi has it too. The nops of the table above moved the movis along the line, so
what they showed about the word in front was an accident of place. The plain nop left a movi that
landed on word 7 wrong. The compiler now holds the word before any internal write that ends a line
(`s2_movi_gaps`, `SGX_COMPILER_DEBUG=nomovigap` turns it off) and keeps the nop before a vertex
movi, now with nosched. By the table the nop is not needed at the other places; it is kept because
only these programs were run without it. Whether a movi's reader must come straight after it, as the
row with a nop between suggested, is **open** again for the same reason.

### 0x07: vector moves (oracle, 2026-12-13, re-measured 2026-12-13)

The compiler's vector moves are class 0x07: a write to `gl_Position`, and a write to a
varying. A source swizzle that names four different components compiles to class 0x08
words (a lane rename) instead, and only the identity swizzle is a plain 0x07 move, so a
0x07 word's source is a register already placed. A fragment's color write is class 0x08
too, not this class. Variants:
vertex shaders that broadcast one attribute component to all four lanes of `gl_Position`
(x, y, z and w), that feed a varying write from the first, second, third or fourth
attribute the program uses, that write one, two or four lanes of `gl_Position`, and that
take the source from a uniform (`k`, `ka[0]`, `ka[5]`). A temporary destination did not
appear: a copy through one folds into the move. Every field below comes from
`tools/usse2/fieldmap.sh` over a manifest that varies one thing. All **corpus**.

**The register numbers are not ours to vary.** `gl_Position = p`, `= q`, `= r` and `= t`
compile to one word, and a varying write compiles to the same words whether it writes
`o0`, `o1`, `o2` or `o3`: the compiler numbers a register by the order it first appears
in an instruction, so the GLSL name never reaches the word. **confirmed** (four
attributes, four varyings). What the word carries instead is the *slot* the compiler gave
the register:

- **The source component select: l6 and h3**, two bits, x = 0, y = 1, z = 2, w = 3.
  **confirmed** (four broadcasts of one attribute to all four lanes, and the same two
  bits at two word positions of a shader that writes two varyings).
- **The source register slot: l7-l8 is unproven.** The source-slot variants change the program's length (fieldmap warns on every one), and in the destination run l7-l8 move with the destination (inverted), so source and destination weren't separated. Rerun with a shape-stable source set before relying on it.
  **Re-run 2026-12-14, and it is not a slot.** `gl_Position = a<k>.xyzw` over eight
  attributes (`vmov/m9/src0..src7`, manifest `mf_src`, label k = 0..7) gives eight programs
  of one word each and **no `warn:`**, and fieldmap prints no field and no confounder:
  `src: 8 variants, 8 distinct values, class 0x07` with every bit const. The attribute's
  register number never reaches a class 0x07 move, so there is no source-slot field for it
  to sit in. **confirmed** that the number is absent; l7-l8 stay unexplained, and the
  earlier "inverted destination" reading was the destination's own bits, not a source's.
- **The destination output slot: l19-21**, three bits. A write to `gl_Position` carries
  0; the varying writes that follow count 1, 2, 3 and 4 in the order they appear.
  **confirmed** (four slots in one shader, and the `gl_Position` word at 0).
- **The source bank: l30, with l6 and l8.** A uniform source (`k`, `ka[0]` and `ka[5]`,
  all one word) sets l30, l6 and l8 where an attribute source leaves them clear.
  **probable** (two values only), and l6 and l8 are the select's and the slot's bits on
  the attribute side, so either the uniform path lays its fields out differently or they
  mean something else in it. **open**.
  **Re-run 2026-12-14 with five values, and the three bits are confounders.** Attribute
  (`at`), uniform (`un`, `u2`, `u3` at two uniform indices) and a folded temporary (`tm`)
  give four distinct words; `mf_bank` over all five prints `bk: 5 variants, 5 distinct
  values, class 0x07` and then `fields:` empty with `confounders: l6 l8 l30`. The two-
  value run that made them probable was comparing an attribute against one uniform. The
  uniform path does differ, but not by a bank field these three bits name. **open**.

**The write mask does not appear in a 0x07 move (2026-12-14).** Seven `gl_Position.<m> =
p.<m>` shaders (single lanes x, y, z, w and the prefixes xy, xz, xyzw) give seven distinct
words in the class, and `mf_v07` over the six that stay one word each prints `m: 6
variants, 6 distinct values, class 0x07`, no field and `confounders: l6 l18 l24 l25 h3 h5
h12`. `xyz` had to be dropped: it compiles to two words, so the run warns and its line is
not evidence. So a 0x07 word carries no lane-enable field, which is the same negative
result `vmov3`'s `mf_mask` found, and unlike class 0x08's pack (below), which does.

Manifests (compiler workspace, the spec-side workspace): `mf_lane` (the broadcast family),
`mf_slot` (the source slot), `mf_dst` (the destination slot), `mf_bank2` (the source
bank), `mf_ord` and `mf_ord2` (the order two varying writes appear in, which confirms
the select at two word positions), `mf_mask` (which lanes are written; nothing follows
it). Shader sources are the `vsx_`, `vsl_`, `vsu_`, `vdst_` and `vrn_` shaders of
`gen.py`.

**Bits no varied value explains.** In the high word h8, h10 and h23 are 1 in every word
and h6, h7, h21 and h22 are 0 in every word. h0, h1, h5, h12 and h13 change between
words, h13 never appears without h12, and h5 comes set on the word that follows another;
none of them moved on its own when we varied one thing. In the low word l18, l24-25 and
l30-31 change with the shape of the write and were not varied alone. **unconfirmed**.

**Withdrawn from the first reading (2026-12-13), for anyone holding it:**

- There are no two layouts told apart by "form bits" h6-7 and h12-15 carrying the values
  6 and 4: h6 and h7 are 0 in every class-0x07 word these shaders produce, and h12-15
  move only as h12 and h13 together.
- The source swizzle is not per-component selects at l27-29, l19-21, l8-10 and l0-2 of
  the low word. l19-21 is the destination slot, and the rest of those groups are the
  write's shape.
- "Signs at h6-7 and h12-15": withdrawn, as above.
- The destination is not l21-27 with a bank at h0-1, and h2 is not the destination's
  extension bit.
- The fragment color write is not this class.
- The repeated copy form (`38800d00`): no variant here produced one; **unconfirmed**.

**A computed value is staged through r4-r9 and the index holds a component select
(oracle, 2026-12-15).** A vmov reads its value's `x,y` lanes from `r4,r5` and `z,w` from
`r6,r7`; `l6` (and h3) selects the component, x = 0 … w = 3: a broadcast `vec4(p.x)` is
`l6,h3 = 0` and `p.y` is `h3 = 1`, one thing varied (manifest `sel07-lane`).
`gl_Position = vec4(1.0)` is `43000040 38820509` and `43040000 38800521`: `r8`/`r9` hold
the 1.0 the program's first word writes (when the compiler cannot use a literal) and
l21-27 = 16 is that slot's r8, with `l7` set and `h8 = 0`. A copy from a uniform alternates
between `8ff00000 38800d00` and `af998002 40c00dbc` as a shader gets longer (both r4 as the
x,y pair); the same uniform's copy can also read sa (see `h16` in 0x07's copy notes below).
The 0x07 select below reads its components the same way, in `l2-3` and `l26-27`.

### 0x07: the `?:` select (oracle, 2026-12-15)

In the vertex stage a `?:`, and an `if`/`else` whose arms don't fold, compile to a
**testmask** (0x0f), two **copies** of the arm values and two **class 0x07 selects**;
two 0x07 vmovs then store the result. `p.x < q.x ? r : t` is seven instructions, in
this order: the testmask (the compare, 1.0/0.0 per lane, h10 active); a copy of the
second value; a copy of the first; two selects; and the two stores, to o0,o1 and to
o2,o3.

The shaders are `gen.py`'s `s07cond_*` and `s07alse_*` (33 of them), compiled into
the spec-side workspace; the manifests are `sel07-*` in `tools/usse2/manifests/`. Everything here is
read off the compiler's words, from fieldmaps whose runs printed no `warn:`.

- **The condition is a testmask, never a test or a predicate.** Its operator lives in the
  testmask's h7-h11, per the compare table above. The six operators (`sel07-cond`)
  separate only in pairs that differ in one condition field: when the first of a pair is
  the wider value (`lt` 0x0 and `le` 0x1 against `ge` 0x8 and `gt` 0x9, `ne` 0x0 against
  `eq` 0x1) the fieldmap pins h10-h11 (`C[1..1] at h10-h10`, `C[3..3] at h11-h11`,
  h7-h9 confounders); otherwise they are confounders. The selects carry no predicate
  (h14-17 = 0) and never name p0-p3.
  The lane the compare reads is not one of h7-h11: it moves with the compare's separate
  data word (`sel07-lane`: `h3 C[0]` over the x- and y-lane conditions, **probable**).
- **The copies, and which value a copy holds.** In `sel07-text` (4 variants, one arm a
  uniform at a time) a uniform as the true value gives the copy `b3f7c105 38804d20` and a
  select `83000140 38800d22`; a uniform as the false value gives `e3f7c144 38804d20`.
  Between the two the copy's `l2-3` and l6 move, and `l7` moves with the value's bank
  (inverted): **probable**, and the select's `l0`, `l3-l7`, h6 and h14 are confounders
  there, not one field. `h3` is a copy's lane pick for a
  value (`vec4(p.x)` 0, `vec4(p.y)` 1; `sel07-lane`, the vmov section above,
  **probable**).
- **The selects.** Both name the same A register; their B is a `pa` register in the
  first and `r5` in the second. Which value each writes is **open**: under one sense of
  the zero test the second undoes the first. The first hardware probe below settles it.
- **The fold shows the predicate field.** When the compare's own data is one of the arms
  (`p.x < r.x ? r : t`), the selects go; a **test** (0x09) writes **p0** and two 0x07
  vmovs carry **h14-17 = 1** (p0). The check's copy `a3f7c184 38804d20` is an
  unpredicated copy's `a3f7c184 38808d24` plus h14-17 and one bit (**probable**, word
  diff; the `sel07-testp` byte pair reads the test word, not this copy).
- **Related words this shape excludes:** a class 0x05 word, a class 0x08 pack, a lapc —
  none appears in a vertex `?:` here, and the fragment form below has no class 0x07
  word either.
- **Whole-value, not per-component.** `vec4(p.x < q.x ? r.x : t.x, …)` compiles to a
  testmask, a copy, then the store: no component select instruction exists here.
- **Fragment stage: a predicated store.** `gl_FragColor = a.x < b.x ? c : u` is a test
  (0x09), the pack, and one class 0x0a word (`e0000500 5581000a`). The color output
  has no register a select could write.

**Hardware probes (small `o0` programs) for the open parts**

1. The two copies and the two selects by hand, with sentinels in `r4`, `pa0` and the second B
   register: which value each select writes.
2. The same with the compare's register 1.0 on lane 0 only and 0.0 elsewhere: per-lane or
   whole value.
3. Each bit of l6, l7 and l14-l18 one at a time with four lane sentinels: the copies'
   banks.

**`:?` conditions in the control-flow section (oracle).** The class 0x07 words after
the testmasks there are these selects; no test (0x09) is emitted for a `?:`, and a
predicate appears only in the fold above. The fragment form is a predicated store (a
test, the pack, a class 0x0a word).

### 0x08: conversions and the color pack (C 2026-12-14)

**On hardware (C 2026-12-14).** The compiler's pack word for `gl_FragColor = a.xyzw`
(`a01d8002 40800c3e`), with the destination bank h0-1 set to 1 (o) and the source banks l29
and l31 cleared (r): `001d8002 40800c3d`. With r0-r3 = 1.0, 0.5, 0.25, 0.0, o0 = 0x004080ff on
4096/4096 pixels, which is lane 0 in the low byte: 0xff, 0x80, 0x40, 0x00. So the pack converts float
to 8-bit unorm, rounding 0.5 to 0x80 and 0.25 to 0x40, and h0-1 is its destination bank as in the
float classes. **confirmed** for the conversion and the lane order. Left as emitted (pa), the same word
read pa0 = 1.0 and pa1 = 0.5 into bytes 0 and 1. Bytes 2 and 3 read 0xff, because pa2 and pa3 lie
outside the probe's register window. That fits l29/l31 being source bank bits (**probable**). The
compiler's word has h0-1 = 2. In a real fragment program the pack's destination is not o0, and
where the color goes on its way to the PBE is open.

**The pack's sources (C 2026-12-14, probable).** The class 0x08 move that feeds the dot
products reads its x,y lanes from the pair numbered in l8-13 (bank l30-31) and its z,w
lanes from the pair in l1-6 (bank l28-29), both on hardware ("The dot products on
hardware"). The pack above fits the same reading: l1-6 = 1 read r2 and r3 into bytes 2
and 3, l8-13 = 0 read r0 and r1, and the two source bank bits are l29 and l31. If so, the
broadcast packs clear l1 because they need no z,w pair, not as a flag. One hardware run
only, so **probable**.

Class 0x08 is where a fragment shader ends: `gl_FragColor = <anything>` is one word of
this class, and the page's earlier note that a color write is "class 0x08 too" holds. A
vertex shader never produces one of these words in the shaders tried here. The pack is the
last word of a fragment program; when the value takes an operation first, the operation's
words come before it and the pack word keeps its shape (`201dbc00 40810c3e` for
`gl_FragColor = v * vec4(2.0)` after two words). All **corpus**, the spec-side workspace.

**The lane swizzle, four 2-bit selects.** Each output lane names its own input component,
x = 0, y = 1, z = 2, w = 3, and the four codes sit in the low word at four places. Varying
one lane's component with the other three fixed gives four variants and a clean field each
time (`mf_l0`, `mf_l1`, `mf_l2`, `mf_l3`, shaders `swl<k>_<c>`); all four runs print no
`warn:` and no confounder:

| output lane | bits | fieldmap line | status |
|---|---|---|---|
| lane 0 (r) | l0 is the low bit, l7 the high bit | `l0[0..0] at l0-l0`, `l0[1..1] at l7-l7` | **confirmed** |
| lane 1 (g) | l16-l17 | `l1[0..1] at l16-l17` | **confirmed** |
| lane 2 (b) | l14-l15 | `l2[0..1] at l14-l15` | **confirmed** |
| lane 3 (a) | l19-l20 | `l3[0..1] at l19-l20` | **confirmed** |

Lane 0's two bits are **not adjacent**: l0 and l7, seven apart. The other three are
adjacent pairs. Each run is four variants with four distinct values, so by the rule these
fields are confirmed, and each is the only fit its run printed.

Reading a whole swizzle at once agrees for the eight shaders whose swizzle repeats no
lane. `mf_sw8` (shaders `sw_wxyz`, `sw_wzyx`, `sw_xxyz`, `sw_xyzw`, `sw_xyzx`, `sw_yxzw`,
`sw_zxyw`, `sw_zywx`, label = the four codes packed lane 3 first) prints `sw: 8 variants,
8 distinct values, class 0x08` and `fields:` with five lines and `confounders:` empty:

```
  sw[0..0] at l0-l0
  sw[1..1] at l7-l7
  sw[4..5] at l14-l15
  sw[2..3] at l16-l17
  sw[6..7] at l19-l20
```

**The all-same-lane swizzles take another path.** The four shaders whose swizzle names one
component for all four lanes (`xxxx`, `yyyy`, `zzzz`, `wwww`) do not follow that reading:
they set **h16** and clear **l1**, where every swizzle that repeats no lane sets l1 and
clears h16. The split is exact over all twelve (`h16 = 1` for exactly the four broadcasts),
so the compiler recognizes a broadcast and encodes it differently rather than filling the
same four selects with one value. Whether h16 is a broadcast flag or the pack's conversion
indicator is **open**; what is **confirmed** is that l1 and h16 move together and only on
that set.

**The write mask, h2-h5.** `gl_FragColor.<m> = v.<m>` for seven masks (x, y, z, w, xy,
xyz, xyzw) puts a one-hot-per-lane field at **h2-h5**: bit 2+k set when lane k is written.
`mf_wm4` (label = the four enables packed, 1, 2, 4, 8, 3, 7, 15) prints `wm: 7 variants,
7 distinct values, class 0x08`, `wm[0..3] at h2-h5` and confounders `l1 l8 l15 l20 h16`.
Every one of the seven words was checked by hand against its mask and all seven match.
**confirmed**: four or more distinct values, the only field its run found in that range,
no warn. A single-lane mask alone (`mf_wm3`, label = the lane index + 1) fits only
`wm[2..2] at l19-l19` and `h5-h5`, because a 4-value label cannot drive a 4-bit field;
the enable-packed label is the one that shows h2-h5.

The mask field is the pack's, and a 0x07 move has none (above). So the write mask is one
of the two things that tell these classes apart in the compiler's output.

**Precision: two outcomes, so probable.** `precision highp float` gives
`a01d8002 40800c3e`; `precision mediump float` and `precision lowp float` both give
`a01d8000 40810a3e`, and a `mediump` varying under a `highp` statement gives the mediump
word too. So three labels have two outcomes and the runs that map them are confounded:
`mf_pq` prints `q: 4 variants, 4 distinct values` with `confounders: l1 h9 h10 h16` and
no field. Mapping the label to the observed outcome instead (`mf_p2`) does print fields,
`p[0..0] at h9-h9`, `p[0..0] at h10-h10 (inverted)` and `p[0..0] at h16-h16`, with the
swizzle's own bits as confounders — but that only says the two outcomes differ at h9, h10
and h16, which two values can always do. **probable** at best; the pack's precision field
is not settled, and mediump and lowp are not told apart at all.

**The source register number never reaches the word.** Eight fragment shaders that read
`v<k>` with everything else fixed all compile to `a01d8002 40800c3e` (`m2/src0..src7`).
The same holds for the attribute-fed vertex move (above). So a pack word and a 0x07 move
carry a *slot*, not a register number, as the 0x07 section says, and no field here follows
one. **confirmed** for the absence.

**What is not decoded.** The float-to-8-bit-unorm conversion the SGX545's `pck` does is
not visible as a separate field: the same pack word comes out whether the source is a bare
varying, a product or a sum, so the conversion is not an operand of this word. The high
word's h23, h27-31 and h30 are constant over every pack word here (h31-24 `01000000`,
h23-16 `10000000` or `10000001`, h15-8 `00001100` or `00001010`); h7-0 carries the write
mask and h16 the broadcast flag. **unconfirmed** for anything else in the class.

Manifests (the spec-side workspace): `mf_sw8` (the eight non-broadcast swizzles), `mf_l0` to
`mf_l3` (one lane at a time), `mf_wm4` (the write mask, enable-packed), `mf_wm3` (the
write mask, lane index), `mf_pq` and `mf_p2` (precision), `mf_bank` (source kind, five
values). Shaders are `m/sw_*.glsl`, `m/swl*.glsl`, `m4/wm_*.glsl`, `m/pq_*.glsl` and
`ma/*.glsl`; `build.sh` compiles one shader into `o/NAME/`, `c.sh` and `aw.sh` annotate a
program with the UniFlex instruction behind each word (`-d`), and `ufops.txt` is
`usse2c -l`.

**The move into i reads sa as bank 3 (superopt4 probe r5, the A31, 2026-12-28).** A
`movi i0, b3_20.xyzx, b3_22` (source bank l30-31 = 3, pair 10, then pair 11) dotted with (1, 2, 4) by
fdp3 gave 10.0. sa20 and sa22 read by `or` were 4.0 and 1.0, so the dot is 4 + 2 *sa21 + 4 with sa21
= 1.0. The same move from pair 11 alone (`b3_22.xyxx`) gave 9.0 = 1 + 2* sa23 + 4 with sa23 = 2.0.
The r form gave 421 for (1, 10, 100). So bank 3 is sa for this move. **probable** (sa21 and sa23 were
not read directly). Our compiler uses it under SGX_COMPILER_SO=salit for a dot's constant vector.
A `limm saN` in the pixel task did not change what later words read from sa (sa20 kept the draw's
4.0), as in the event task.

### 0x1c: texture reads (C 2026-12-14)

**Status: spec side, 2026-12-14. Nothing here has run on the GPU.** The class table
above carried 0x1c as "unknown (not needed by the microkernel)". This section reads it
from the stock compiler on the PC: when the compiler emits a 0x1c word and when the PDS
samples instead, which bits carry which field, and whether the SGX545's layout fits.
The method is the page's own: families that change one property at a time, compiled
into the spec-side workspace (shaders `src`, `sam`, `dim`, `lod`, `lmod`, `lframe`, `lframe2`,
`prec`, `dst`, `loop`, `vlod`, `csz`, `cframe`; outputs `osrc`, `osam`, `odim`, `olod`,
`olmod`, `oframe`, `oframe2`, `oprec`, `odst`, `oloop`, `ovlod`, `ocsz`, `ocframe`),
`fieldmap.sh` over same-length frames, and the `-d` dump's UniFlex opcodes as labels:
the sample op is 0x37 for the plain and dependent 2D read, 0x38 for bias, 0x39 for
the explicit-lod read — which the vertex stage uses even for a plain texture2D — and
0x3c for gradients; `usse2c -l`'s own list is decimal, so those are LD, LDB, LDL and
LDD. All **corpus**; nothing here is hardware.

**When a 0x1c word appears, and when the PDS samples.** A plain `texture2D(s, v.xy)`
with a varying coordinate emits **no word at all** — the main program is empty and the
sample appears in the iteration list as an entry with flags 0 (a projected plain read
gets flags 1), which is the sample kind the varyings section already settled. The
PDS iterates the varying and samples; the shader never sees it. A **dependent** read —
the coordinate computed in the shader (a product, a swizzle, any arithmetic), any bias,
explicit lod or gradients, a read inside a loop, and **every** vertex texture read —
emits one 0x1c word followed by a `wdf`. A **uniform** coordinate is its own case: the
main program keeps only the compiler's scalar move of the uniform (`or pa0, sa10, #0`),
and the smp word sits in the **secondary update program** — the per-draw program, not
the pixel program — and its fields do not fit the main program's window (below), so
how the sample is executed there is open. Projective reads carry **no projective
bit**: the compiler divides the coordinate first (an `rcp` word among the float
classes) and then emits the same plain 2D smp word, exactly as docs/ISA.md records
for the SGX545. The `samplerCube` read sets dim (h10-11) to 2 and its coordinate is
normalized into the internal register i0 (r124) by the movi and dot words before it —
the same home the SGX545's projective templates use.

**The base word.** `e0000000 e0010484`, the dependent 2D read at highp, is the compiler's
`smp.2d pa0, pa0, sa0, #0 [drc=0]`: the coordinate is the register pair the preceding
multiply wrote (pa0, pa1), the result overwrites it in place, the texture state is
sa0, and with lod 0 the lod source holds the unused pattern. Every bit sits where
docs/ISA.md's hw 1c table puts it and every operand checks against the shader, so the
layout column of the class table becomes **usse1-fit**, with the differences below.

**The fields, one family each.** The lod mode is the one field a fieldmap run
**confirms**: five same-length (5-word) shaders, one per GLSL mode, four distinct
values, no `warn:`:

    lod: 5 variants, 4 distinct values, class 0x1c
      l0   varies
      l2   varies
      l3   varies
      l4   varies
      l5   varies
      l6   varies
      l28  varies
      l29  varies
      h8   lod[0]
      h9   lod[1]
      h16  varies
      h23  lod[1]
    fields:
      lod[0..1] at h8-h9
      lod[1..1] at h23-h23
    confounders: l0 l2 l3 l4 l5 l6 l28 l29 h16

`lod[0..1] at h8-h9` is the SGX545's field exactly: 0 none, 1 bias, 2 replace
(the explicit-lod read), 3 gradients. The l0-l6/l28-l29/h16 confounders are the lod
source field moving with the mode — bias and lod name their source register, gradients
name i0 or i1 (r124/r125), and a plain read leaves the unused pattern. h23 follows
lod[1] in this family: the compiler sets skipinv for the lod and gradient reads and
clears it for the plain and bias ones, which is the same habit the SGX545 corpus
shows (tx_dep_if and vtx_lod carry skipinv). **probable** for h23 — a two-value
correlation, and the position is the SGX545's.

The other fields are **probable**, each from several shaders that agree but none from
a four-value run:

- **dim, h10-11**: 1 for texture2D and texture2DProj, 2 for textureCube — the SGX545's
  values (0 1D, 1 2D, 2 3D/cube). The cube word also moves its coordinate to r124.
  The 2D-against-cube run warns on program length (the cube coordinate needs its
  normalizing words), so the reading comes from the words, not the run.
- **the coordinate, l14-20 with bank h2 and h18**: the number counts **pairs** of
  32-bit registers, the fma's convention, not ISA.md's "first register". Four shaders
  agree: the swizzle `a.zw` of a varying at pa0-pa3 reads pair 1; the attribute q.xy
  at pa4-pa5 reads pair 2; a computed coordinate reads the multiply's destination
  pair; and a varying float bias at pa4 reads pair 2 in the lod-source slot. The
  first reading is ruled out by the swizzle, the attribute and the bias — the
  swizzle would read register 2, the attribute and the bias register 4 — while the
  pair reading fits all four; the computed coordinate reads 0 either way and does
  not discriminate. The bank bits are the SGX545's: pa in the fragment words (h2),
  r in the loop word (the loop's coordinate and result live in the r bank), and
  r124 for the internal-register coordinate.
- **the destination, l21-27 with bank h7**: the pair the multiply wrote, which the
  smp overwrites: pair 0 in place over the coordinate in the base word; pair 1 where
  the shader's temporaries sit at pair 1 (a `w.yx` coordinate, whose multiply runs
  with the pair-1 products as its addend); and, with two reads in one program, pair 0
  for the first and pair 2 for the second. h7 is set in every fragment word and
  cleared in the loop's (dst r). h7 is the SGX545's one-bit dst bank (0 r, 1 pa).
  *(Corrected 2026-12-15, below: a pair-2 word reads `… e0010485`.)*
- **the texture state, l7-13 with bank l30-31 and h17**: sa0 in every main-program
  word, all four samplers included. **The sampler number never reaches the word**:
  four shaders reading s0, s1, s2 and s3 compile to byte-identical words. On the
  SGX545 the state operand is a placeholder the patcher fills at finalize time; here
  the compiler names sa0 and the driver has to put the bound texture's four state
  words there. Where the unit number lives is not in these words.
- **the lod source, l0-6 with bank l28-29 and h16**: the unused pattern for lod 0 is
  the SGX545's exactly (l29 plus h16, decoded as #0). A bias from a single-component
  uniform names sa5 (pa4 in pairs); a bias from a varying names the varying's pair (pa2
  = pa4, the third iteration entry, a compile whose main word named sa5); gradients
  name i0 or i1. *(Corrected 2026-12-15, below: an expression as the bias names a
  temporary pair 1, not the uniform.)*
- **the coordinate format, h3**: mediump sets it (F16, the SGX545's field) and **so
  does lowp** — a lowp read is byte-identical to a mediump one, and h4 (C10) is never
  set anywhere. A highp varying mixed with a mediump one keeps the highp word: the
  expression's precision decides. The run prints `prec[0..0] at h3-h3` with two
  distinct values, **probable**. A `precision mediump sampler2D` declaration does not
  compile, so sampler precision cannot be tested.
- **drc, h0**: 0 in every word, including two dependent reads in one program, where
  a single `wdf` covers both — no alternation of the counter. ISA.md's alternating
  drc note is about the SGX545's loads (ix_tmp*), not its smp words, so whether a
  second in-flight read ever raises drc here is untested.
- **the mask, h12-15**: open. It is 0 in the plain fragment words and 0xc in the
  vertex, loop and some add frames — but not every add frame: `t + t` keeps 0 while
  `texture2DLodEXT(...) + a` and `texture2D(...) + a` set it, and the vertex words
  set it too. The SGX545's default mask 1 (h12 set) does not hold, and h14 and h15
  together — which the SGX545 rejects — appear here, so the field's meaning on USSE2
  is not the SGX545's; no family moved it on its own. It stays raw in the
  disassembler form.
- h1, h5, h6 (pcf), h19-22 and the repeat/rcnt bits are never set in any word; they
  stay raw.

**The destination's use does not reach the word.** Four shaders take the same read and
use the result as all four components, three, one, or twice: the smp words are
byte-identical and the difference is in the words after it (an unpack — a masked
sop2 write, a pair of `or`s, or the add itself). Nothing in the smp word selects the
result format — as on the SGX545, the texture state does — and the component use is
a following instruction.

**The uniform-coordinate anomaly.** The secondary-program word of the uniform-coordinate
shader (`a1414000 e0810684`) decodes positionally — class 0x1c, 2D, and the fields sit
where the table puts them — but its operands do not fit the main program's window:
the coordinate reads pair 5 and the destination pair 10 of a program whose PA count
is 1, the state reads from pa rather than sa, and lod reads 2 (replace) with the
unused-source pattern for a plain texture2D. Its iteration-list entry is new too —
flags 12, iterator 11, components 4, format 4, one register — values the varyings
sweep has never seen. Whether the secondary program numbers its registers in another
window, or the uniform sample is set up rather than performed, is **open**; one word
cannot say.

### 0x1c, dependent reads: the operands as the driver must patch them (C 2026-12-15)

**Status: spec side, 2026-12-15. Nothing here has run on the GPU.** The section above
read the smp's fields; this one settles what the **dependent** read names and what the
driver has to rewrite in it, to compile for a texture state of our own choosing. Shaders
are the spec-side workspace, minimally a varying `v` (and a second `w`), one or two
`sampler2D`s and a bit of GLSL; `fieldmap` runs are `smp-dst-slot` (two
members) and `smp-two-slot2` (three), and both prints `warn`-free over their
genuine members only; each manifest's other members are reading aids, said so in
its header. Every word cited is class 0x1c.

**The base word, read field by field.** `e0000000 e0010484` for
`gl_FragColor = texture2D(s, v.xy * 2.0)` is the last of the multiply's, the smp's and
the `wdf`'s three words.

- h27-31 = 0x1c (class), h8-9 = 0 (no lod), h10-11 = 1 (2D). **confirmed** by the
  lod run above.
- The **coordinate** is src0: l14-20 (pair number) with bank h2 and the high bank bit
  h18. It is pair 0 = pa0-pa1, the multiply's destination, because the multiply
  rounds the second coordinate and keeps the result there. Where the shader moves
  its coordinate through pair 1, the multiply is a GPR-pair form whose second-term
  products read pair 1 (src lane 0, src lane 1; then pair-1 lane 0, pair-1 lane 1),
  its result stays there, and the smp reads pair 1 (`e0000000 e001c484`). The
  coordinate is a **computed pair, numbered in pairs**, never the varying's own pa
  register. The difference reaches only the pair number in l14-20, and that number
  also depends on the source bank and the register window of each shader, so a
  fieldmap run over the family prints the varying's own pair as a confounder; the
  reading is **confirmed** by the words and **probable** as a run.
- The **destination** is l21-27 with one bank bit h7 (1 = pa). It is the same pair the
  multiply wrote (the smp overwrites its coordinate). With two reads in one program
  the first read writes pair 0 and the second **pair 2**: `e0000100 e0018484` then
  `e0000100 e0010485` in the 10-word two-read frame, the h7-pa destination 2. Run
  `smp-two-slot2` over the three programs of the frame reads
  `slot[1..1] at h7-h7`, and `smp-dst-slot` over two single reads
  `vpair[0..0] at h7-h7`, the bank. The pair number is only half in a run's
  reach (l23 is the number's lowest bit, h7 the bank); the value 2 is read from
  the word: **probable**.
- The **texture state** is src1: l7-13 (pair number) with bank l30-31 and the high
  bank bit h17. It is **sa0 in every word**, and a second sampler's read names the
  same sa0 (`e0000100 e0018484`, its destination pair and coordinate the only
  difference from the first's word): the compiler gives no selector, and the unit
  number lives in the iteration list. The driver writes the four state words at the
  pair the field names, counted in pairs as the dest and coordinate numbers are.
  Round 45's rewrite of the compiler's field to pair 5 (sa10-13) is therefore a
  choice of where to put the state, not a field the compiler fills: **confirmed**
  that the compiler writes pair 0; the rewritten word is only a number.
- The **lod source** is src2: l0-6, bank l28-29, h16. With lod 0 it holds the unused
  pattern (the SGX545's `#0`). A bias or explicit lod from a single-component
  uniform names **sa5** — sa10 in pairs, the uniform's own vec4 at the tenth SA —
  and all of u.x/u.y/u.z/u.w give the same word (`f0000005 e0000584`).
  **confirmed** by four values.
- The **mask** h12-15 is 0 in every word whose main program does no arithmetic after
  the sample, and 0xc in every word whose program then computes with the texel in a
  general register — with or without a bias, with two reads, vertex or fragment, in a
  loop or not. It does not follow the coordinate's pair, the destination's pair or
  the sampler. **probable** that 0xc is "read the texel into a GPR as f32, not as
  packed bytes"; the compiler never emitted another value, so the field's other
  values are untested. h21 (repeat) is 0 everywhere, so h12-15 is never a repeat
  count here.
- h23 (skipinv) is 1 on lod and bias words and 0 on plain ones — the earlier
  reading stands, **probable**.
- **Not in the word:** the **texture unit** (the iteration list's field 1), where the
  state comes from, and any projective bit.
- **The destination's format:** packed U8 texel bytes in the destination pair, as
  before; the driver unpacks it with following instructions, and the word does not
  select the format (the state words do).

**Bias and lod.** `texture2D(s, v.xy * 2.0, b)` sets lod 1 and names pair 1 for its
source (`f0000005 e000c504`), the compiler's own bias temporary. A single-component
uniform is the one case that names sa5 in a main word (`f0000005 e0000584`). An
expression as the bias (`g.x + h.y`, `g.z * g.x`, a varying `f`, a literal) also gives
pair 1, and there the bias is a move the compiler places in the **secondary program**
(`vmov` of the uniform's lexicographically first component, an add, a multiply),
whereas a one-component uniform, a product of uniform components or a varying `f` (as
`f * 4.0`) leaves no secondary word at all: the compiler leaves the bias to the
texture unit's state words (round 45's T0 bias field). A bias read with arithmetic
after it lands in the **main** program with lod 1 and sa5, and the multiply before it
only when the sample's coordinate is its own `vec2 t` temporary:
`texture2D(s, v * 2.0, b) + w` with a literal is a 6-word main program (one multiply,
the bias word, the `wdf`, the add). That word names the coordinate pair 0 in pa, its
destination pa as well, and the texel then ends in an **r** temporary for the add.

**texture2DLod in a vertex shader** compiles: `o0 = texture2DLod(s, q.xy * r.xy, l)`
gives the multiply (`a0040084 08a44186`), the smp (`f0000005 e080c684`: lod 2, h23
set, sa5, coordinate pa0 and destination pa0 with mask 0xc) and a `wdf`, between the
attribute moves and the varying write. The lod value never reaches the word, only the
mode — 0.0 and 1.0 are byte-identical. `texture2DLod(s, q.xy, 0.0)` on an untouched
attribute is a main-program 2D smp with lod 2 and sa5 at the attribute's pair
(`f0008005 e080c684`, h21 and h22 set, mask 0xc). A vertex
`texture2D(s, q.xy * r.xy, l)` (bias) does not compile in this compiler — the
overload search fails — so the vertex bias form is untested.

**texture2DProj.** The projective divide is the shader's: an `rcp` (`rpair61,
[mask=1]`, the reciprocal) and a multiply by it (the multiply whose second operand is
the reciprocal), then an ordinary 2D smp with h10-11 = 1 and no projective bit:
`texture2DProj(s, v * 2.0)` is 6 words; the vertex version does the same before the
varying write. **confirmed** by the two stages. (A uniform coordinate read
projectively is the iteration list's flags 1; the word is the same.)

**What the driver must do to a dependent word** (the synthesis):

1. The texture state is at sa0 (pair 0); move it, or rewrite l7-13 (and l30-31,
   h17), to the pair where the secondary program DMAs the four words — sa10 (pair 5)
   is the round-45 choice, and any pair with four free SAs is the same number.
2. The coordinate and destination are pairs **in pa** (h2 = 0, h18 = 0, h7 = 1); a
   dependent word never reads a varying directly and never writes r.
3. Mask from use: 0 for a read whose result only feeds a pack or the output, 0xc for
   one a following general-register instruction consumes. Both are legal words for
   both uses on the SGX545, so this is a performance/scheduling choice, not a
   correctness one — **untested here**.
4. Bias/lod words always name a temporary pair (1) for their source; the driver must
   know what the secondary program put there.

**Corrections to the section above.** *(a)* The coordinate was called "always the
multiply's destination"; it is not: with a `yx` swizzle and a non-trivial addend the
multiply's destination is pair 1 and the smp reads pair 1. *(b)* Two reads in one
program write pairs 0 and **2**, not 1. *(c)* A bias from a uniform names sa5 (sa10
in pairs, all components), not a varying and not the uniform's earlier pair. *(d)* The
compiler never puts the sample in the secondary program: `sec 1` means one word there
(the bias move), and the smp always sits in the main program or not at all. A lod
word with no add after it has no `wdf` (2-word main program) — the compiler relies
on the next use's dependency.

**Still needs a hardware probe:** the mask values other than 0 and 0xc (is 0xc a GPR
read format?); a dependent word whose state is at pair 5 with the four words there
(sa10-13), read back through a texel whose color names each word; the vertex bias
form (needs the extension or another compiler); and whether two reads to pair 0 and
pair 2 hardware honours the second pair the same way.

**Sweeps that change nothing, said so.** Three families moved nothing and therefore
prove nothing about field positions: the sampler sweep (four samplers, identical
words — the unit number is not in the word, above); the swizzle-varying sweep (a.zw,
b.zw, c.zw, d.zw — all four give the same word, because the varying each one uses
shows as iterator 1 in its iteration list and lands at pa0-pa3, so the coordinate
field stays at pair 1 whichever varying is read); and the coordinate-source frame
(four different varying pairs multiplied — the coordinate is always the multiply's
destination, pair 0). Their value is negative: the varying's identity and the
sampler's number do not reach the word.

**The probe, prepared, not run** (the spec-side workspace): the base word
as the `--copy` round's pixel task, with the coordinate at the texture's center and
the texel read back through o0. It needs the harness to put the bound texture's four
state words in sa0-sa3 first — the compiler's word only names sa0, and on the real
path the driver's finalizer fills it — which the file's comments spell out. On the
SGX545 hardware the same kind of read on an RGBA8888 texel returned one register in
BGRA order, so a texel back from o0 would confirm the in-place write, the pair
numbering and the state operand together.

The disassembler carries one `smp` form in `tools/usse2/usse2dis/usse2.def` (the
confirmed lod field, the probable fields above, the mask raw) with the fifteen real
words in `tests/known.txt` as indices 100-10e. Manifests (the spec-side workspace):
`man_lod4.mf` (the confirmed run), `man_lod.mf`, `man_dim.mf`, `man_prec.mf`,
`man_coord.mf` (the four-variant run that prints no field) and `man_dst.mf`; the
dim, dst and coord runs warn on program length by design and are reading aids, not
evidence.

### 0x1c, the read in sequence: operand widths, the wait, and probes (oracle, 2026-12-16)

**Status: spec side, 2026-12-16. Nothing here has run on the GPU.** The section above
reads the smp word alone. This one asks what the words *around* it must be for the
read to execute: how many registers each operand takes, when a wait is needed and
which one, and what a minimal hardware probe is. The corpus is our own GLSL, the
`smpc_*` family in `gen.py` (`texture()` → `smp_seq()`; each shader declares only what
it uses, so all of them compile; outputs in the spec-side workspace). Manifests in
`tools/usse2/manifests/`: `smp-lod-frag` (no warn), `smp-pair-seq` (its first two members), `smp-dst-bank` (no warn, but its members differ in the lod mode too),
`smp-drc`, `smp-dim-seq` and `smp-mask` (reading aid members, each says which).
Words outside the family are named by file. The probes are
the spec-side workspace, assembled by `sgx2-asm -c sgx544` to the words cited.
Every word cited is class 0x1c.

**Operand widths (confirmed for the destination; probable for the rest).** The
coordinate, the destination, the state and the lod source are **one register each**.
Their numbers count register pairs except for a top bit that extends them, but S2E
h16 does not extend a number at all: it is 1 exactly when S2N is 0, so it is a marker
bit on the zero (the unused-source pattern), whatever bank S2B names. The others:

- coordinate, CN l14-20 counts pairs: a product in pa0-pa1 reads 0, a swizzle at
  pa2-pa3 reads 1, and the internal r124 (i0) reads 62 with CB1 h18 set
  (l6o's cube words) -- r124 > 63 needs h18, and l14-20 alone cannot hold it.
  CB0 h2 is the bank's low bit (0 r, 1 pa); the r0 words (`…0400`) are the
  separate ones a second read writes in r. **probable**: no fieldmap reaches the top.
- destination, DN l21-27 with DB h7: 0 and 1 are pair 0 and pair 1 -- the two reads
  of one frame are `e001c404` and `e001c484` -- and h7 is the bank (0 r, 1 pa). 32 is
  l8 and l23 set with l27, i.e. l8-l24 as a 17-bit field whose l26 is the zero point
  (register 64), so 32 needs the bit above it (`e001c484`, h16). Run `smp-pair-seq`
  (the frame's two reads, values 0 and 32).
- state, S1N l7-13 with S1B l30-31 (2 = sa) and S1E h17: the compiler names sa pair
  0 in every word, the same word for one sampler and for a second one; four samplers
  and two uniforms give byte-identical words (`sam2.glsl`, `uo.glsl`).
- lod source, S2N l0-6, S2B l28-29, S2E h16: the unused pattern (S2B 2, S2E 1,
  S2N 0) with no lod; sa pair 5 (sa10-sa11) for a bias or a lod from a one-component
  uniform, with S2E 0. The assembler (`sgx2.xml`) reads h16 as one of the four
  numbers (`…C1C_H1`, `CB0`, `CB1`) plus the #0 pattern.
- the coordinate's format: h3 is set by mediump alone (`l6o/q_2d16`, h3 set; every highp read here has it clear).
- mask h12-15 and the wait's h19 move only with a post-wait use (below).

**The wait, `wdf` (oracle).** The compiler appends `wdf` to every read whose result it uses arithmetically, at the first use, and carries the read's drc:

- two reads with independent coordinates share one wdf with drc 0 (`smpc_two2`: `e001c404` at 1 and `e001c484` at 3, one `f9200000` after the second, mask 0 on both);
- a read whose coordinate is the previous read's result is waited for before the second is issued: read drc 0, `f9200000`, read drc 1, `f9200001` (`smpc_chain`: `e001c404`, `f9200000`, `e0010481`, `f9200001`); the rule is about the register: the one-sampler chain (`my/s_chain1`) and a two-sampler one (`my/s_chain`) differ only in the second read, `e0010481` (r0, sa pair 0) against `e001c401` (pa0, sa pair 2) -- the compiler moves the first texel into a temporary the second reads.
- drc is h0 of the read and l0-2 of the wait. Run `smp-drc`: the chain's second read against the independent pair's prints `dep[0..0] at h0-h0` and `at h2-h2 (inverted)` (the coordinate bank moves with the register it names; 3 words, a reading aid).
- the mask h12-15 = 0xc on a read whose texel is waited on and then used as floats (`smpc_use`, `smpc_two2`), 0 on one only waited on for the pack (`smpc_out`, `smpc_copy`) or waited on but used only as the output (`smpc_bias`, `e000c500`); the wait's h19 (l10) is set in the same frames (`f9200800`). **probable**.
- the wait comes with the first *arithmetic* use, not with the pack: `smpc_out` (3 words: read, wdf) and `smpc_bias`'s frame (6 words: read, wdf, the pack) both wait, so no frame here reads a result without a wait; a read word with no wdf after it is not a frame the compiler makes, and whether hardware needs the wdf at all is untested.

**The modes.** `lod[0..1] at h8-h9` with `lod[1..1] at h23-h23` (skipinv) over none, bias and explicit lod on three 6-word frames (`smp-lod-frag`, no warn), and 1 for a bias and 2 for an explicit lod more often since. The **dimension** is 1 for a 2D read and 2 for the cube: the cube word carries 0x800 in h10-11 where the 2D ones carry 0x400 and the 2D reads of one frame's two words both read 1; a run over frames of different lengths (`smp-dim-seq`) is a reading aid and its 1/2 is read from the words, **probable**. The cube coordinate is i0 (r124, CN 62 with h18); a 2D coordinate is a pair the shader computed, in r or pa.

**The mask h12-15.** Two 6-word frames with a read at index 1 differ only in what happens to the texel: `smpc_use` adds it to a varying (0xc) and `smpc_bias` uses it only as the output's float (`e000c500`, h12-15 = 0) -- and a frame that only copies it (`smpc_copy`, its pack folded to the plain read) is 0. So 0xc is the compiler's mark for a texel waited on and then taken into a general register, **probable**; the move runs with the bank, coordinate and lod bits, so `smp-mask` itself is a reading aid. One bias read gives two words: without a post-wait use it is `e0000584` with the lod source at sa pair 5 (S2N 5), and with one `e000c500` with the lod source at the unused pattern -- the src2 slot moves with the use here and no family moved it alone. Neither word is the one the assembler can write: see the gaps below.

**Projection and the vertex stage.** `texture2DProj(s, v * 2.0)` has **no projective
bit**: a countdown nop, a multiply by 2, an `frcp` of the w component, a class
`fop03` word, then the same `smp.2d pa0, pa0, sa0` -- **confirmed**: the 2D word is
the plain one. A vertex shader's plain `texture2D` is a **lod-2 read**, `f0008005
e080c604` (as earlier); `texture2DProj`, `texture2DLod` and the cube behave as in
the fragment stage. The vertex bias form still does not compile, and
`textureCubeLodEXT` is rejected (no overload).

**The texture state.** The compiler names sa pair 0 in every word. The four state
words are the draw's to place; `sgx544-a31.md`'s round-45 choice (sa10-sa13, S1N
5, S1B 2, S1E 0) is the same kind of number. The SGX545's 4-word state in 4
consecutive sa registers is the reading of that choice, **probable** here: no
compiler word carries more than its name.

**The minimal sequences** (assembled by `sgx2-asm -c sgx544`; sources in the spec-side workspace). A read is one word of one register each, so "sample unit N at the coordinate in rA (rB = rA+1), result to rC" is one `smp.2d` with rC as its destination and rA as its coordinate; the register numbers count pairs, so rA is an even register or the internal i<n>. The unit number N is not in the word: the state pair is, and the driver writes the bound texture's four words there. Then the wait, then the use.

- **2D:** `smp.2d pa0, pa0, sa0` -> `e0000000 e0010484` (the compiler's own, `probe/seq_2d.asm`: nop, read, `wdf` `f9200000`, `or o0, pa0, #0 [rpt=3 skipinv]` `50812009`). The assembler writes `smp.2d pa0, pa0, sa0 [h12_15=0xc]` -> `e0000000 e001c484` for the consumed form.
- **bias:** `smp.2d.bias pa0, pa0, sa0, sa10 [h12_15=0xc]` -> `f0000005 e000c584`: lod h8-9 = 1 and the lod source at sa10; the compiler's `f0000005 e000c500` differs only in S2E (h16, the source's extension) and in its state slot (see the gaps).
- **explicit lod:** `smp.2d.lod pa0, pa0, sa0, sa10 [h12_15=0xc]` -> `f0000005 e000c684`, lod 2; the compiler's vertex word `f0008005 e080c604` has the same lod and skipinv.
- **cube:** `smp.2d pa0, r124, sa0 [h12_15=0xc]` -> `e00f8000 e001c480`, dim 2; the compiler's `e01f0000 e001c800` differs only in h18 (the gaps).
- **a dependent chain:** `smp.2d pa0, pa0, sa0`, `wdf`, `smp.2d pa0, pa0, sa2 [drc=1]`, `wdf [drc=1]`; the compiler's `e001c404`, `f9200000`, `e0010481`, `f9200001` (`probe/seq_chain.asm`) have drc 0 then 1 like this.
- **the probe as a task** (`probe/seq_rd.asm`): `nop [nosched]`, the read, `wdf`, `fa440700` (the stock task's own word between sample and output), `or o0, pa0, #0 [rpt=3 skipinv]`, `nop [end]` -- `f8000940`, `e0010484`, `f9200000`, `fa440700`, `50812009`, `f8040140`. The harness sets pa0-pa1 to the texture's center and puts the four state words at sa0-sa3 before the task runs.

**Assembler gaps found (in `sgx2-asm`, not worked around).** Each line below is its own one-line source (kept in the spec-side workspace):

- the smp state slot checks a pair number as a register: `smp.2d.bias pa0, pa0, sa5, sa10` and `smp.2d.bias pa0, pa0, sa0, sa5` both fail ("r5 is odd"), and `smp.2d pa0, sa5, pa0` too. With `sa0`/`sa10`, `smp.2d.bias pa0, pa0, sa0, sa5` writes the compiler's `f0000005 e0000584` (S1E 0, S2E 0, lod 1), and `smp.2d.bias pa0, pa0, sa0, sa10` fails on the lod source instead. So the bias with its uniform at sa pair 5 has no spelling whose state and source are both the compiler's: `f0000005 e000c584` (h16 set) at best.
- **CB1 (h18)** is never written: `smp.2d pa0, r124, sa0` -> `e00f8000 e0010480`, and `i0` (which parses to r124) gives the same, where the compiler's cube word is `e01f0000 e001c800`. The extension bit needs its own path in `sgx2-isa-encode.c`; i0-i3 likely want their own 3-bit number (an operand with h18 set prints as r124 = i0, so i0 should encode 0).
- `[copy]` is not an item: the mask's float semantics cannot be said.

### 0x1c, the cube read, and the bias, lod and gradient forms (oracle, 2026-12-16)

**Status: spec side, 2026-12-16. Nothing here has run on the GPU.** The shaders are
the spec-side workspace to `q19.glsl` (outputs `o1` to `o19`, chosen words in
`gen/`), compiled by the same harness. Manifests are in `tools/usse2/manifests/`
(`cubelod-lod`, `cubelod-lod-src-v`, `cubelod-bias-src`, `cubelod-src-bank`; OUTDIR
the spec-side workspace); the first two pin fields cleanly, the last two print no `warn:` but
their labels move with each other, so they are read with the words. Every word cited
is class 0x1c. The facts are the compiler's output and the ISA page's hardware notes;
no new hardware run.

**The cube read.** `textureCube(c, dir)` uses the same smp word as the 2D read with
the dimension field h10-11 = 2 (2D is 1); no other bit changes and there is no
projective or cube-face field. The shader's own words build the direction before the
smp (a fmul for `a.xyz * 2.0`; dot, rsq and a multiply for `normalize`; pck/move
words for a literal third component), and the word does no face selection or
major-axis divide: the hardware does the cube lookup from the direction. The
coordinate is the single register operand (CN l14-20, bank h2/h18) and names a
**3-component run**: at highp, three consecutive 32-bit registers (x, y, z) starting
at the named register, not a pair. When the compiler builds the direction in ordinary
registers the words show the run: `textureCube(c, vec3(a.x, a.y, a.z + 1.0))` names
pa0 and the one fadd writes pa2 (pa0, pa1 are the varying); `vec3(a.x, -a.y, 1.0)`
names r0 and the pck/move fill r0, r1 then the third lane. When the direction is
computed the compiler normally puts it in the internal register i0 and the coordinate
field reads **124 in the r bank** (h2 = 0, h18 = 0): CN 124 is the single-register
alias of i0, and the 3 components are the first three lanes of that 4-lane register.
This corrects the earlier note on this page that the cube coordinate is CN 62 with
h18 set: 62 is the pair number and the compiler does not write it, and h18 is 0. A
coordinate in ordinary r is CN 0 (r0); in pa it is CN 0 with h2 = 1 (pa0). The
precision: mediump and lowp set h3 (F16), where the 3 components pack two per
register (two registers); highp clears it. The state operand is the same src1 slot
(sa0 in every cube word) and the cube unit's state is the same **four words** as
2D's: the word gives no larger state, and per the ISA page's hardware notes the cube
is T1 layout 2 with the same T0-T3. **probable** for dim, the 3-component run and
the 4-word state; **confirmed** that the coordinate field is a single register name
and that no face/major-axis words are emitted (the shader family).

**The plain-varying control.** `textureCube(c, v)` with an unmodified varying compiles
to an empty main program: the PDS samples it, as for 2D. The USP differs from a plain
2D read's in one 16-bit iteration-list field that is 3 for the cube read and 2 for
the 2D one (the coordinate dimension); the compiler emits no smp word.

**The lod and bias source.** The bias, explicit-lod and gradient modes all take their
source from the same src2 slot: pair number l0-6, bank l28-29, extension h16. With
mode 0 the slot holds the unused pattern (bank code 2, h16 = 1, number 0, the `#0`
form). `cubelod-lod-src-v` (four 6-word vertex frames with the smp at index 2 and the
lod source at pa pair 0, 2, 3 and 4, no warn) prints `n[0..2] at l0-l2`: the number
is the **pair number** (bits 0-2 confirmed; the upper bits of the 7-bit field were
not reached). The bank code is 2 for pa and 3 for sa (`cubelod-bias-src` and the
words: a varying source names its pa pair, a uniform or literal source names sa pair
5, sa10, in every shader tried; the compiler moves the selected uniform or literal
into sa10). The value is not in the smp word: literal 0.0, 1.0 and 2.0 give the same
main word and only the secondary program's move word changes, and a uniform component
and a literal at sa10 give the same word. A bias from a varying at pa4 is
`e0000002 e000c500`, a bias from sa10 is `f0000005 e000c500`; a vertex explicit lod
from sa10 is `f0404005 e080c684`. **confirmed** for l0-2 as the source pair number;
**probable** for the bank field (l28-29) and the sa10 placement.

**The mode field.** h8-9 selects: 0 none, 1 bias, 2 explicit lod (replace), 3
gradients. `cubelod-lod` over four 6-word frames with the smp at index 1 (none, bias,
explicit lod, gradients; no warn) prints `lod[0..1] at h8-h9` and `lod[1..1] at
h23-h23`: **confirmed** over four distinct values. h23 (skipinv) is set for explicit
lod and gradients and clear for none and bias; the earlier note that bias sets it is
wrong. The frames' src2 source and the gradient frame's destination move with the
mode and print as confounders.

**Cube bias and cube explicit lod.** `textureCube(c, dir, bias)` is the 2D bias word
with dim 2 and the cube coordinate: `f01f0005 e000c900` (bias from sa10) and
`e01f0002 e000c900` (bias from pa4), lod = 1, h23 clear. Vertex `textureCubeLod(c,
dir, lod)` is `f01f0005 e080ca00`: dim 2, lod = 2, h23 set, source sa10. The fragment
extension forms `textureCubeLodEXT` and `textureCubeGradEXT` are rejected (no
matching overload), and the vertex bias overload fails, as for 2D. **probable** (the
words; no separate run).

**Gradients.** `texture2DGradEXT(s, coord, dFdx, dFdy)` sets lod = 3, h23 set, and
src2 names the first of **four consecutive registers**: the two derivative vectors,
in the ISA page's hardware order (ds/dx, ds/dy, dt/dx, dt/dy). The compiler's word
names only the first, e.g. `e0000001 e0800784` for a gradient starting at pa pair 1
(pa2-pa5); there is no separate gradient count or second source. The cube gradient
extension does not compile, and the ISA page's hardware notes say `smp.3d.grad` is
unusable while `smp.2d.grad` on a cube's state ignores the z derivatives, so the
driver computes a cube's LOD in the program. **probable** for the source field; the
four-register read is the ISA page's hardware note.

**Projection.** `texture2DProj(s, computed)` has **no projective bit** in the smp
word: the divide is the shader's. The compiler emits a reciprocal of the w component
(class 0x06 rcp) and a class 0x03 multiply before an ordinary 2D smp.
`texture2DProj(s, a * 2.0)` is nop, fmul, frcp, c03, then the plain 2D word
`e0000000 e0010484` and wdf; with a post-use the word is `e0000000 e001c400`
(destination r0, mask 0xc); with a bias it is the ordinary bias word
`f0000005 e000c500`. The vertex form does the same before a lod-2 2D smp
(`f0808005 e080c684`). A projective read of an untouched varying has an empty main
program (the PDS samples it projectively; the iteration list's projective flag is the
earlier section's). **confirmed** by the fragment and vertex forms and the word's
identity with the plain 2D read.

**Assembler spellings (sgx2-asm).** The compiler's words can be written, with one
exception:

- bias: `smp.2d.bias r0, r0, sa0, sa10 [h12_15=0xc]` -> `f0000005 e000c500` (the
  earlier note that the assembler's sa10 sets h16 is wrong: the difference from
  `e000c584` was the operands pa0 against r0);
- explicit lod: `smp.2d.lod pa4, pa2, sa0, sa10 [skipinv h12_15=0xc]` ->
  `f0404005 e080c684`;
- gradients: `smp.2d.grad pa0, pa0, sa0, pa2 [skipinv]` -> `e0000001 e0800784`;
  `smp.2d.grad pa8, r0, sa0, pa4 [skipinv h12_15=0xc]` -> `e0800002 e080c780`;
- cube bias and cube lod: `smp.3d.bias r0, r248, sa0, sa10 [h12_15=0xc]` ->
  `f01f0005 e000c900`, `smp.3d.lod r0, r248, sa0, sa10 [skipinv h12_15=0xc]` ->
  `f01f0005 e080ca00`;
- the cube read `e01f0000 e0010880` / `e01f0000 e001c800` is written `smp.3d r0,
  r248, sa0 [h12_15=0xc]` (or without the mask): the assembler's smp pair numbering
  divides the coordinate register number by 2, so `i0` and `r124` encode CN 62 and
  not the compiler's 124, while `r248` (248 / 2 = 124) gives the compiler's word and
  disassembles as r248, not i0. The internal-register alias (fields 124-127) needs
  its own case: i0 should encode 124 without the pair division. The r0 coordinate
  form is written directly: `smp.3d pa0, r0, sa0` -> `e0000000 e0010880`.
- `smp.3d.f16` and `smp.3d.c10` exist and write h3 / h4.

**Open.** Whether the float classes' r pair 60 and 61 (the compiler's temporary pair
in every fma/fadd/fmul here) are the internal registers i0 and i1: the dataflow fits
(a movi i0 followed by fadd pair 60, a fmul pair 60 followed by the cube smp at CN
124), and the hardware probe in this page did not reach pair 60. Whether a 3-register
cube coordinate in the r/pa bank and in i0 is read as the first three registers on
hardware (the ISA page's hardware cube read is on the 2D/3D form); the state words
for a cube are still T0-T3 with T1 layout 2, with no word-level difference.

### 0x1c on hardware: what a dependent smp writes (C 2026-12-16)

**Status: hardware, 2026-12-16, our own programs only.** The probe build
writes one register of the pixel task straight to o0 after the dependent read and its
wait, with no pack (`SGX_DEP_RAW=k`: pa(base+k), base the read's destination as the
compiler named it), and `sgx_tri544` prints the raw 32-bit words. The target is
BGRA8888, so a printed RGBA pixel `p0 p1 p2 p3` is the register `p3<<24 | p0<<16 |
p1<<8 | p2`. A 4x4 texture, nearest, with known bytes; both a constant coordinate
(`SGX_DEP_COORD=0.375,0.625`, texel (1,2)) and one texel per pixel (`uv=0.1875,8.1875`
under `op=dep`), read over rows 0-3 and columns 0-7, so both rows of each row pair and
every texel. Runs, outputs and scripts: the spec-side workspace (matrix.sh, dn.sh, runs/).

**One register, packed U8, in the stored order (confirmed).** The destination of a 2D
dependent read holds the texel as four 8-bit lanes, exact on every pixel and on both
rows of every row pair:

- rgba8888: the stored bytes, byte 0 B, byte 1 G, byte 2 R, byte 3 A (the texture's
  BGRA copy), e.g. texel (1,2) `d5d5a272` read back as uploaded;
- 565: widened to 8888 by bit replication in the same order, A = 0xff (texel (1,2),
  stored 0x74a4, reads R 0x73 G 0x96 B 0x21 A 0xff). **Corrected 2026-12-21:** this was most
  likely an 8888 texture, widened by Mesa before the upload: the present driver stores 565, 5551 and
  4444 that way for 2D textures and cube maps. Real 16-bit texels (T1 0x05 and 0x04, T3 select 1) were
  first read in a volume (`sgx_gl21_544 packed3d`), and come back with **red in byte 0** and blue in
  byte 2, packed (5551) and as F32 (565), as round 47 has the PDS's F16 return of 565. Stock's plain reads agree: 565, 4444, 5551 and an
  8888 texture of R, G, B, A bytes all go to the output with the same move;
- L8: L in bytes 0-2, A = 0xff (`c3c3c3ff` for 0xc3).

The read writes **only** that register. k=1 is the coordinate's v, untouched (0.625
for the constant coordinate; (y+0.5)/4 per row otherwise), and k=2, k=3 are registers
the read never writes (values left by the coordinate's arithmetic or earlier tasks,
patterned by column and by row pair). **The wait's float bit does nothing here:**
with `SGX_DEP_TEXF32=1` (the `wdf` with h19 set, as the stock compiler writes before
an arithmetic use) k=0..3 are word for word the runs without it, in all three formats.
So no float channels appear in pa+0..pa+3. A program that reads the texel as four
F32 registers from the destination reads the coordinate and stale registers, which is
the alternate-row striping and wrong colors of every arithmetic dependent read. The
texel needs an unpack from the one U8 register (or a return-format state bit, as T3's
F16 bit does for the PDS's samples; untried on smp).

**The destination field counts registers, the coordinate field pairs (confirmed).**
The plain 2D read worked because its destination is pa0. The cube read (`tex=cube
dep`, word `e0408000 e0010884`, DN 2, CN 2, the direction in pa4-pa6) and the bias read
with mipmaps (`op=depbias mips`, `e0204002 e0000584`, DN 1, CN 1, the coordinate in
pa2-pa3, bias at pa4) both left their named destination untouched: in the cube, k=0..2
were the direction's x, y, z (2.0 / -2.0 on the major axis, every face) and in the bias
the coordinate's float, at B = 0, 1, 2 and -1 alike. Flipping only DN in the word
(`SGX_DEP_SMP_XOR`):

- cube, DN 2 -> 4: pa4 holds the texel, exact on all six faces (each face's own texel
  (0,0) on row 0, (0,3) on the last row; the hardware picks the face);
- bias, DN 1 -> 2: pa2 holds a texel; pa4 (where pair 2 would be) holds 0.

So **DN is a register number** (pa<DN>; 0 is pa0 under either reading), while the
coordinate kept its pair reading in both words (CN 2 = pa4 for the cube's direction,
CN 1 = pa2 for the bias's coordinate: the reads fetched the right texels). The
compiler and this page's earlier sections encode DN as a pair number, which writes
pa(2N), not pa(N), for any destination above pa0. The cube's 3-component direction
from the named register works on hardware once the texel lands.

**Bias with mipmaps.** The bias runs read hashed level data, not solid levels: the
test's solid-color fill applies only inside its ETC1 branch, so `bias=B` cannot yet
tell levels apart. Rerun after DN is fixed and the fill is moved.

### 0x1c on hardware: the return format (C 2026-12-18)

**Status: hardware, 2026-12-18, our own programs only.** `sgx_tri544 tex=rgba8888
size=4x4 op=dep` (nearest, a computed coordinate over every texel), with the smp's h12-15
set by `SGX_DEP_SMP_MASK` and one register past the read's destination written to o0 as
it is (`SGX_DEP_RAW=k`). Runs: `runs-2026-12-18/jgap/res/p1`-`p11`.

**h12-15 picks the format the texel comes back in (confirmed):**

| h12-15 | registers from the destination | contents |
|---|---|---|
| 0 | 1 | packed U8, stored byte order (the section above) |
| 0x4 | 1 | the same, word for word |
| 0x8 | 2 | F16 pairs: bytes 0 and 1 in the first (low half byte 0), bytes 2 and 3 in the second |
| 0xc | 4 | F32: byte k in register k |

- The float forms hold each byte's **value 0-255**, not 0-1: texel (0,0), stored B 0xb5,
  G 0xa5, R 0x03, A 0xb9, read back as 181.0, 165.0, 3.0, 185.0 in pa+0..pa+3 with 0xc,
  and as halves 0x59a8 (181) and 0x5928 (165) in pa+0 with 0x8. Every texel of the 4x4
  agreed. So a channel is its register times 1/255.
- The order is the stored one, as with U8: for our BGRA copy of an RGBA texture the shader's
  red is register 2.
- T3 b31 (the PDS's F16 return) does nothing to a dependent read: with T3 0x80002000 the
  packed register was word for word the run without it.
- This is the stock compiler's mark (the oracle sections above: 0xc on a texel taken into
  a general register as floats). The read takes four (or two) registers from its
  destination, so the compiler gives each read that many pa registers.

- **A cube's F32 return** (**hardware**, 2026-12-20) is right for half-float cubes in a pixel
  program: 21 of 21 dEQP-GLES2 cases.
- **The wrap fields choose how a cube filters across its edges** (**hardware**, 2026-12-20, the
  pictures of dEQP-GLES2 vertex.texturecubelod, LINEAR): with REPEAT the neighboring faces' colors
  are blended in, so the filter is seamless, as ES3 asks; with clamp (`SGX_DEP_T0=07f81490`) it stays
  within the face. ES2 without seamless cubes repeats within the face, which neither does, and at the
  smallest levels, all edge, the case fails for it: a difference of 51.6 with REPEAT and 6.7 with
  clamp, where 0.07 is allowed.

**Open:** formats other than RGBA8888 and the linear filter in the float forms (the
driver's `op=dep` runs check them against the CPU reference).

### 0x1c on hardware: the texture's wrap (C 2026-12-18)

**Status: hardware, 2026-12-18, our own programs only.** `sgx_tri544 tex=rgba8888 op=dep`
(the texel read at the varying times 2 minus 0.5, so the coordinate runs past both edges, and
compared with the CPU's GL reference) with `SGX_DEP_WRAP=0`: the program puts no wrap of its
own on the coordinate (checked in the `SGX_DEBUG=nir` dump: no fmin or fmax before the smp).
Runs: `runs-2026-12-18/coal/res/c0`-`c7`.

| run | wrap (T0) | filter | size | coordinate | pixels off |
|---|---|---|---|---|---|
| c0 | clamp | nearest | 64x64 | 0.1-0.9, in-shader clamp on (reference) | 0 of 4096 |
| c1 | clamp | nearest | 64x64 | 0.1-0.9 | 0 |
| c2 | clamp | nearest | 64x64 | -1.5 to 2.5 | 0 |
| c3 | clamp | linear | 64x64 | -1.5 to 2.5 | 0 (tolerance 1) |
| c4 | clamp | linear | 17x13 | -1.5 to 2.5 | 0 (tolerance 1) |
| c7 | clamp | linear | 64x64 | about -100 to 100 | 0 (tolerance 1) |
| c5 | repeat | nearest | 64x64 | -1.5 to 2.5 | 0 |
| c6 | mirror | nearest | 64x64 | -1.5 to 2.5 | 0 |

No run faulted, timed out or reset (timeouts=0 resets=0 faults=0 lost=0).

- **The texture state's wrap applies to a dependent read (confirmed)**, for clamp to edge,
  repeat and mirror, as it does to the PDS's sample. A coordinate past the edge does not
  fault (the compiler had wrapped every dependent coordinate on the belief that it would).
- The compiler now leaves a clamp-to-edge axis to the unit (`dep_hw_clamp`, off with
  `SGX_COMPILER_DEBUG=nodephwclamp`), and repeat and mirror too (off with
  `SGX_COMPILER_DEBUG2=nodephwwrap`, which takes the fraction or folds the coordinate in the
  program as before). With linear filtering and repeat, the caustics read of sm_jelly (a
  256 x 256 texture, its coordinate up to a few periods from 0) read the same CHECK pixels at
  800x600 and one step closer to the stock driver's at 2048x1536 (the center's red 59 to 60,
  stock's value), and the 3D phase lost 7.5 ms (sgx544-a31.md, "The jellyfish 3D phase: texture
  layout, wrap and the dependent read").

**Open:** the other formats, a non-power-of-two size with repeat (GLES2 allows it only with
clamp), and mipmapped reads.

**The coordinate written in place (hardware, 2026-12-18).** With the copies into the read's pa
pair gone (s2_coalesce_copies), the coordinate's own words write it: `fma pa20.y, r0.x, ...`
(lane 1 from lane-0 sources through the x forms) and `fma pa20.x, ...`, then `nop [nosched]`
and the smp. sm_jelly at 800x600 and 2048x1536 gave CHECK pixels identical to the copying
build, so fma's write mask into pa and its x broadcast hold ahead of a dependent read
(`runs-2026-12-18/coal/res/j1`, `j2`). The nop before the smp is kept: the no-hazard
rule above was measured between ALU words only, and every stock read has the nop.

### 0x1c on hardware: the coordinate and texel in temporaries (C 2026-12-18)

**Status: hardware, 2026-12-18, our own programs only.** The stock compiler's dependent
reads name general registers: `smp.2d.bias r0, r0` and the chain word `e0010481` with its
coordinate in r0. Ours named pa past the iterated registers, four of them for an F32 texel,
which widened the task's window by four. With `s2_dep_temps_ok` the caustics read of sm_jelly's
jellyfish program is `smp.2d r0, r0, sa0 [h12_15=12]`: its coordinate in r0-r1, written by
the two masked `fma` words before the `nop`, and its texel back in r0-r3, scaled in place by
`fmul r0, r0, b3_12.x` and `fmul r2, r2, b3_12.x [h7_8=1]`. sm_jelly at 800x600 and
2048x1536 gave CHECK pixels identical to `coal`'s (`runs-2026-12-18/cmb7/res-t2/C1`,
`C2`).

- **The r bank works for both operands with the F32 return (confirmed).** The bank bits are
  the ones the earlier sections name: h7 for the destination (0 r, 1 pa), h2 for the
  coordinate (0 r).
- **The destination field counts registers in the r bank too, and the coordinate field counts
  pairs (confirmed).** `SGX_DEP_TEMPS_REG=4` (a probe: the run no lower than r4) moves the run to
  r4-r7. The word is `e0808000 e001c400` (`smp.2d r4, r4, sa0 [h12_15=12]`), against
  `e0000000 e001c400` at r0: DN 4 in l21 and up, CN 2 in l14 and up. sm_jelly's CHECK pixels at
  both sizes were the same as at r0 (`res-t2/P1`, `P2`). That is the pa rule of "what a
  dependent smp writes", now for r.
- The earlier failure of a temporary destination (2026-12-16) came from writing DN as a pair
  number, not from the bank.

`SGX_COMPILER_DEBUG=nodeptemps` puts the read back in pa.

**A word written over its own operands.** The allocator now lets a one-pair `fadd`, `fsub`,
`fmul` or `fma` write the pair of an operand it reads for the last time
(`SGX_COMPILER_DEBUG2=noinplace` turns it off). It keeps a word out of this when one of its
lanes would read the register the other lane writes, for example `fmul r0, pa2, r0.x` with both
lanes written. What that lane reads was not measured then (it is now, below); usse_sim refuses
such a word for class 0x01 and for fma. The same-lane forms ran in the jellyfish program, in the CHECK runs
above, and in the dEQP sets (float42, tex50p, sh50, vary50) with no new failures.

**What such a lane reads: the register as it was before the word (C 2026-12-20, confirmed for the
forms below).** `lane_probe` (`runs-2026-12-20/onecopy/lane_probe.c`) runs loops
`c = op(c, swizzled)`, whose copy back into c `SGX_COMPILER_DEBUG2=coalcrosslane` folds into the
word that makes it, so that the word writes the pair it reads. Each op ran with 0 to 4 more vec4s
kept through the loop, 1 to 4 trips, three sets of values, 12 runs a program. The pixels were
compared with three rules: both lanes read the old values; lane 1 reads what lane 0 just wrote;
lane 0 reads what lane 1 just wrote. All 80 programs gave the old values, with the switch and
without; 55 of them had such a word with it (`res-lane/lane-on.out`, `lane-off.out`).

| word | the lane that reads the other's register | pairs measured (r) | the rule the pixels exclude |
|---|---|---|---|
| `fsub`, `fmul`, offset 3 for lane 0 (`.yzwx`) | 0 | r2, r12, r16, r20, r22 | lane 1 written first |
| `fsub`, `fmul`, `.wxyz` | 1 | r2, r12, r16, r20, r22 | lane 0 written first |
| `fsub`, lanes swapped (`.yxwz`) | both | r0, r2, r8 to r22 | either order |
| `fsub`, `fmul`, `.yyww` | 0 | r0, r2, r8 to r22 | lane 1 written first |
| `fsub`, `fmul`, `.xxzz` | 1 | r0, r2, r8 to r22 | lane 0 written first |
| `fma`, srca `.x` for both lanes (`.xxzz`) | 1 | r0, r2, r8 to r22 | lane 0 written first |

Not measured: `fma` with lane 0 reading lane 1's register (the compiler made no such word here),
the cross-lane read through srcb or the addend of an `fma`, `fadd`, `fmin` and `fmax` (the probe's
swapped `fadd` and `fmin` were built through copies), the pa bank, predicated words and repeats.
The compiler and usse_sim still refuse every such word; both could now allow the measured forms.

### 0x1c in a program: where the read and its wait go (oracle, 2026-12-19)

**Status: oracle, 2026-12-19.** The stock compiler on the PC, our own shaders: glmark2's
jellyfish fragment shader and 24 variants of it (no dependent read, the read alone, more
independent work before and after the read, two reads, the texel at each precision). Outputs in
the spec-side workspace (`v.glsl`, `k.glsl`, `h.glsl`); manifests
`wdf-nosched-ireg` and `smp-ret-prec`. The schedule in prose, and what it means for our
compiler, is in the run record `runs-2026-12-19/depread/STOCK-PLACEMENT.md`.

- **The wait follows the read directly.** In every program here the word after the smp is its
  `wdf`. Independent arithmetic is not moved in between, even five vec3 multiply-adds that need
  nothing from the texel (`k_lateuse`, `j_extra`): all of it runs after the wait. The only words
  seen between the two are a MOE `smlsi` (`k_two`, `k_lateuse`) and one move of a constant into
  pa (`j_depuse`). With two reads, the second read's coordinate words go between the reads and
  one `wdf` (drc 0) waits for both (`j_twodep`; `smpc_two2` above). This replaces the
  "at the first use" in the wait's list above: the wait sits at the read, and the first use can
  come many words later (8 in jellyfish).
- **No nop before the read.** The word that writes the coordinate's last lane comes
  directly before the smp in all of these programs and in the `smpc_*` frames above. The
  hardware section's "every stock read has the nop" does not hold for these programs.
- **The wait's h11 follows the next word, not the texel (probable).** h11 (`nosched` in
  sgx2.xml) is set on the `wdf` when the word after it writes an internal register, and clear
  when that word writes pa. A texel taken as F32 and scaled shows both: `h_x2` (the product to
  pa) has it clear, `h_mul` (the product to an internal register) has it set. `h_sw`, a swizzle
  through pack words, has it clear. Run `wdf-nosched-ireg`: `ireg[0..0] at h11-h11`. So the
  set bit in "A sampled texel as a float" and the "h19" in the wait's list above are this h11,
  the internal-register rule, and not a return format. h19, which sgx2.xml and usse2.def
  name `texf32`, is 0 in every `wdf` here.
- **The return format follows the texel's precision (probable).** h12-15 is 0xc for jellyfish's
  highp texel, 0x8 for a mediump texel from a mediump sampler (`j_mpsmp`), 0 for a lowp texel
  from a lowp sampler (`j_lowsmp`): run `smp-ret-prec`, `ret[2..3] at h14-h15`. A
  `precision mediump float` default with the default sampler still gives 0xc (`j_mp`, the same
  words as highp). The F16 and U8 texels stay in the coordinate's pa pair (h7 set). The F32
  texel goes to r0-r3 in jellyfish, and to pa when four dead pa registers are there
  (`k_two`, `k_scalar`, `h_dot`: F32 texel in pa, temporaries 0).
- **The coordinate is written over its own source's dead pa pair.** Jellyfish's two
  coordinate words write pa0-pa1, the iterated vWorld registers they read last (smp h2 = 1,
  the coordinate in pa). The coordinate's middle value (z - y) is in the float classes'
  pair 60.
- **The float classes' r pairs 60-62 are not temporaries (oracle).** The USP header's
  temporaries count (u16 at 0x46) is 0 in `j_nodep`, `k_two`, `k_scalar` and `h_dot`, all of
  which write and read pairs 60 and up. It is 4 in jellyfish, which is the F32 texel's r0-r3
  alone. This supports reading pairs 60-62 as i0-i2 (the open question in "The cube read").
- **No scale after an F32 read.** No stock program here multiplies an F32 texel by 1/255
  before using it, so the stock compiler expects the F32 return in 0-1. Our hardware runs read
  0-255 with our state words ("0x1c on hardware: the return format"). Which state bit or format
  gives 0-1 is **open**. The stock capture below narrows it to T3 b31.

### The jellyfish program as the stock driver uploads it (capture, 2026-12-19)

**Status: capture (O), 2026-12-19.** The stock driver ran our sm_jelly on the tablet (stock-mini,
DDK 1.10) under pvrtrace. The uploaded programs were read from the client's copy of the pixel
code heap. Fields and counts only. The full write-up, with timing, is the run record
`runs-2026-12-19/stock-jelly/README.md`. **No fieldmap run** stands behind the class
0x03 mask reading below: it is one program's words plus the depread lab's, so it is **probable**.
A manifest would need a sweep of vec2/vec3/vec4 sums into internal registers.

**The upload: phase word, compiled words, appended end.**

- **The opener.** The driver puts the one-phase opener `phas.i #0, #0 [wait=7]` (no end) in
  front of the compiler's 15 words.
- **Operand renumbering only.** The driver changes four words, and only in operand numbers:
  - the three coordinate words' constant fields (each +2);
  - the smp's texture-state field, l7-13 (0 to 5).

  The wait, its h11, the four-lane words and the pack come out as compiled.
- **The end is a driver word.**
  - **Blended draw:** the driver appends a class 0x10 word with **h18 set**. It is `sop2 o0,
    pa0, o0`, c1 = src1 alpha, c2 = 1 - src1 alpha, by the SGX545 table: SRC_ALPHA,
    ONE_MINUS_SRC_ALPHA. The pack stays as compiled, writing pa0 with h18 clear. 17 words.
  - **Blend off:** nothing is appended. The pack's destination bank becomes o (h0-1 = 1) and
    its **h18 is set**. 16 words.

  So **h18 ends the program in class 0x10 and in the pack (class 0x08)**, as the SGX545 has
  it. This is the form our blend epilogue already uses.
- **The appended blend word is the same in every blended draw of the frame** (the gradient's
  and fs_const's too).

**The smp's state field counts pairs (probable).** After the upload the caustics read's state
field l7-13 is 5. The four texture words sit ten words into the constant block that the
secondary PDS program DMAs into sa, so pair 5 = sa10-sa13 if the block lands at sa0. This
agrees with "the texture state, l7-13" above being a pair number, like the coordinate.

**The read's return format follows the use (probable).** fs_dep's program (the caustics read
alone, its texel straight to the output through one class 0x10 word) has h12-15 = 0, packed
U8, one register. The jellyfish's (arithmetic on the texel) has 0xc. The rest of the smp word
is the same in both.

**The F32 return's range.** The jellyfish's smp is ours in every field but the coordinate bank
(h2), and the program never scales the texel. The caustics' T0 and T1 match what our driver
writes for that texture. **T3 differs:** stock 0x80002000, ours 0x00002000. "0x1c on hardware:
the return format" tried T3 b31 with the packed return only. So **T3 b31 with h12-15 = 0xc
giving 0-1 floats is the likely answer (G), not yet run.**

**Class 0x03 widths 2 and 6: the add and the multiply, with a four-lane mask (probable).**

- **The forms.** The stock jellyfish's four-lane words are all class 0x03, all writing the
  internal registers (DN pair 61):
  - vAmbient + vDiffuse and the + caustics.rgb are width (h20-22) **2**;
  - the multiply by the color map is width **6**.

  The program's one-lane words use the same forms: the alpha's add is width 2, the pow's
  multiply after the `flog2` is width 6. So width 2 is the add, width 6 the multiply. Neither
  is the dot (0, 1) or our staged multiply-add (3).
- **Four-lane against one-lane, inside one width:** h7-8 (the `WMASK` field in sgx2.xml) is 3
  against 1, and **h9-10 (`C03_H9_10`) is 1 against 0**. Nothing else differs:
  - h11, h15, h16 and h23 are set in both;
  - h12-13, h17-19 (but one one-lane word's h17) and h24-26 are 0 in both.

  Reading **h7-10 as a four-bit lane mask** (x = h7 to w = h10) gives x, y, z for the vec3
  sums and x alone for the scalars.
- **The depread lab fits the mask reading at widths 2, 6 and 7** (`k_many`'s width 7 word: mask
  x, y, z) **and in one width 3 word** (`j_extra_after`). It does not fit `k_two`'s width 3
  multiply-add (h7-8 = 1 with h9-10 = 3). So: probable for widths 2, 6 and 7, **open for width
  3**. sgx2.xml's `WMASK` (h7-8) and `C03_H9_10` would merge into one mask for these widths.
- **Repeats and selects.** No float-class word has a repeat field, and these words set no
  select or h-bit that the one-lane form lacks.
- **Against ours, and the open question.** Our compiler's four-lane sums are class 0x01 with
  h9-11 = 7. On the tablet they cost about two words each (runs-2026-12-19/drd).
  Whether class 0x03 width 2 or 6 over three lanes issues in one is **open**: an o0 probe of
  each (mask x, xy, xyz, xyzw), and then the jellyfish's sums in that form, would settle it.

### Class 0x03 width 2: the add's operands (oracle, 2026-12-19)

**Status: oracle, 2026-12-19. Nothing here has run on the GPU.** The stock compiler's
class 0x03 word with width (h20-22) 2 is the two-source float add it uses for three-lane
and one-lane sums into internal registers, and for some pair-destination sums to o or pa.
Shaders and fieldmap manifests are in the spec-side workspace (`c03w2-*`
manifests); every manifest below ran with no `warn:`. All fields are **oracle**; hardware
has not probed this form.

**The form.** `destination = A + C`: two sources, no product. A is a four-lane run in a
general bank; C is an internal register (i0-i3) with its own swizzle. The fields that in
width 3 and 6 are B's (l28-29 register, l18-21 and h2 swizzle, h14 abs) are fixed in every
width-2 word seen: l28-29 = 0, l18-21 = 7, h2 = 1, h14 = 0. Width 2 therefore reads the
addend side of the multiply-add unit, not the multiplier. In every width-2 word seen (the
corpus and all probes here), l11 = 0, l18-21 = 7, l28-29 = 0, h2 = 1, h12-13 = 0, h14 = 0,
h15 = h16 = h23 = 1, h24-26 = 0; h20-22 = 2 and h27-31 = 3 are the width and class.

| field | bits | meaning | status |
|---|---|---|---|
| A pair | l0-5 | pair number of A's four-lane run (lanes x,y from the pair, z,w from the next pair, as the dot's A); internal i0-i3 are pairs 60-63 | **confirmed** l1-2 (`an[1..2] at l1-l2` over pairs 8, 10, 12, 14); l0, l3-5 **probable** from the corpus (pairs 0-3, 60-62) |
| A bank | l30-31 | 0 r/internal, 1 constant, 2 pa, 3 sa | **probable**: 0, 2, 3 in the probes; 1 only in corpus words (probably the constant bank, as width 6) |
| A swizzle | l6-10 | five-bit lane/pattern code; identity 4 for a varying/pa run (the uniform example uses 5) | **confirmed** (`swz[0..4] at l6-l10` over 12 codes: 4, 8-14, 16-19); l11 is a sixth bit, never set (**open**) |
| C register | l12-13 | internal register: 0 i0, 1 i1, 2 i2 (3 never seen) | **probable** (`creg[0] at l12` over 0, 1; l13 from corpus words with 2) |
| C swizzle | l14-17 | four-bit lane/pattern code; identity 4, .yzx 12, .zxy 10 | **probable** (three values; the fieldmap changes l15-l17, l16 inverted because the three codes' bits 1 and 2 are complementary; the full code table is open) |
| destination pair | l22-27 | pair number; internal i0-i3 are pairs 60-63 | **confirmed** l23-24 (`dst[1..2] at l23-l24` over o pairs 0, 2, 4, 6); l22, l25-27 **probable** from corpus internal pairs 60-62 |
| destination bank | h0-1 | 0 r/internal, 1 o, 2 pa | **probable** (0, 1, 2 seen; 3 never; no fieldmap run isolates it) |
| abs A | h5 | A's absolute value | **confirmed** (`mod[0] at h5`) |
| neg A | h6 | negates A | **confirmed** (`mod[2] at h6`) |
| abs C | h3 | C's absolute value | **confirmed** (`mod[1] at h3`) |
| neg C | h4 | negates C | **probable**: never set in our probes; set in two floor-shader words in the corpus; matches width 3's neg-C bit |
| lane mask | h7-10 | h7 x, h8 y, h9 z, h10 w | **probable** for x (1), xy (3), xyz (7); h10 never set in any word seen (**open**) |
| read-later | h11 | 1 when a later word reads the internal result, 0 when writing a direct output pair | **probable** (all internal probes 1, all o/pa probes 0; matches width 6) |
| constant-bank flag | h17 | set on 7 of the 11 corpus words whose A bank is 1, 0 on every other bank | **probable** (as width 6); h18-19 = 0 |

**How the fields were established.** One thing at a time:

- A swizzle: `(a.<perm> + b) * 2.0` with two vec3 varyings (12 permutations; five words,
  word 2) -- only l6-10 moves, over 12 values.
- A pair: vertex shaders r7-r10 (`sel2v.glsl`, 21 words, word 11) whose pa-pair source is
  8, 10, 12, 14 -- only l1-2 moves.
- C register: mixed vec2/vec3 sum shaders `x1`, `x2` (six words, word 3) -- only l12 moves
  (0 against 1).
- C swizzle: `(u + b.<perm>) * 2.0` with a vec3 uniform and varying (five words, word 2) --
  `.yzx` gives l14-17 = 12, `.zxy` 10, identity 4.
- Modifiers: `(u + b) * 2.0` with abs/neg on u (A) or b (C) (five words, word 2) -- h5 =
  abs A, h6 = neg A, h3 = abs C.
- Destination pair: four vertex shaders summing two computed vec4s into gl_Position or a
  varying (nine words, word 5) -- o pairs 0, 2, 4, 6.
- Non-internal destinations: a fragment scalar sum (`float t = a + b; float s = c + d;
  gl_FragColor = vec4(t + s, 0.0, 0.0, 1.0)`) is a width-2 word with destination bank 2
  (pa pair 0) and mask 1; the vertex vec4 sums above write bank 1 (o); corpus words also
  write bank 0 r pair 0 (`regwin/sw48/v7/scal40.txt`, `spill/...`). So a sum with a
  non-internal destination takes the same form.

**The lane mask, vec2/vec3/vec4.** The h7-10 lane-mask reading holds for x (1), xy (3) and
xyz (7): a scalar chain gives mask 1, a vec2 vertex sum gives mask 3, and vec3 sums give
mask 7; the corpus has 1652 words at mask 1, 356 at 3 and 59 at 7. No width-2 word with
h10 set, mask 8 or mask 15 was produced in the corpus or in any vec4 shader tried (vec4
sums compile to two class 0x01 words, or a mask-3 width-2 word plus a class 0x01 word, as
in the vertex `gl_Position = (p+q)+(r+s)`). So the mask is **probable for x, xy and xyz**
and **open for w/xyzw**. The fieldmap run `c03w2-mask` (mask 1 against 7) shows h8 and h9
following the mask, but it also changes the swizzle codes and h11, so it does not pin the
mask alone.

**Two hand-encodable examples.** Both write xyz of i0 (pair 60, bank 0) with identity
swizzles, mask 7 and h11 = 1 (a later word reads the result; clear h11 if the add writes a
direct o/pa pair). They use the common high word `18a18b84`: h0-1 = 0 (r/internal;
probable), h2 = 1, h3-h6 = 0, h7-10 = 7 (xyz; probable, h10 open), h11 = 1 (probable),
h12-13 = 0, h14 = 0, h15 = h16 = 1, h17-19 = 0, h20-22 = 2 (width), h23 = 1, h24-26 = 0,
h27-31 = 3 (class).

- **i0.xyz = i0.xyz + i1.xyz** is `0f1d113c 18a18b84` (a compiled word, m3 word 5). Low
  word: l0-5 = 0x3c (A pair 60, i0; l1-2 confirmed, the rest probable), l6-10 = 4 (A
  identity; confirmed), l11 = 0, l12-13 = 1 (C = i1; l12 confirmed), l14-17 = 4 (C
  identity; probable), l18-21 = 7 (fixed), l22-27 = 0x3c (destination pair 60, i0; l23-24
  confirmed), l28-29 = 0 (fixed), l30-31 = 0 (A bank 0, r/internal; probable).
- **i0.xyz = pa-run.xyz + i1.xyz** with A from pa pair 2 is `8f1d1102 18a18b84`
  (hand-built from the confirmed fields). Low word: l0-5 = 2 (A pair 2), l6-10 = 4
  (identity), l11 = 0, l12-13 = 1 (C = i1), l14-17 = 4 (identity), l18-21 = 7, l22-27 =
  0x3c (destination i0), l28-29 = 0, l30-31 = 2 (A bank 2 = pa). With the same pair in the
  r bank (l30-31 = 0) the low word is `0f1d1102`. The same high word applies.

**What is open.** h10/mask 15, C register 3, the full lane table of the five-bit A and
four-bit C pattern codes, the meaning of A swizzle code 5 on the uniform examples, the
exact neg-C bit h4 in a width-2 add, and why the compiler emits width 2 for some vec3 and
scalar sums and class 0x01 for vec2/vec4 sums.

### Class 0x03 width 6: the multiply's operands (oracle, 2026-12-19)

**Status: oracle, 2026-12-19. Nothing here has run on the GPU.** The stock compiler's
class 0x03 word with width (h20-22) 6 is the two-source float multiply it uses for
products into internal registers and for some pair-destination products (including the
one-lane multiply after `flog2` in `pow`). Shaders and fieldmap manifests are in the lab
workspace the spec-side workspace (`c03w6-*` manifests); every manifest below ran with no
`warn:`. All fields are **oracle**; hardware has not probed this form.

**The form.** `destination = A * B`, with no addend or C operand. In every width-6 word
seen (694 words across the corpus and these probes): l11 = 0, l12-13 = 0, l14-17 = 6,
h3 = h4 = h24-26 = 0; h15 = h16 = 1, and h23 = 1 except in the two words of programs
with texture waits (the skipinv habit). l14-17 = 6 is a constant of this form, meaning
open. h22 is part of the width code here (width 6 = h20 0, h21 1, h22 1), not a C swizzle
bit.

| field | bits | meaning | status |
|---|---|---|---|
| A pair | l0-5 | pair number of A's four-lane run; internal i0-i3 are pairs 60-63 | **confirmed** l1-3 (`p[1..3] at l1-l3` over pairs 2,4,6,8); l0, l4, l5 probable from the corpus (pairs 0-12, 60-62) |
| A bank | l30-31 | 0 r/internal, 1 constant, 2 pa, 3 sa | **confirmed** (`b[0..1] at l30-l31` over 0-3) |
| A swizzle | l6-10 | five-bit lane/pattern code; bit 4 at l10 | **confirmed** l6-9 (`s[0..3] at l6-l9` over codes 0,1,4,5,7,10,11); l10 **probable** (code 20 seen in corpus) |
| B selector | l28-29 | internal register: 0 i0, 1 i1, 2 i2 (3 never seen) | **probable** l28 (`b[0..0] at l28-l28` over 0,1; h11 moved with it); l29 probable from corpus words with selector 2 |
| B swizzle | l18-21, h2 | five-bit lane/pattern code; bit 4 at h2 | **confirmed** (`s[0..3] at l18-l21`, `s[4..4] at h2-h2` over codes 4,5,7,10,12,19) |
| destination pair | l22-27 | pair number; internal i0-i3 are pairs 60-63 | **confirmed** l23-25 (`d[1..3] at l23-l25` over o pairs 2,4,6,8,12); l22, l26, l27 probable from corpus internal pairs 60-62 |
| destination bank | h0-1 | 0 r/internal, 1 o, 2 pa | **probable** (`b[0..1] at h0-h1` over 0,1,2; three values is the most seen) |
| abs A | h5 | A's absolute value | **confirmed** (`m[0] at h5`) |
| abs B | h14 | B's absolute value | **confirmed** (`m[1] at h14`) |
| negate product | h6 | negates A*B (negating either factor sets it) | **confirmed** (`m[2] at h6` for negated A; B negated also sets it in corpus) |
| lane mask | h7-10 | h7 x, h8 y, h9 z, h10 w | **confirmed** h7-9 (`m[0..2] at h7-h9` over masks 1,2,3,7); h10 never set in any word seen (**open**) |
| read-later | h11 | set when a later word reads the result | **probable** (set on internal results, clear on direct output pairs; in the B-selector run it moved with the selector) |
| constant-bank flag | h17 | set on words whose A bank is 1 (constant) | **probable** (corpus; l30-31 = 1 always has h17 = 1, other banks have 0) |

**How the fields were established.** The shader families varied one thing at a time:
vertex `gl_Position = (a+b)*c` with `c.<perm>` or broadcasts (A swizzle), with more live
attributes (A pair), and with uniform/constant/internal operands (A bank); vertex
`(a+b).<perm>*c` and `t0.<perm>*t1` with `t0 = a+b`, `t1 = c+d` (B swizzle); fragment
`v.xyz * pow(v.w, 2.0)` with `abs`/`-` on either factor (modifiers); vertex shaders
writing `v = (a+b)*c` to varying vec4s in different output positions (destination pair);
and fragment/vertex shaders producing x, y, xy and xyz products (mask). A is a run with a
bank and a five-bit pattern code; B has no bank field and is always an internal register
i0-i3. Observed A codes include 0, 1 (broadcast x, y), 4 (identity), 5, 7, 10, 11, 13 and
20; observed B codes include 0, 1, 2 (broadcast x, y, z), 4 (identity), 5, 7, 10, 12, 13
and 19. Codes 0-3 broadcast a lane and 4 is identity; the others are lane selects or
permutations (the same five-bit pattern code family as width 3).

**The lane mask, vec2/vec3/vec4.** The h7-10 lane-mask reading holds for x (1), y (2),
xy (3) and xyz (7): fieldmap prints `m[0..2] at h7-h9` over those four values. No
width-6 word with h10 set, mask 8 or mask 15 was produced in any corpus or probe shader.
For a vec4 product the compiler either uses one class 0x01 word (e.g.
`v * pow(v.w, 2.0)`) or splits the product into two pair-destination width-6 words with
mask 3 each (e.g. `gl_Position = (a+b)*c`). So the mask reading is **confirmed for x, xy
and xyz** (and single-lane y), and **open for w/xyzw**.

**Non-internal destinations.** A width-6 product takes any destination bank seen:
internal or r temporary (bank 0; pairs 60-63 are i0-i3 and pair 0 is an ordinary r
temporary, as in the projected-texture coordinate word), o (bank 1, e.g. gl_Position
pairs 0 and 1 and varying outputs), and pa (bank 2, e.g. a vec2 pow product written to
pa pair 0).

**Two hand-encodable examples.** Both use the common high word and write xyz of i0
(pair 60, bank 0); h11 is set assuming a later word reads the result (clear it if the
product goes straight to an output pair).

- **i0.xyz = i0.xyz * i1.xyz** is `1f11813c 18e18b80`. Low word: l0-5 = 0x3c (A pair
  60, i0; bits 1-3 confirmed, 0/4/5 probable), l6-10 = 4 (A identity swizzle; l6-9
  confirmed), l11 = 0, l12-13 = 0, l14-17 = 6 (constant), l18-21 = 4 (B identity
  swizzle, confirmed), l22-27 = 0x3c (destination pair 60, i0; l23-25 confirmed),
  l28-29 = 1 (B = i1; probable), l30-31 = 0 (A bank 0, internal/r; confirmed). High word:
  h0-1 = 0 (destination bank 0, internal; probable), h2 = 0 (B swizzle bit 4), h3-h6 = 0
  (no modifiers), h7-10 = 0x7 (xyz mask; h7-9 confirmed, h10 open), h11 = 1 (probable),
  h12-13 = 0, h14 = 0, h15 = h16 = 1, h17 = 0, h18-19 = 0, h20-22 = 6 (width, confirmed),
  h23 = 1, h24-26 = 0, h27-31 = 3 (class).
- **i0.xyz = pa-run.xyz * i0.xyz** (a run from pa pair 0) is `8f118100 18e18b80`. Low
  word: l0-5 = 0 (A pair 0; l1-3 confirmed), l6-10 = 4 (identity), l11 = 0, l12-13 = 0,
  l14-17 = 6, l18-21 = 4 (B identity), l22-27 = 0x3c (destination i0), l28-29 = 0 (B =
  i0; probable), l30-31 = 2 (A bank 2 = pa; confirmed). High word is the same
  0x18e18b80 as above (xyz mask, internal destination, width 6, class 3).

The one-lane multiply after `flog2` in `pow` is the same form: in the jellyfish fragment
the multiply by the constant 2.0 has A in bank 1 (constant, with h17 set) with swizzle 0
(broadcast x), B in i0 with swizzle 0, destination i0 and mask 1 (x). What is still open:
h10/xyzw, B selector 3 (i3), the meaning of the constant l14-17 = 6, the role of h17, a
direct fieldmap for l22/l26/l27, and the full lane table of the five-bit pattern codes.

### Class 0x03 widths 2 and 6 on the tablet (C 2026-12-19, hardware)

sm_jelly at 2048x1536 (runs-2026-12-19/jg2 res-f, `jg2` a5) with its color sums in
the internal registers (`SGX_COMPILER_DEBUG2=iregskeep`), then with its sum of the texel as a width-2
word and the multiply by the color map as a width-6 word, over xyz (`iregskeep,c03four`):

| form | words | 3D ms | center pixel |
|---|---|---|---|
| pair words (default) | 17 | 43.35 | 60,28,24,186 |
| class 0x01 four-lane, three words | 18 | 49.98 | 60,28,24,186 |
| widths 2 and 6, and one class 0x01 four-lane | 19 | 51.10 | **10,28,78,186** |

The corner and quarter pixels (the background, no dependent read) matched; the center, where
the jellyfish is drawn, came out wrong. The words were `fadd4 r122, r4.p29, i0.p4`, `fmul4
r120, pa12.p29, i1.p4`, each with h9_10 = 1 (xyz). Code 29 on
A (our reading: z y x w) and the destination's lanes are the first suspects; the decode here
is the reference compiler's words alone, so some field reading is wrong. Neither form is one
word's cost: the class 0x01 four-lane word is about 1.8 ms past its word (1.3 ms), and the
class 0x03 words about as much. **Open:** which field is misread; an o0 probe of one fadd4
and one fmul4 with distinct lane values would settle it.

### 0x1c, texture reads in a vertex program (oracle, 2026-12-19)

**Status: spec side, 2026-12-19. Nothing here has run on the GPU.** The question:
how the stock compiler encodes a texture read in a vertex program, and what it
needs that the fragment read does not. All facts are the stock compiler's output
on the PC (**oracle**): our own GLSL ES 1.00 vertex shaders in
the spec-side workspace (`explore.glsl`, `lit.glsl`, `coord.glsl`,
`coord2.glsl`, `coord3.glsl`, `lodpair.glsl`, `lodpair2.glsl`, `lodunif.glsl`,
`matrix.glsl`, `two.glsl`, `samestate.glsl`, `lodcalc.glsl`, `bank5.glsl`,
`swap.glsl`, `bias.glsl`; outputs in the `*out` folders beside them), compared
with fragment shaders in the same folder and the spec-side workspace. The manifests
`vtex-coord`, `vtex-lodsrc` and `vtex-lodbank` are in `tools/usse2/manifests/`
with OUTDIR the spec-side workspace; all three print no `warn:` line.

**The instruction.** Every vertex texture read is one class-0x1c `smp` word.
`texture2D(s, coord)` and `texture2DLod(s, coord, lod)` compile to the same main
word; a plain `texture2D` in the vertex stage is lowered to the explicit-LOD
form. The base 2D read for `gl_Position = p; o0 = texture2DLod(s, q.xy, 0.0)` is
`f0008005 e080c684`: class 0x1c, coordinate pair 2 in pa, texture state sa pair
0, LOD source sa pair 5, destination pa pair 0, dim 1 (2D), lod mode 2, mask
0xc and skipinv set. The fields sit where the fragment word's fields sit:

- **coordinate**: src0, pair number l14-20 with bank h2 and extension h18. In
  every 2D vertex word here it is the pa bank (h2 = 1, h18 = 0) and the number
  counts register pairs. `vtex-coord` over four 4-word frames with the sample
  first or last and q.xy or q.zw moves the pair through 0, 1, 2 and 3 and prints
  `coord[0..1] at l14-l15` (**confirmed** over four values; the upper bits
  l16-20 were not reached).
- **LOD source**: src2, pair number l0-6 with bank l28-29 and extension h16.
  Every vertex read has lod mode 2, so this source is always live; the unused
  `#0` pattern of a fragment lod-0 read does not appear (h16 = 0 in every vertex
  word). `vtex-lodsrc` over five 4-word frames whose LOD is an attribute pair
  moves the pair through 1, 2, 3, 4 and 5 and prints `lod[0..2] at l0-l2`
  (**confirmed**; h7 is a confounder from one word's destination bank).
  `vtex-lodbank` holds the pair at 5 and compares an attribute (pa) with a
  literal (sa); it prints `bank[0..0] at l28-l28` over two values (**probable**;
  the high bank bit l29 is 1 in both). A computed LOD (`q.x * r.x`) names the r
  bank at number 124 (the internal register i0/r124) in the word.
- **texture state**: src1, pair number l7-13 with bank l30-31 and extension
  h17. It is the sa (constant) bank in every vertex word (l30-31 = 3, h17 = 0),
  and it holds a **relative** pair: 0 for the first distinct sampler, 2 for the
  second and 4 for the third (one-, two- and three-sampler shaders). It is not
  the sampler number and not the absolute state address; the driver rewrites it
  (state paragraph below). **probable** from the words; the field position is
  the fragment section's, and the three-read program changes the coordinate and
  destination with the state pair, so no clean fieldmap run isolates it.
- **destination**: l21-27 with bank h7 (1 = pa, 0 = r). It is pair 0 in the
  simple 4-word read and pairs 4 and 8 in multi-read frames; the ordinary word
  has h7 = 1, and the LOD-from-p.z shape (`vl2_1`) has h7 = 0 with pair 0. The
  pair numbers are the compiler's pair numbers (the hardware section's note that
  the core reads DN as a register number applies to the vertex word too).
  **probable** from the words.
- **lod mode**: h8-9 = 2 (explicit replace) and skipinv h23 = 1 in every vertex
  read compiled; lod modes 0, 1 and 3 never appear. The vertex
  `texture2D(s, coord, bias)` overload does not compile ("no matching overloaded
  function"), so a vertex bias read has no compiler form. **confirmed** (all
  vertex shaders; the overload error).
- **mask** h12-15 = 0xc in every single-read vertex word, whether the texel
  goes only to a varying or to gl_Position, or is used in a float add. The
  fragment compiler writes 0 for an output-only read and 0xc for an arithmetic
  use; the vertex compiler always writes 0xc. **probable** that this is the
  same field, the vertex compiler treating the texel as a general-register value
  because the output is a class-0x07 move rather than a pack.
- **drc** h0 is 0 on a first read and 1 on a dependent or second read; see the
  wait paragraph. h1, h4-6 and h19-22 are 0 in every ordinary vertex word;
  h19-22 is 4 only on the merged same-sampler read below. **probable**.

**The LOD value never reaches the word.** Thirteen literal LOD values (0, 0.25,
0.5, 1, 2, 4, 8, 16, and 0.75, 1.5, 3, 3.25, 5) and a single uniform component
all give the same main smp word; only the words outside the main program change.
For a uniform, the list C constant record names the component and slot. For a
literal, the compiler either emits a one-word secondary update program (a
class-0x07 move whose destination slot tracks the LOD source pair and whose
source bits change with the literal) or adds a list C kind-1 constant record.
The smp word only names the LOD source pair and bank. **confirmed** for the main
word being unchanged over the literal sweep; the encoding of the literal in the
secondary word and the split between the two literal routes are **open**.

**One, two and three samplers; where the state words come from.** The sampler
name never reaches the word: reading `s` or `t` alone gives byte-identical
programs, and swapping `s` and `t` in a two-sampler shader leaves the main
program and the USP byte-identical. What changes with the number of distinct
samplers is the state pair and the constant-slot numbering:

- the first distinct sampler's smp word names sa pair 0, the second pair 2 and
  the third pair 4. The fragment two-sampler words (`smpc_two2`) name pairs 0
  and 2 as well, so the earlier note that a second sampler's read also names
  sa0 is corrected here: a second *distinct* sampler gets pair 2; only a second
  read of the same sampler reuses pair 0;
- the uniform table (USP list C) shifts every uniform's slot by four per
  distinct sampler: vertex base 10 has slot 0 without a sampler, 4 with one and
  8 with two (fragment base 9 has 1, 5 and 9). The compiler's own SA operands
  name pairs from 5 (sa10-11) upward regardless of the shift: the first
  uniform's pair is 5, a second uniform's first pair is 7, and the literal LOD
  constant after them is at the next free pair (7 with one uniform, 9 with
  two). So the list C slot is four higher per sampler than the SA the
  instructions name (**probable**; one- and two-sampler vertex and fragment
  shaders agree);
- the four state words are not emitted by the compiler. They are draw-time
  constants in the sa bank: the driver supplies them and patches the smp state
  operand to the pair it uses (the pixel capture's choice was pair 5, sa10-13,
  when no other constant occupied it). In a vertex program the LOD source is
  always live; when it is a constant (a literal or uniform LOD, pair 5 for the
  simplest read), the driver must put the state words at a free pair after the
  program's constants (or move the LOD constant) and patch the operand; the
  compiler's four-slot shift per sampler is its reservation in the constant
  numbering, not a state write. The vertex secondary update program emits only
  the literal-LOD move; it does not write the state words;
- two reads of the *same* sampler in a vertex program are merged into one smp
  word with mask h12-15 = 0xd and h19-22 = 4 (h21 set), bracketed by two smlsi
  (class 0x1f) words and followed by one `wdf`; the fragment compiler emits two
  separate smp words for the same pair. The meaning of 0xd, h21 and the smlsi
  pair is **open** (the fragment corpus never sets h21).

**Wait and dependency handling.** Every vertex smp word with a use is followed
by a `wdf` (class 0x1f; `f9200000` for drc 0 and `f9200001` for drc 1) before
the texel is consumed; the texel then reaches the output by a class-0x07 move
when it is the whole varying, or by the float instruction that writes the
output when it is used arithmetically. The drc bit h0 of the read matches the
wait's drc field (l0-2).
Two reads with independent coordinates share one wait with drc 0 (the two-read
vertex shader and its fragment counterpart). A chain whose coordinate is the
previous read's texel waits between the reads: first read (drc 0), its wait,
second read (drc 1, coordinate pair 0), its wait drc 1. Two reads of different
samplers that reuse one coordinate, or write the second result to r, get drc 1
on the second read and separate waits. The vertex wait's h19 is 0 in every
word, even when the texel feeds a float add (mask 0xc); the fragment compiler
sets h19 (`f9200800`) on an arithmetic use. The hardware section above records
that the wait's float bit does nothing in the dependent-read probe, so the
vertex difference may be harmless, but the compiler's words differ.
**confirmed** from the words; the drc field's position is the fragment run's
(our two-read chain fieldmap is confounded by the coordinate and state pairs).

**Uniform coordinate.** `texture2DLod(s, u.xy, 0.0)` with a uniform coordinate
puts the smp word in the secondary update program (three secondary words: a
class-0x07 move, the smp and a `wdf`) with its operands in the pa bank
(coordinate pa pair 5, state pa pair 0, LOD source pa pair 6, destination pa
pair 10), while the main program has only the output moves. This is the same
anomaly the fragment uniform-coordinate section records; how the secondary
window numbers its registers is still **open**.

**Against the fragment read.** The vertex read uses the same class, field
positions, pair numbering and wait machinery as the fragment dependent read.
The differences are: (1) every vertex read is the explicit-LOD form (lod mode 2
with a live LOD source; plain `texture2D` is lowered to it), while the fragment
plain dependent read is lod mode 0 with the unused source; (2) the vertex bias
form does not compile; (3) the vertex mask is always 0xc (the fragment compiler
writes 0 for output-only and 0xc for arithmetic use); (4) the vertex wait's h19
stays 0 (the fragment compiler sets it on a float use); (5) two same-sampler
reads are merged into one smp word with mask 0xd and h21, while the fragment
emits two words; and (6) when the LOD is a literal or uniform, the vertex
constant window carries the LOD source, so the driver must place the four
texture-state words at a free SA pair and patch the state operand, whereas in
the fragment dependent read with no other constant the stock capture put them
at pair 5 (sa10-13). The two-sampler state-pair allocation (0 and 2) and the
list C four-slot shift are the same in both stages.

## Newer compilers (1.17)

The tablet's compiler for this core is rev 115 of the 1.9 driver. TI ships a newer
one for the AM57x, which has the same SGX544: driver 1.17, a glibc armhf build
(its GLSL front end, compiler and services libraries). It runs on the PC under
`qemu-arm` with a Debian armhf sysroot, through `usse2c`: `tools/usse2/build.sh
--glibc SYSROOT` links it against the sysroot's own libc with a small Thumb
`_start` of ours, because the rootfs carries no startup objects. Its entry points
are the same four the harness uses, and the front end still hands its program to the
same compiler entry point, so the hook that reaches the finished
words is unchanged. Everything below is `oracle`.

- **Words against 1.9: the same for simple shaders.** The whole vector corpus
  (134 shaders: moves, swizzles, write masks, constants, float ALU) and `mad` give
  **byte-identical** main and secondary programs, word for word and class for
  class; so do the nine fragment-corpus shaders (`mv_a`-`mv_d` among them). 113
  of the 134 match. The 21 that differ are all control flow, loops, integer
  arithmetic and temporary stores: `vif`, `vif_else`, `fif`, `vloop_n`, `vloop_f`,
  `vloop_k`, `floop_n`, `f_addx_l`, the seven `vi_i*` shaders, `vld_tmp`,
  `vld_tmp1`, `vldst_tmp`, `vld_ka1`, `vst_tmp`, `fst_tmp`, `vst_f`. There the
  program is often one or two words shorter or longer, and the secondary-update
  program differs in length too (four words against five for the temporary-store
  cases): the newer compiler schedules differently rather than encoding differently.
  **confirmed**: the same shader sources compiled by both and compared section by
  section.
- **No core or revision selector in the options.** The harness passes the same
  Uniflex/usc option blocks to both compilers (the 0x328-byte block for the listing
  compiler, the 0xac-byte initialization block), and the field that could pick a
  core is not exercised by either. The single-word shaders agreeing exactly, which
  include the multiply-add and vector-move encodings, says the 1.17 compiler emits
  for the same core as 1.9 when the shader is simple enough for the schedule not to
  matter. **probable** — no option was found either way; this rests on the outputs.
- **Extensions: the same list is still rejected.** The extension-test shaders give
  the same answer under 1.17 as under 1.9: `GL_OES_standard_derivatives`,
  `GL_EXT_shader_texture_lod`, `GL_OES_EGL_image_external`,
  `GL_EXT_draw_buffers` (with a plain body), `GL_EXT_shader_framebuffer_fetch`
  (with a plain body), `GL_IMG_texture_stream2` and `GL_EXT_frag_depth` are
  accepted by name; `GL_IMG_draw_buffers`, `GL_EXT_uniform_buffer_object`,
  `GL_EXT_shader_framebuffer_fetch` on a vertex shader, `#version 300`/`310` and
  the rest of the rejected list are still rejected with the same first error.
  **confirmed**: every name in the test compiled or failed the same way.
- **One color output.** `gl_FragData` is still an array of size one:
  `gl_FragData[1] = a`, `[0]+[1]` and `[0..3]` all fail with "Array index '1' out
  of bounds. Array size is 1", and `gl_FragData[0] = a` gives the same one class
  0x08 word as `gl_FragColor = a` — one color output, no extra pack or emit word,
  no second program. **confirmed**: the same three shapes as under 1.9.
  (Superseded 2026-12-23: the size of one is the harness passing `gl_MaxDrawBuffers` = 1;
  with more, 1.17 emits every output. See "A third compiler (1.10, the S4)" below.)
- **Framebuffer fetch does not reach the words.** `GL_EXT_shader_framebuffer_fetch`
  is accepted and `gl_LastFragData` is declared as one array of vec4, but only on
  the right side: `gl_FragColor = gl_LastFragData[0]` and
  `gl_FragColor = gl_LastFragData[0] + a` compile, `gl_LastFragData[0] = ...`
  fails with "'assign' : l-value required", and index 1 is out of bounds. The
  result is not a fetch instruction: `a` alone is one class 0x08 word (move), the
  same shader with `gl_LastFragData[0]` has two words, and with
  `gl_LastFragData[0] + a` four — classes 0x1f, 0x08, 0x01, 0x08 against 0x08
  alone (0x1f is the special class; 0x08 the conversion/pack class the color
  output always is). So the value
  reads as an ordinary varying-like input and the compiler does not mark the
  shader as wanting the previous fragment, or this build has no framebuffer for it.
  **probable** — the words are clear; what the 0x1f word means is not decoded.
- **Running it.** After each compiled shader the process dies with SIGSEGV (a
  write to address 3) in the harness's own code, after the output files are
  complete, so the harness is run with one shader per process.

## A third compiler (1.10, the S4) and more than one color output

**All oracle, 2026-12-23.** The GT-I9500 phone (SGX544MP3, the same rev 115 core three
times) ships the 1.10 driver in its stock Android system image. Its compiler libraries
are ARM builds like the tablet's and load in the tablet's 1.9 sysroot unchanged, so
`usse2c` runs them as it runs 1.9 (the libraries are only swapped).

### What is the same as 1.9

- The extension table: the libraries hold the same extension names, and the same ones
  pass `require`. One more passes than "Shader extensions" lists, under 1.9 as well:
  **`GL_IMG_uniform_buffer_object`** (that page tried the `EXT_` spelling).
  `GL_OES_texture_3D` and `GL_OES_standard_noise` are named in both libraries but fail
  `require` with "not supported" under both. `GL_EXT_draw_buffers`,
  `GL_EXT_shader_framebuffer_fetch` and `GL_EXT_frag_depth` fail by name, as under 1.9
  (1.17 accepts the last three). `#version 300 es` fails with "GLSL Version 300 not
  supported", `#version 110`/`120` likewise; an `out` variable in a 1.00 shader fails with
  "requires language version 130". **confirmed**: each case compiled under both.
- The UniFlex opcode list (`usse2c -l`): the same 142 entries. **confirmed**.
- The words: 526 of the 550 c1-c3 programs are identical. The 24 that differ are
  sin/cos, loops, function calls, a few integer-constant and compare shaders; there the
  program is a word or a few longer or shorter, a scheduling difference as with 1.17.
  **confirmed**: whole corpus, section by section.

### gl_FragData's size comes from the caller, not the compiler

**This corrects "One color output" below and the 1.17 note above.** The GLSL
initialization block's word at byte **0x6c** is `gl_MaxDrawBuffers`. `usse2c` has always
passed 1 there (the value the tablet's GLES2 driver passes), and that, not the compiler,
is why `gl_FragData` was an array of one under 1.9, 1.10 and 1.17. With 4 there,
`gl_FragData[1]`..`[3]` compile under all three; with 8, `[7]` compiles; "Array index '7'
out of bounds. Array size is 4" with 4. With 0, `gl_FragData` is no longer an array; a
negative value leaves it undeclared. Sweeping every bit of every other word of the block
changes nothing about outputs. **confirmed**: one-bit sweep of the whole 0xac-byte block,
then the bounds error followed through 4, 8, 9, 16 and 17.

`#extension GL_EXT_draw_buffers` is still refused by name; the array needs no extension.
The S4's GLES2 driver does not list `GL_EXT_draw_buffers` either.

### How the outputs leave the GLSL compiler

The GLSL front end turns `gl_FragData[i] = v` into one UniFlex MOV whose destination is a
fragment-output register numbered **i** (`usse2c -d`: destination number = i, the same
register type as `gl_FragColor`'s). It does this identically under 1.9 and 1.10.
A dynamic index (`gl_FragData[n]`) becomes an indexed write, and the header span below
then covers all eight outputs.
Rewriting the destination number (`usse2c -D`) shows libusc's own numbering: **0-7 are
color outputs, 8 is depth** (one lane, see below), 9 is a further one-lane output, 10
and above fail to compile. **confirmed** for the numbering (rewrite); what 9 is is open.

Under 1.9 and 1.10, given a larger `gl_MaxDrawBuffers`, a multi-output shader compiles
and keeps only `gl_FragData[0]`: the same single pack word as `gl_FragColor`. Under 1.17
every written output is kept, unpacked in its own registers (below), and the 1.10
library can emit the same unpacked words, so the encoding below is not version-specific.
**confirmed**: the outputs each compiler keeps for twelve shaders, and the words for
o1-o7 and o1+o2+o3 compared between 1.10 and 1.17.

### The unpacked outputs: two moves per output, output i in pairs 2i and 2i+1

Unpacked, each written output is **two class 0x08 moves**, both with write mask
x,y (h2-h5 = 0b0011). The first writes the output's x,y and the second its z,w:

- **destination pair, l22-l25 = 2i + half.** Output i lands in register pairs 2i and
  2i+1, i.e. four 32-bit registers 4i..4i+3: one 32-bit register per channel, not a
  packed color. `mf_pair` (outputs 1-7, both words, label pair = 2i + half; 1.10 forced
  and 1.17 alike) prints `pair: 14 variants, 14 distinct values, class 0x08`,
  `pair[0..3] at l22-l25`, and `out[0..2] at l23-l25` over the seven first words
  (`mf_out`, 7 distinct). **confirmed** for l22-l25. l26-l27 would carry outputs 8 and
  up, which are not color outputs, so the field's top is **probable** (the float
  classes' destination field is l22-27).
- **the half also moves l1 and l17.** The second word sets l1 (the source's z,w pair, as
  in the pack's source fields) and l17 (lane 1's select, y to w). Two values only, so
  **probable**.
- The destination bank h0-1 is 0 for some of these moves and 2 for others, and the same
  output gets either depending on the program (output 1 uses 2 alone and beside output
  0, 0 among outputs 0-3). **unconfirmed**: no rule found.
- A program with more than one output, or with output 0 unpacked, also ends with one
  class 0x0a word whose h12-15 differs from program to program; a single output 1-7 has
  none. **unconfirmed**, not decoded.
- The 1.10 libusc leaves out the moves for outputs that are plain varyings when output
  0 is among them (outputs 0-3 straight from four varyings: no words at all; 1.17 emits
  eight moves) and then sets header word 0 bit 1. That reads as the varyings being
  iterated straight into the output registers. **probable**.

There is **no emit word, no second program and no per-output pack** in the pixel program:
the outputs are just consecutive registers. Getting them to more than one surface is the
end-of-tile program's job (EMITPIX, STATE.md) and the driver's; the compiler only lays
them out.

### What the result header says

libusc's result block (`hdr` lines) changes with the outputs in three places:

| hdr word | what | values seen |
|---|---|---|
| 0 (byte 0x00), flags | 0x40 for color; **bit 3** set for a depth output; bit 1 see above | 0x40, 0x42, 0x48, 0x52 |
| 7 (byte 0x1c) | output register span: **4 × (highest output index + 1)** unpacked; 2 for the packed single color; 1 for depth alone; 32 (all eight) with a dynamic index | 2, 4, 8, 12 ... 32 |
| 10 (byte 0x28) | **number of outputs written** | 1, 2, 3, 4 |

**confirmed** for words 7 and 10: twelve shaders with outputs {0}, {0,1}, {0,1,2},
{0-3}, {0,3}, {1}, {3}, {1,2,3}, swapped sources, arithmetic sources, a dynamic index and
highp, each value as stated, identical under 1.10 (forced) and 1.17; o1-o7 alone give
word 7 = 8, 12 ... 32. Word 0's bits **probable** (few cases each).

### Framebuffer fetch and depth

`GL_EXT_shader_framebuffer_fetch` and `GL_EXT_frag_depth` fail by name, and
`gl_LastFragData`, `gl_FragDepth` and `gl_FragDepthEXT` are undeclared without them.
**confirmed**. libusc itself takes a depth output: a UniFlex output 8 (by rewrite)
compiles to one class 0x08 move with mask x only (h2-h5 = 0b0001) into pair 0, sets header
word 0 bit 3 and gives span 1. **probable** that this is depth (libusc's own numbering
and the one-lane mask agree; nothing has run).

Workspace (spec side): the S4 sysroot, the harness copy with `-i OFF:VALUE` (an
initialisation-block word) and the manifests `mf_pair_*`, `mf_out_*` sit beside the S4
image, outside the repository.

## Shader extensions

**All oracle, 2026-12-13.** Forty extension names and three `#version` directives were
tried, each in the smallest shader of the right stage that uses the feature (or, for the
name check alone, `gl_FragColor = a`). Everything here is the compiler's answer to our
source; nothing has run on the GPU.

### How the name check works

The compiler checks an `#extension` name against its own table **before** it parses the
body. An unknown name fails with "Extension NAME not supported" however simple the shader
is, and a known name passes even when the feature it names is missing. So "accepted" and
"reaches hardware" are two different questions, and a name in the table proves nothing by
itself. **confirmed**: the same name was tried with a trivial body and with the feature.

The directive's mode matters: `require` and `enable` both turn the extension on, `warn`
does not — with `warn`, `dFdx` still fails with "extension OES_standard_derivatives
required". **confirmed**: the same derivative shader in all three modes.

`#version 100` is accepted. `#version 300 es` and `#version 310 es` are refused with
"Syntax error, GLSL Version 300/310 not supported", before any extension is looked at.
**confirmed**: one shader per version, fragment and vertex.

### Accepted, and what each reaches

Four names are in the table. Class means h27-31 of the main program.

**GL_OES_standard_derivatives** reaches the float classes. A base fragment shader
(`gl_FragColor = a`) is one class 0x08 word; `dFdx` or `dFdy` of one component adds class
**0x01** at highp and class **0x02** at lowp, so the derivative is a float-ALU word in the
precision the shader asked for. `fwidth` adds class **0x03** as well. Four derivatives at
once pull in 0x07 and 0x0a beside 0x01. **confirmed**: six variants (one component of
`dFdx`, one of `dFdy`, `fwidth`, a whole `dFdx(a) + dFdy(a)`, four packed into
`gl_FragColor`, and the same at lowp) agree on which class carries the derivative.

**GL_EXT_shader_texture_lod** reaches class **0x1c** (the dependent-texture class) and
**0x1f**. The functions it provides carry the `_EXT` suffix: `texture2DLodEXT`,
`texture2DProjLodEXT` and `texture2DGradEXT` all compile; `texture2DLod` without the
suffix and `textureCubeLodEXT` are "no matching overloaded function". **confirmed** —
four lod/grad variants agree, and the two missing names fail on the function, not on the
extension.

**GL_OES_EGL_image_external** reaches nothing new. `samplerExternalOES` is declared and
`texture2D` on it compiles, but the words are the same as the same shader with a
`sampler2D`: an external image is an ordinary 2D texture as far as the program is
concerned. **confirmed**: the external-sampler shader and the `sampler2D` shader give
identical words, and a second external read gives the same classes again.

**GL_IMG_texture_stream2** is in the table and reaches nothing. The name is accepted, but
neither `sampler2DStreamEXT` nor `texture2DStreamEXT` exists — the first is an undeclared
identifier, the second no matching function, with a plain `sampler2D` as well. **confirmed**
— two variants, each with the type and with the function.

### Rejected

Every other name tried fails on the name: `GL_EXT_draw_buffers`,
`GL_EXT_shader_framebuffer_fetch`, `GL_EXT_frag_depth`, `GL_EXT_shadow_samplers`,
`GL_OES_texture_3D`, `GL_OES_fragment_precision_high`, `GL_EXT_gpu_shader4`,
`GL_EXT_texture_array`, `GL_OES_sample_variables`,
`GL_EXT_shader_non_constant_global_initializers`, `GL_EXT_separate_shader_objects`,
`GL_OES_texture_float`, `GL_OES_texture_half_float`, `GL_OES_texture_float_linear`,
`GL_OES_depth_texture`, `GL_EXT_occlusion_query_boolean`, `GL_EXT_texture_lo`,
`GL_EXT_texture_lod`, `GL_EXT_texture_lod_bias`, `GL_OES_texture_env_crossbar`,
`GL_OES_texture_npot`, `GL_OES_texture_mipmap_lod`, `GL_EXT_uniform_buffer_object`,
`GL_EXT_draw_instanced`, `GL_EXT_instanced_arrays`, and every `GL_IMG_*` except
`GL_IMG_texture_stream2` (`texture_stream3`, `texture_compression_pvrtc`,
`texture_compression_pvrtc2`, `shader_binary`, `program_binary`, `read_format`,
`multisampled_render_to_texture`, `user_clip_plane`, `power_preference`,
`point_parameters`, `texture_filter_minmax`,
`texture_env_enhanced_fixed_function`, `convolution`, and a made-up
`GL_IMG_draw_buffers` as a control). A name that is not an extension at all
(`GL_OES_nonsense_not_real`) fails the same way, so the check is a plain table lookup.

### One color output

**Superseded 2026-12-23** by "A third compiler (1.10, the S4) and more than one color
output" above: the array size of one is the `gl_MaxDrawBuffers` value usse2c passes in the
initialization block (byte 0x6c), not the compiler's limit, and with a larger value 1.9
compiles the extra outputs but keeps only output 0. The text below stands as a record of
what was seen with the limit at one.

`GL_EXT_draw_buffers` is rejected by name, but `gl_FragData` is declared anyway, as an
array of **one** element. `gl_FragData[0] = a` compiles to the **same words** as
`gl_FragColor = a` — one class 0x08 word — and the two program images come out
byte-identical. `gl_FragData[1]`, alone and with `[0]` and `[2]`-`[3]` beside it, fails with
"Array index '1' out of bounds. Array size is 1". So from the compiler's side the core has
**one color output**: no second pack or emit word, no second program, and no way to ask
for more. The program header was not compared across output counts, because there is no
second count to compare; the one comparison available (index 0 against `gl_FragColor`)
shows no difference in it either. **confirmed**: `gl_FragData[0]` and `gl_FragColor`
agree word for word and byte for byte, and four shaders reach `[1]` all get the same
bounds error.

`gl_LastFragData` is an undeclared identifier without
`GL_EXT_shader_framebuffer_fetch`, and that name is rejected too, so there is no route to
a framebuffer fetch from this compiler at all. **confirmed**: index 0 and index 1 both
fail as undeclared, and the extension name fails on its own.

## What USSE2 changes, so far

1. Classes 0x00-0x08 (float, vector, conversion) are re-encoded (most words don't decode
   with the SGX545 tables). Not needed by the microkernel; Mesa needs them later.
2. Branch targets are 20 bits (l0-19), not 18.
3. The bitwise classes' h12-15 is a repeat count (components - 1) without h21.
4. Loads use size 3.

Everything else seen keeps the SGX545's encoding: the special class (nop, br, lapc,
limm, wdf, smlsi), ld/st, test/testmask, the bitwise classes, imae, ima16, ima32.

### Round 2: setl, savl, str, h0, the suspend word, g21 (C 2026-12-25, hardware)

EDM-task probes of our own (the `pdsprobe` build; sgx544-a31.md has
each run, under "Event programs with several data rows" and the sections after it):

- **`setl` and `savl`**: the flow group's ops 3 and 4. `setl` (`00000280 f80000c0`, source
  l7-13) sets the link register and `savl` (`00a00000 f8000100`, destination l21-27) reads
  it, both as an **instruction index from the code base** (a call at instruction 6 saved 7;
  `setl` 24 then `lapc` went on at 24).
- **`str` has four forms** (other group op 6 with h19): h16 set, the index is the immediate
  in l0-6 and l14-20 (l28-29 = 2); h16 clear, it is the value of the register in the src2
  slot (l0-6, bank l28-29). h17 with l30-31 = 2 makes the data the immediate l7-13; without,
  the data is r(l7-13).
- **h0 of `ldr` and of `idf` is the data return counter**: `2141401c fe210001` is `ldr r10,
  #0x29c` on DRC 1, answered by `wdf [drc=1]`; `00000000 f8200001` is `idf` on DRC 1.
- **A store's h1 changes nothing seen**; `st.a.d` takes an immediate in the src2 slot (l28-29
  = 2 with h16), as `a00002da f0230002` (`st.a.d r0, #5, #0x5a [moe f2_2]`) shows.
- **The suspend word `00000000 fac80000`** (special group, h20-22 = 4, op 2, h19, h23) stops
  the task without a fault and without counting in `0x0b10`; the EDM goes on starting event
  tasks.
- **g21 is 0x1f in an event task and 0x1e in an emitted one**; g16, g17 and g22 read 0 in
  both.

### Round 3: emit operands, emit h7, the load's h0, the PDS ALU (C 2026-12-25, hardware)

EDM-task probes of our own (our own probe generator on the `pdsprobe` build; the
DOUT selects, the doorbell, sa, the suspend word and the timer are in sgx544-a31.md, "Round
3"):

- **`emit.t2`'s three operand fields count temporaries in pairs.** With fields (s0, s1, s2)
  at l14-20, l7-13 and l0-6, the control word is r(2 s0), the program's address >> 4 is
  r(2 s1), and the third word is r(2 s2). Fields (3, 4, 5) worked with r6, r8 and r10; the
  same program with r3 and r5, or r3 and r4, faulted at address 0. Fields (10, 9, 8) worked
  with the control in r20 and the address in r18. r1 and r3 were ignored.
- **The third word reaches the emitted program as in0 and in2**: in0 = its b0-23, in2 = its
  b24-31, in1 and in3 = 0 (0xabcd1234 gave in0 0x00cd1234 and in2 0xab; 0x1234abcd gave
  0x0034abcd and 0x12; 0x10100010 gave 0x00100010 and 0x10).
- **h7 of `emit` sends the emitted program's DOUTD to the core's secondaries**
  (`fb20b188` against `fb20b108`); see sgx544-a31.md for what lands where.
- **h0 of the dword absolute load is DRC 1**, as for `ldr` (round 2): `ld.a.d r4, r0, #3
  [moe]` with h0 (`a0800180 e8230001`) is answered by `wdf [drc=1]`; a plain `wdf` alone did
  not wait for it (the sentinel stored after it was the old value).
- **The PDS ALU (OR, TST)** counts its operands in the data segments as follows. TST's S1
  (b16-22) counts 16-bit halves of DS0: S1 0x38 read W0 at DS0 word 28, 0x1c read 0, 0x39
  and 0x3a were nonzero; S1 0x80 + 2k reads input k. OR's destination counts DS0 words (OR
  to 0x10, then TST S1 0x20 nonzero, with two data rows). Writes inside the program's own
  data rows were not seen by a TST, and no OR write was ever seen by a DOUT MOVS or DOUTA
  (destinations 0-0x0b, 0x10-0x27, 0x40-0x45, 0x80-0x9f, 0xc0-0xc7, 0x100-0x10b, 0x180-0x187
  tried). DS words past the fetched program hold stale values. S2 (b9-15, with b8) and the
  DS1 mapping are **U**.

### Round 5: stores after smlsi, h21, the class 0x07 move (C 2026-12-26, hardware: the S4 and the A31)

EDM-task probes of our own (our own probe generator on the `pdsprobe5` build), run on
the Galaxy S4's SGX544MP3 (rev 1.1.5); the event inputs and ldr's reach are in
sgx544-a31.md, "Round 5". The F9X tablet's A31 gave the same words in every case.

- **A store without `moe` steps its base and its data by the MOE's src0 and src2
  increments**, as a `moe` store does; only the address keeps the non-`moe` form, base + 4
  (off + 1 + i). After `smlsi #0, #0, #0, #1`, `st.a.d r1, #0, r20 [rpt=2]` stored r20 at
  r1 + 4 and r21 at r1 + 8 (the base held); after `smlsi #0, #2, #0, #1`, r21 went to r3 + 8;
  with no `smlsi`, to r2 + 8 (the default increment of 1, round 4's rule); after `smlsi #0,
  #0, #0, #0` both stores carried r20. A load without `moe` is not affected: `ld.a.d r4, r1,
  #0 [rpt=4]` wrote r4-r7 after `smlsi` dst 0 and dst 2 alike.
- **h21 (b53) changes nothing in the bitwise class.** A repeated `or r8, r20, #0` copied the
  same words with h21 as without it at 1, 3 and 4 iterations, and with h12-15 = 5 (six
  iterations, not the lanes x and z a mask would give). So h12-15 stays a repeat count
  whatever h21 holds; the SGX545's rcnt meaning does not apply. Tested on OR only; the tools
  print it as `h21` in every bitwise class.
- **The class 0x07 word of `gl_Position = a` copies pa0-pa3 to its slot.** In an event task
  with known values in o0-o15, pa0-pa7 and r20-r23, `83000000 38801521` wrote pa0-pa3 to
  o0-o3 and changed nothing else; with l19-21 = 1 (`83080000 38801521`) it wrote them to
  o4-o7. With pa0-pa3 cleared just before it, o0-o3 became 0, so it reads pa as it stands, not
  a copy taken at the task's start. So the source the word does not name is pa0 up (for this
  shape; whether a field moves it is **U**: the eight-attribute re-run below gave one word,
  because the attribute always sat at pa0). A vertex move from the TI compiler's output
  changed none of those registers; what it does is **U**.

## Still unknown, for the microkernel

In the order the plan's stage 4 and 5 need them:

| what | why it's open | how to settle it |
|---|---|---|
| what bits 8-12 of the `emit` control word mean, and r4 | 0x100-0x1000 all start a task, 0 doesn't (sgx544-a31.md, "Ten memory operations per event task") | the instrument: vary them with a worker that reports its own state |
| what `fa440700` is | needed after `emit` and before every task end for the next event task to start; it counts in 0x0b10 | the instrument |
| `ba`'s base (`setl`, `savl` settled, "Round 2") | not emitted; `ba` works from offset 0 | the instrument: `ba` with the program at a nonzero `code_off` |
| test h12-15 for float and vector tests | no effect on scalar integer tests (hardware) | the instrument, once a task can store more than ten words |
| `mov` (class 0x05) | not usable from the corpus | not needed: `or d, s, #0` |
| the event PDS, `EDM_TASK_REG` and `USE_CODE_BASE` unit | not ISA (plan §5 items 4-5) | stage 4 |

## Using this page

Implementation-side sessions write `sgx2.xml` and the USSE2 microkernel from this page
(CLEANROOM.md), not from the corpus. To check an encoder blind, compare its words with
the ones quoted here; a mismatch goes back to this page as a fix. Corpus words are
quoted only as encoding examples; the corpus itself is not in the repository.

## Settled on the hardware (stage 4 and the instrument)

Run as EDM tasks on the A31's SGX544MP2 through debugfs `edm_task`, each result stored to a
probe page and read back (**hardware**, 2026-12-11):

| what | program | result |
|---|---|---|
| end of program | the store, then `nop` with h18 set / clear | **h18 ends the task.** Without it the USSE fetched on past the program and faulted at the first address after it (BIF requestor b12) |
| ld/st address rule | `st.a.d` and `ld.a.d` at #0-#3, each with and without `[moe]` (h21) | **h21 decides, for loads and stores alike.** Without moe: base + 4·(i + 1), the SGX545 rule (st #0 at +0x4, st #1 at +0x8, ld #0 from +0x4, ld #2 from +0xc). With moe: base + 4·i (st #1 at +0x4, #2 at +0x8, ld #2 from +0x8) |
| ld with h1 (bit 33) | `ld.a.d` dword absolute, h1 set (sgx2-asm `f2_2`), with and without `[moe]` | **hardware 2026-12-25**: loads what the plain load does, and does not go past the SLC (a polling loop saw a CPU change only after the SLC invalidate); about six times slower in a loop. sgx544-a31.md "The load's h1" |
| `ld.a.q` | `ld.a.q r4, base, #0`, no moe | r4 = the word at +0x8, r5 = the word at +0xc: **size 3 loads 64 bits into two consecutive registers**, with 8 bytes added without moe. The immediate counts bytes, not eights: "A load of two dwords" |
| branch targets | `br #5` forward, then `br #-5` back to a store | both landed: **relative to the branch, sign-extended from bit 19** |
| `test` h12-15 | `test.and.ne p0, r1, r2 [h12_15=n]` with n = 0, 4, 8, 12, r2 = 0xffffffff, r1 = one byte set (each of the four), p0 read through `(p0) br`; controls with the AND zero | **no effect on a scalar integer test**: every case with a byte set gave p0 = 1, the zero AND gave 0 (n = 0 and 8). What it does for float or vector tests is still open. The predicate write and `(p0) br` work both ways |
| `idf` | `00000000 f8200000` (op 0 of the other group) and with h14 (`f8204000`) after stores | executes; path 0 changes nothing seen, path 1 counts as a write against the ten-store limit and a `wdf` after it never returns (sgx544-a31.md, "Ten memory operations per event task") |
| `ba`, call and return | `ba #5` (`00000005 f8000000`) over an instruction; `br #5 [link]` to a function that sets r6 and ends in `lapc` | `ba #n` lands on instruction n (the program was at code-window offset 0, so whether n counts from the `USE_CODE_BASE` window or the program start is still open); **call and return work**: `lapc` came back to the instruction after the call |
| `limm` bits 27-29, 31 | `limm #0xf8000001`, `#0xb8000005`, stored | both stored exactly: all 32 bits load |
| bitwise immediates | `and d, s, #0xff00` (`205f8080 50010030`), `or d, s, #5` | 0x12345678 gave 0x00005600 and 0x1234567d: the immediate form works, the compressed one (h4-10) included, as the assembler encodes it |
| `imae d, a, #1, b` | a = 7, b = 100 | 107: an add |
| `imae d, a, #1, b` with b = 0xffffffff | a = 0x10 | **0x0001000f**: with this encoding (`t2=u32` not set) the addend is b's low 16 bits, zero-extended, so adding -1 this way doesn't subtract. A count-down loop needs another form (`t2=u32`, or `isub`, both untested) |
| backward branch | `(p0) br #-3` (`000ffffd`) after a forward `br` | lands three instructions back: negative offsets work |
| stores during a task | three stores, then a loop that never ends; probe read 20 ms and 5 s later | **all three already in memory at 20 ms** while the task still runs: stores aren't held until the task ends |
| `emit` | `00c00082 fb20b108` (and `fb20b188`, h7 set) in an event task, r0 = control word, r2 = a PDS program's address >> 4, r4 = 0; the PDS program a bare DOUTU to a worker | **starts the worker** (without the emit it doesn't run). Control word bit 24 set: the worker may make ten memory operations, like the event task; clear: no limit seen (60 stores). Bits 8-12 must be nonzero (0x900 works). h7 made no difference seen (sgx544-a31.md, "Ten memory operations per event task") |
| DOUTU entry | the emitted PDS's DOUTU0 = 0x40f, the worker at byte 0x200 of `USE_CODE_BASE_15`'s window | ran: **the entry field (DOUTU0 >> 4) counts 8-byte instructions** |
| `emit` then `fa440700` | the same event task with `00000000 fa440700` between the `emit` and `nop [end]` | **needed**: without it the worker never ran (with the worker at byte 0x28, 0x30, 0x80 or 0x200; with a `nop` after the first `limm`; with control word 0x900), nor with four `nop`s or a `wdf` in its place; with it the worker ran at entries 5, 6 and 16. Runs repeat without a GPU reset (sgx544-a31.md, "Ten memory operations per event task") |
| loads and the limit | 8 stores, `ld.a.d`, `wdf`, 12 stores, in a limited task | 9 stores land: a load takes one of the ten |
| `ldr` (immediate) | `2040000x fe210000`-shaped words: high word `fe210000`, low word b29 set, the register's word index (byte offset / 4) in l0-6 and l14-20 (bits 7-13 of the index), the destination in l22-28; then `wdf`, then the register stored to memory | **reads core registers**: `CORE_ID` gave 0x01191201, `CORE_REVISION` 0x00010105. **The destination field counts register pairs**: field n wrote r(2n) (fields 1, 2, 4, 5, 6, 7 wrote r2, r4, r8, r10, r12, r14; with field 4 the load overwrote a store's base in r8). How to load an odd register is unknown. b29's meaning is unknown (set in every form tried). **Superseded 2026-12-25** (sgx544-a31.md "ldr with a register index"): the destination is l21-27, one register each (l21 set wrote r7), and l28-29 with h16 are the src2 slot's bank and ext, so b29 is bank 2, the immediate |
| `ldr` (register index) | high word `fe200000` (h16 clear), the src2 slot (l0-6, bank l28-29) a register, the destination l21-27 | **hardware 2026-12-25**: the register's value is the word index (r5 = 8 read `CORE_ID`); r and pa banks |
| `str` (immediate) | high word `fe290000`, low word b29 set, the index as for `ldr`, the **source register in l7-13** (plain numbering: field 3 stored r3); then `wdf` | **writes core registers**: `USE_CODE_BASE_14` (index 0x291) took 0x0cc12340 and read it back in bank 0 and both cores' banks; `ldr` of it in the same task returned the value |
| `fa440700` at a task's end | event tasks with and without `00000000 fa440700` before `nop [end]`, kicked repeatedly by `EVENT_KICK2` with no reset in between | **without it the core starts no further event task until a reset**; with it every `EVENT_KICK2` starts the task again. Each task ending with it adds 1 to the low half of 0x0b10 (sgx544-a31.md, "One event task per reset without fa440700") |

Why the extra unit without moe (a default pre-increment, as the SGX545 docs describe the
increment modes) is a **guess**; the microkernel can write every access with `[moe]` and
base + 4·i.

### Loads and stores from a vertex program (hardware, 2026-12-20)

`ld.a.d`, `st.a.d` and `wdf` work in a vertex program as in a pixel task. Three runs, with
`SGX_VS_PROBE`, into a page of our own with guard words; no fault, time-out or reset in any
(runs-2026-12-20/gl3/res: vsp1, vsp2, vsm0, vsm3):

| probe | what it did | result |
|---|---|---|
| 1 | one store to a fixed address | one dword changed, the one asked |
| 2 | a load of a word the CPU wrote, then its store | the CPU's value arrived, one dword changed |
| 3 | 2048 vertices, each a store to its own dword; the next draw's vertices load them | 2048 of 2048 right, with the GPU finished in between and with both draws in one frame |

The control, the same program with the probe off, read 0 of 2048. Not tried: overlap on, indexed
draws (where a vertex may run twice or out of order), and a store from a pixel that is not covered,
for which reason the compiler refuses pixel programs.

**A vertex program's store needs `skipinv` (h23).** Up to 14 stores a vertex (transform feedback,
`sgx_gl21_544 xfblong`), one module load a row (runs-2026-12-20/gl3/res):

| run | vertices | `skipinv` on the store | result |
|---|---|---|---|
| xfb2 | draws of 1536, 320, 300 and 3072 | clear | every word right |
| xfb2 | draws of 65535 and 4466 in one render | clear | **the TA never finished**, no fault |
| xl1 | 65535, no store, five times | - | finished |
| xl2 | 17 renders of 4096, then one of 369 | clear | the 17 right, **the 369 never finished** |
| xs1 | 369, fifty times | set | every word right |
| xs2 | draws of 7, 4367 in all, twenty times | set | every word right |
| xs3 | 65535 then 4466, twenty times | set | every word right |

Every draw that worked without it has a multiple of 4 vertices, and neither render that stopped has.
So the likely reason (**probable**, the address was not looked at) is that vertices run in groups of
four, and in the places a draw's last group leaves empty a store without `skipinv` runs with whatever
its address register holds. A reload of the module brought the GPU back both times.

### A load of two dwords (hardware, 2026-12-27)

`ld.a.q d, base, #n` in a pixel program, d and d + 1 the two dwords. A `vec4 a[80]` with a known
value in every component, read by a pair at #0 and a second one at the offset under test:

| | address |
|---|---|
| with moe (h21) | base + n: 4, 8, 16 and 32 read the dwords 4, 8, 16 and 32 bytes on |
| without | base + 8 + n: 0, 4, 8, 16 and 32 read 8, 12, 16, 24 and 40 bytes on |

**n counts bytes**, where `ld.a.d`'s counts dwords, so the 7 bits reach 127 bytes; #1 and #2, which
no dword begins at, gave zeros. Pairs on 4 mod 8 bytes worked; the compiler makes none. It loads a pair a
word wherever both components are read and lie on eight bytes (`s2_emit_load_global`,
`SGX_COMPILER_DEBUG2=dwordloads` a dword a word): 60 dwords a pixel in 30 words took 34.1 ms a
frame of 512 x 512 where 60 words took 42.1.

### What a pixel program reads of the same frame's vertex programs (hardware, 2026-12-27)

A pixel program's loads see what the vertex programs of its own render stored, on both cores and
with nothing between the two: no fence at the end of the vertex program (`idf` with `wdf` changed
nothing) and no flush. Two frames of 8,000 random triangles, strip triangles, lines and points
each, whose pixels read their vertices' records: every pixel right (mesa/tests/sgx_varymem544.c,
`check 2 8000`).

**A load needs `skipinv` (h23) unless its address is right in uncovered pixels too.** Words with
`skipinv` do not run in a 2 x 2's uncovered pixels, so an address they made is whatever the register
held there; a load without it then reads that and faults (a page fault, and a reset). Loads carry
it, and lose it, with every word their address comes from, only where a derivative or a sample needs the value in
all four pixels (`s2_mark_helpers`).

### The add's rounding (hardware, 2026-12-27)

**`fadd x, 2^23` cuts x to a whole number toward zero; it does not round to the nearest.** A
varying of the constant 5 is iterated as 4.9999 in a pixel of a triangle whose w varies, and the
sum's low bits then said 4. So a whole number that is iterated gets less than one half added by the
vertex program, exactly (`iterated_whole`: 0.375). Without it, an int's 16-bit halves were wrong in
38,271 of 65,536 pixels of random triangles with w from -0.2 to 4; with it in 4 and 7.
The error grows with the value and with how far the primitive goes past the view: on lines a number up to 2^16
is still off by one in about 2% of these pixels, one of 8 bits in none. Other adds' rounding was not
looked at, and usse_sim.py rounds all to the nearest.

### Loads and stores from a pixel task (C 2026-12-17, hardware)

Run as o0 probes of the `--copy` round's pixel task (blit `spill`, `--probe-page-reg`:
the probe page's address in a temporary by a `limm`; probes in
`drm/tests/usse-probe/spill/`, results in sgx2-spilling.md, "Group A through r6"):

- **Round trips work** (**hardware**): `st` then `ld` of the same dword in `a` and `l`
  mode, with or without a `wdf` or two `nop`s between, return the stored value on every
  pixel, no fault.
- **The moe rule holds in a pixel task** (**hardware**, N1): `st.a.d base, #0` without
  `[moe]` lands at base + 4, as the EDM-task rule above says.
- **Another instance's `a`-mode store is visible within the same job** (**hardware**, X1):
  a load of a shared dword, then a store to it, read 0 on 512 of 4096 pixels and
  (probably) the other instances' stored value on the rest. Instances are not isolated
  through memory; `a` mode with a fixed address is shared scratch.
- **Stores reach memory only when the system-level cache is written back**
  (**hardware**, M1): the page read by the CPU right after the job is empty; after the
  next job's kick (whose `SLC_CTRL_FLUSH_INV` the driver writes) the stores are there.
  The GPU's own loads see them at once.
- **The base field with r16 and `rpt=8` is open** (**hardware**, R16a): `st.a.d r16, #0,
  r0 [moe rpt=8]` (`80040000 f0227000`, the base 16 in l14-20) faulted at page 0xcafe0000
  (address 0xcafe0050), r7's value, though r16 held the page (`or o0, r16` read it). Either
  the field is narrower than l14-20 for temporaries, or the repeat steps the base too. A
  base inside the repeat's range (A5rg: base r6, `rpt=8` into r0-r7) is overwritten by
  the load, as expected. The single-dword probes B8, B12, B15 and B16 and the repeats R8a
  and R8l settle it.
- **The base field reaches r16; a repeat steps the base** (**hardware** for the first, B8,
  B12, B15 and B16 at window 20 all pass; **probable** for the second): R8a's `rpt=8` with
  base r8 faulted at r9's value (-1.0f) + 0x50, as ISA.md's MOE rule predicts (with `moe`
  every operand, src0 the base included, steps by the MOE increments, 1 at program start).
  Probes Q1-Q6 (sgx2-spilling.md, "Third round") test it and the `smlsi` form that holds the
  base.
- **A repeat steps the base register, not the offset** (**hardware**, Q1, Q3, window 20,
  base r8, `--probe-page-reg2` setting r9): `st.a.d r8, #0, r0 [moe rpt=2]` wrote
  iteration 1 through r9 (r9 = page: both at dword 0; r9 = page + 0x100: dword 64), at the
  same immediate offset. Without `moe` (Q3) iteration 0 went to r8 + 4 and iteration 1 to
  r9 + 8: the base still steps, and the no-moe address is base + 4·(offset + 1 + i).
- **`smlsi` with a zero src0 increment holds the base** (**hardware**, Q4): after `smlsi #0,
  #0, #0, #1` both iterations went through r8 to dword 0 (the second over the first): the
  address doesn't step by itself.
- **An immediate offset doesn't step, even with `smlsi`'s src1 increment** (**hardware**,
  Q5: `smlsi #0, #0, #1, #1` also put both at dword 0). Whether a register offset steps
  (Q9), or the pre/post-increment flags h8/h9 step the address or write the base back (Q7,
  Q8), is open. Until one of them works, a repeat can't address consecutive dwords from one
  base: spill and reload one dword a word.
- **The system-level cache flush after a job makes stores visible to the CPU at once**
  (**hardware**, M1 on the `slc_flush_done` module: the page held round 1's stores after
  round 1; renders, textures and four dEQP cases unchanged).
- **Cross-instance visibility, counted** (**hardware**, X1 with the histogram): in round 1,
  505 of 4096 pixels read 0 and 3591 read another instance's 0xcafe0030; the zero readers
  are the first 8 x 8 blocks shaded. Round 2: 0xcafe0030 everywhere.
- **`l` mode is not per instance on the SGX544** (**hardware**, A2g: one `st.l.d` and
  `ld.l.d`, no moe, page kept): at 32, 64 and 128 square the page held one dword, the
  same for every instance. (The SGX545 offsets `l` per instance.) A per-instance scratch
  address is the program's to make, from the special registers (sgx2-spilling.md, "Fifth
  round").
- **The post- and pre-increment flags (h9, h8) and a register offset with `smlsi`'s src1
  increment step nothing** (**hardware**, Q7-Q9): the base wasn't written back either.

### Varyings: the iteration list (C 2026-12-15)

**Status: spec side. Nothing here has run on the GPU.** How a fragment program tells
the driver's pixel task, through its USP, which varying reaches which pa register, in
what format, and which iteration samples a texture. 102 shaders (99 fragment, 3
vertex), written into
the spec-side workspace (`vp*.glsl`, `ext*.glsl`, `src*.glsl`, one compile
per group), each one varying declaration changed in one way from the next — the number
of vec4s, a varying's size, its precision, its order, whether it is moved to the
output or read in an expression, and a `texture2D` after it — with five vertex shaders
for the o side. The USP was read as raw u16s (the spec-side workspace,
`uspfield.sh`): its header is 0x8c bytes, list A starts there, and an entry is 12
bytes, three 32-bit words. Bit values come from the files, not from a tool run,
wherever a run would mix two answers into one bit; the two runs kept warn only on
what their notes below say.

**List A, the iteration list.** The entry count is at 0x4e; the entries follow from
0x8c. A highp varying is one entry of one register per component; a mediump or lowp
one is one entry per two components and the entries share a register (a vec4 is two
entries of 2 components in 2 registers), the vertex side's input mask measured from the
other end. Each word's halves are 16-bit fields:

| Word | Half | Field |
|---|---|---|
| 0 | bits 0-15 | flags and sampler |
| 0 | bits 16-31 | the iterator |
| 1 | bits 0-15 | components |
| 1 | bits 16-31 | format (1 = F32, 2 = F16) |
| 2 | bits 16-31 | registers |

The entries of six shaders show the layout in use: a vec4, the first varying (iterator 1); a
second vec4, differing only in the iterator; a vec2 at highp; a float at highp (2 registers
for one component); a vec4 read only in an expression (`v0.xy`, `v0.yz`); a mediump vec4 as
two entries; a mediump vec2 after a mediump vec2; a mediump vec2 after a highp vec4; a sample
after a highp vec4; and a sample and nothing else.

- word 0, bits 0-15: **flags and sampler**. A varying: sampler 0, flags 4; a sample:
  sampler 0, flags 0. A highp float entry's first flag is set (5) and, in a shader
  whose half float turns into a constant (a lone float written to all four components),
  its second is too (6): flags that follow the shader's use of the varying, not the
  varying — **open**. The smp sweep's iterator numbers 16 and 17 are this field at
  its bits 4 and 5 (the sampler's 2-3 is 0 there too), and a varying's iterator value
  of 1 sits at bits 16-31 (next bullet), so the iterator's place is the half above and
  the sweep's 16s are this field's flags.
- word 0, bits 16-31: **the iterator**, 1 up. A varying's iterator is its place in
  the order the entries take registers, 1, 2, 3, 4 for four vec4s — also when only
  one is read. With mixed sizes the smaller is 1: `vec4 a; vec2 b` reads a as 2 and
  b as 1, `vec2 a; vec4 b` reads a as 1 and b as 2 in the declaration's order.
  **probable**.
- word 1, bits 0-15: **components**; word 1, bits 16-31: **format**, 1 = F32,
  2 = F16 (mediump and lowp). A highp varying always has components = registers and
  format 1; a sampled entry has 1 or 4 components and format 0.
- word 2, bits 16-31: **registers**, the pa registers the entry takes: components
  1-4 at highp, half at F16, 2 for a sample. **corpus** (components 1-4 and registers
  1-4 from four declarations each, format and components 1, 2 and 0, the mediump
  packing from 8 shaders).
- The sample's entry comes after the varyings. A highp vec4 followed by a float (five
  registers) is misread by the compiler's own program, so the packing rule at the
  odd boundary is unverified.

**The header.** The PA count at 0x44 is the entries' registers summed in the shaders
whose list is varyings only, and the highest register the program reads plus one in
the others (`vec2 a; vec4 b` reads its vec4 at pair 1). It is no iteration field: a
sample-only program counts the entry's registers, the program does the sample alone.
0x14 is 2 in a shader whose only list entry is a sample and 0 otherwise. **open**.

**Where the value is moved from.** A bare highp vec4 varying moved to the output is
one class 0x08 word, `a01d8002 40800c3e`, and **the same word for the first to the
fifth varying of one, two, three, four and five declared**: the move names neither its
entry nor its pa register (manifest `vary-src-paer`: the label by which varying is
moved prints no field, five identical words; the same thing the vertex side's 0x07
move does with its attribute). A mediump varying moved to the output is one word too
(`a01d8000 40810a3e`, the mediump form of the same class). A varying read in an
expression instead goes through class 0x01 and class 0x08 words that do name its
pair; and `vec2 a; vec4 b` reads b's pair 1 *with one register of pa base*
(`af998104 40c00dbc` against a bare vec4's `af998002 40c00dbc`), the same mismatch as
above.

**The vertex side.** The o registers follow gl_Position in declaration order, two
components to a pair. Position is o0-o3 (the 0x07 move's slot 0), the first varying
o4-o7 (slot 1), the second o8-o11 (slot 2): the vmovs' `l19-21` are 0, 1, 2 for the
three. A two-component varying takes one pair (o8,o9) through the class 0x08
stall-writing word `a0c00100 50810009`; a three-component one takes o8,o9 and a
one-register write of o10. In `vec2 a; vec4 b` the order is the declaration's: a one
pair at o4,o5, b at o6-o9. **corpus** (five shaders).

**Sample or not.** In a shader whose only list entry is a sample, the fragment program
is empty (`main 0`): the pixel task does the regeneration sample alone before the
program runs. With varyings in the list the sample is one more entry after them,
flags 0. A sample's components and registers are 1 and 1 in `texture2D(s, a.xy)`
alone, and 2 and 2 with a varied vec2 coordinate, and 1 and 2 with a vec2 coordinate
and `gl_FragCoord` read; with another varying read in the same expression
(`texture2D(s, a.xy) + b`) it is 1 and 4, and the coordinate's own varying then reads
four registers instead of four-or-one. Two renderings of the sample's coordinate are
therefore in play, and which applies when is **open**. A read that is not a plain one
— a computed coordinate (`a.xy * 2.0`) or an explicit lod — is an ordinary class 0x1c
`smp` word in the main program, and list A keeps the varyings only. **probable**.

Manifests: `vary-precision` (a bare varying's move by precision: the word is a class
0x08 form of 8, 13 and 14 at highp, mediump and lowp, and 15 for a partial write;
four values, no field printed, the forms' own fields being the float classes'),
`vary-src-paer`. **Open:** why a sample takes 1 or 2 registers in one rendering and 4
in the other; what flags 5 and 6 mean; what 0x14 counts; and which PDS DOUTI source
each iterator maps to (the list gives the order, not the PDS's number).

### Point sprites: gl_PointCoord and gl_PointSize (oracle, 2026-12-19)

**Status: spec side. Nothing here has run on the GPU.** Shaders are in
the spec-side workspace (`corpus.glsl` for the manifests, and the `v*/`,
`f*/`, `t*/`, `p*/` groups, one property changed per shader), compiled with the stock
compiler. The USP list A was read as u16s as in the varyings section; the instruction
fields below come from `tools/usse2/fieldmap.sh` over the `pointcoord-*` manifests
(OUTDIR the spec-side workspace), and no run quoted printed a `warn:` line. All
**oracle** unless marked.

**gl_PointCoord arrives as an iterated input in list A, like a varying.** Every
fragment shader that reads gl_PointCoord gets a normal 12-byte list A entry for it
(the six u16 fields in file order: flags, sampler, iterator, components, format,
registers; docs/ISA.md "Lists and blocks"). Nothing in the entry distinguishes it
from a varying: flags 4 (plain iteration), sampler 0. The fields vary as follows:

- `gl_FragColor = vec4(gl_PointCoord, 0.0, 1.0)`, under a highp, mediump or lowp
  precision statement (all three give the same words): iterator 1, components 2,
  format 1 (F32), registers 2; header PA count 2. The main program reads pa pair 0:
  its float word (class 0x01) has source bank pa at pair 0, and the color pack then
  reads the internal register that word wrote. The same shader with
  `gl_PointCoord.x` or `.y` gives iterator 1 and one register; `gl_PointCoord * 2.0`,
  a lowp local, or `vec4(gl_PointCoord, vec2(0.5))` gives components 2, format 2
  (F16), registers 1 and the class 0x02 F16 words, still reading pa pair 0.
- Component swizzles: `vec4(gl_PointCoord.x)`, `.y`, `.xy`, `.yx` and `.yxxy`
  (`pointcoord-swz`) each compile to one class 0x08 pack word from the same pa pair.
  The manifest prints `sw[0..0] at l0-l0`, `sw[4..4] at l14-l14`, `sw[2..2] at
  l16-l16` and `sw[6..6] at l19-l19` (the pack's four lane selects, five values, no
  warn): the point coordinate's lanes are read with the pack's ordinary swizzle.
  **confirmed**.
- With declared varyings, the varying entries take iterators 1, 2 ... and
  gl_PointCoord takes the next one: a highp vec4 varying plus gl_PointCoord gives
  iterator 1 for the varying (4 components, F32, 4 registers) and iterator 2 for the
  point coordinate; two varyings give 1, 2 and 3. The point coordinate can come first
  in PA order (`vec4(a.xy + gl_PointCoord, 0.0, 1.0)` puts it at pa0-pa1 and the
  varying at pa2-pa3) while the iterators stay varying 1, point coordinate 2: the
  iterator is the compiler's coordinate-set number, not the PA order. The header PA
  count is the sum of the entries' registers (5 for a highp vec4 varying plus an F16
  point coordinate, 4 for a highp vec2 varying plus an F32 point coordinate).
  **confirmed** (iterators 1, 2 and 3, and both PA orders).
- Precision: gl_PointCoord's built-in precision behaves as mediump: arithmetic on it
  (`gl_PointCoord * 2.0`, `gl_PointCoord + vec2(0.5)`) is F16 (format 2, one
  register), while passing it to the output through
  `vec4(gl_PointCoord, 0.0, 1.0)` gives F32 (format 1, two registers), and mixing
  with a highp varying can give either (adding the vec2 directly stays F32; adding a
  vec4 built from it is F16). The format and register count follow the precision the
  compiler chooses for the use, as a varying's do; the entry carries no point-sprite
  marker. **confirmed** for the observed entries (both formats, one and two
  registers).
- Used only as a texture coordinate (`texture2D(s, gl_PointCoord)`): the main
  program is empty (0 words) and list A holds only the sample entry (flags 0, sampler
  0, iterator 1, components 0, format 0, registers 1), the same bytes as
  `texture2D(s, a)` with a varying vec2 or vec4 `a` (also 0 main words and that
  entry). When the sample is combined with a varying read, the sample entry's
  iterator is the point coordinate's set (2 after one varying, 3 after two) and its
  register field follows the sample rendering the varyings section leaves open; the
  shader words never name gl_PointCoord specially. **confirmed** (identical entries
  for the point coordinate and a varying coordinate).

**The vertex program and gl_PointSize: output slot.** Writing gl_PointSize makes the
compiler reserve a two-register output set at o4-o5 that the shader never writes:
without gl_PointSize a float or vec2 varying starts at o4 (a vec3's extra register at
o6, a swizzled vec4 pair at o4), and with gl_PointSize the same varyings move up by
two (o6, o8). The point size is the last output dword, at the first register after
the varyings: o6 with no varying (pair 3, lane 0), o8 after a float or vec2 varying
(pair 4, lane 0), o9 after a vec3 varying (pair 4, lane 1), o10 after a vec4 varying
or two vec2 or vec2+float varyings (pair 5, lane 0), o12 after two vec3, vec2+vec4
or three vec2 varyings (pair 6, lane 0), o14 after two vec4 varyings (pair 7, lane
0). The reserved set matches the SGX545 compiler's guess (ISA.md) that o4-o5 is
where the point-sprite coordinate is placed; that reading is **inference**, the
shift and the slots are **confirmed** (the same varying at o4 without and o6 with
the size; seven layouts).

- The class 0x01 clamp's destination pair (l22-27, bank h0-1 = o) follows the
  layout: `pointcoord-slot` over four six-word programs with pair 3 (no varying), 4
  (vec2), 6 (vec2+vec4) and 7 (two vec4) prints `pair[0..2] at l22-l24` (class 0x01,
  no warn; the confounders l8-11 l31 are the differing source operands).
  **confirmed** (four values).
- The lane inside the pair is the class 0x01 write mask h7-8: `pointcoord-dst` over
  three five-word programs whose size lands on o9, o10 and o12 prints `reg[1..2] at
  l22-l23`, `reg[0..0] at h7-l7 (inverted)` and `reg[0..0] at h8-h8` (**probable**,
  three values): pair number in l22-27, lane 0 or 1 in h7/h8, as the class 0x01 mask
  section says.
- The class 0x0a `or` that writes a constant size has the same layout with its
  single-register destination in l21-27: `pointcoord-or` over four five-word
  programs with destinations o6, o10, o12 and o14 prints `dst[1..3] at l22-l24` (l21
  is 0 for these even registers), class 0x0a, no warn and no confounder.
  **confirmed** (four values).

**How the point size is written, and its format.**

- Attribute or computed size (`gl_PointSize = a.x`, `= a.x + b.x`): a class 0x01 min
  (sub-op 5, the clamp against the driver's limit in sa, the same fmin the SGX545
  corpus shows) writes the destination lane in bank o; the attribute source is read
  as a pa pair (pair 0 for `a`, pair 2 for `b` in these shaders). `pointcoord-lane`
  over `b.x`, `b.y`, `b.z` and `b.w` prints `comp[1..1] at l6-l6` (the pair's low
  bit) and `comp[0..0] at l15-l15`, `l18-l18`, `l21-l21`, `h18-h18` (the class 0x01
  per-output-lane selects; l18 is the hardware-confirmed lane bit), four values, no
  warn, **confirmed** for those fields following the component. A computed size
  (`a.x + b.x`) is one class 0x01 add into a temporary pair followed by the same
  clamp.
- Constant or uniform size (`gl_PointSize = 1.0`, `= k.x`): the secondary update
  program computes the clamp into its pa pair 5, which is the main program's
  sa10,sa11 (class 0x01 min, destination bank pa), from the two kind-2 list C records
  the compiler adds; the main program copies it with the class 0x0a move
  `or d, sa10, #0` (one component, h12-15 = 0) to the slot above. The attribute case
  is the mirror image: the secondary program puts the limit at its pa12 (main
  sa12,sa13, read as sa pair 6 by the clamp). With an odd slot (a vec3 or other odd
  component count before it) the compiler merges a constant size into a two-lane
  class 0x08 move with the preceding varying's last component instead of an `or`;
  the attribute clamp in the same place sets only lane 1 (h8) of its pair.
- Format: the size is F32, one dword. The attribute form is the class 0x01 F32 min;
  the constant form copies the F32 sa10 bits; the secondary min writes F32 whatever
  format its F16 source pair had. No precision qualifier or varying precision
  changes the words (highp, mediump and lowp locals, a mediump varying, and
  lowp/mediump/highp swizzled vec4 varyings all give the same words). The vertex
  USP has no output format field, so the F32 reading is **probable** (the classes
  and the SGX545 capture), and the driver's TA/output select, not the program,
  counts the last output dword as the size.
- Header changes with gl_PointSize: list C records at 0x50 become 2 (constant or
  attribute size) or 3 (with a uniform's record), and 0x80 becomes 1, 2 or 3 for a
  constant, uniform or attribute/computed size (0 without gl_PointSize); the PA
  count and input mask are unchanged by the size. **confirmed** for the observed
  header values (the vertex section's unnamed 0x80 field is not decoded further).

**What the hardware and PDS probably need (inference, not tested on the A31).** The
compiler's reserved o4-o5 set is the output slot the ISP fills with the point
coordinate, and the driver's state must enable it: ISPA object type 4 (point
sprite; on the SGX545, type 3 draws the same points but gl_PointCoord reads 0,
hardware), output select with b8 (0x100) for the point size and the coordinate set
counted in the output dwords (4 position + 2 coordinate + varyings + 1 size), and
the TSP set for the 2-component coordinate set. On the fragment side the driver must
build the DOUTI for the list A entry that is gl_PointCoord with word 1 bit 4 (0x10)
set (the sprite's point coordinate; SGX545 capture) and its iterate source from the
coordinate set; the SGX545 capture iterates tc0 with that bit, while the SGX544
compiler numbers the point coordinate after the shader's varyings (iterator n+1),
so whether the driver gives it tc0 or the list A iterator's slot is **open**. The
list A entry itself carries no point-sprite flag; the only marker is in the driver's
PDS.

Manifests: `pointcoord-swz`, `pointcoord-lane`, `pointcoord-slot`, `pointcoord-dst`,
`pointcoord-or` (all from the spec-side workspace, compiled into
the spec-side workspace; the shader sources are ours). **Open:** which coordinate
slot the driver gives the point coordinate when the shader has varyings; what header
0x80 counts; the F32/F16 choice for `vec4(gl_PointCoord, 0.0, 1.0)` against a vec4
add; and whether the four lane-select bits of the class 0x01 scalar min are all
needed for one lane.

### Special values, and how exactly the sampler reads (hardware, 2026-12-24)

`sgx_e3probe544` (mesa/tests) sends 48 values through a vertex program and reads the results
back by transform feedback, then reads three volumes at every texel's middle through the
driver's tile image and compares every pixel (job-es3p, runs-2026-12-20/gl3/res/e3pa.log and
e3pt.log). The emulator (a31-emu-cube 2064dfff) now gives the tablet's answer for all of it.

**fract** (class 0x01 sub-op 2) of an infinity is NaN (0x7fffffff), of a zero +0. Of a negative
value it is x - floor(x) rounded up, not to nearest: fract(-0.1) is 0x3f666667, fract(-1e-7)
0x3f7fffff, and fract(-5e-8) is 1.0. A positive value's is exact. So floor built as
x - fract(x) is NaN for an infinity (the compiler adds a min with x, which gives x back), and the
mirror fold 2 - 2·fract(x/2) is 0, not a tiny positive, just below 0.

**fmul by 1.0 is not a move.** An R32I texel whose bits are a NaN's comes out of it as 0x7fffffff, and
a denormal's as 0 (dEQP-GLES3 `rgba32i` textures on the tablet, 2026-12-27; right once the copy was an
`or`). A word that may be an integer is copied by a bitwise op.

**min and max** with a NaN in src2 give src1: the volume wrap's max(NaN, 0.5) gave 0.5. Which
way a NaN in src1 goes was not tried.

**rsq** of +0 is +inf, of -0 -inf, of +inf 0, and of a negative or -inf NaN (0x7fffffff).

**The two-lane dot** (fdp3 with the third A select zero) still multiplies the B lane under the
zero select: dot(vec2(inf, 1.5)) is NaN, not inf, so normalize() of it was NaN in both lanes. The
compiler now builds the two-lane dot as a multiply and a fused add.

**The sampler's coordinates** keep 15 bits of their mantissa (cut, not rounded), and a LINEAR
read cuts its position past the texel center down to 1/64 of a texel. On a 65 x 3953 image read
at its texels' middles, with the slice gutters holding the far edge, a LINEAR read mixed in 1/64
of the texel before at y 1.5, 2/64 at y 1948.5 and 3/64 at y 3836.5, in every slice's first row
and column; NEAREST read the right texel everywhere. Those two widths, and no other pair of 14-17
bits and 1/32-1/256 of a texel, give all 540 of the probe's lines. A coordinate that is a texel's
middle on a power-of-two side is kept exactly, so the driver now gives a volume's tile image its
padded power-of-two sides.

**A PDS sample on a filter step, and an iterated coordinate (hardware, superopt8, 2026-12-28).**
The A31 was probed with LINEAR 2D reads at chosen positions: `sh/fw*`, `sh/fwd` and `sh/itp` in
runs-2026-12-28/superopt8, 32 lines at k/32 of a texel, 48 at j/256, 17 at 1/4096 past a step and
34 iterated values. Facts:

- A **dependent read** (the coordinate from a register) cuts the position to 1/64 of a texel
  with an exact step kept: a position of k/64 takes the step k. This is the cut above.
- A **PDS sample** (the coordinate iterated by the PDS and handed to the sampler) takes the step
  below at a position exactly on a step: k/64 takes k - 1. 1/4096 of a texel past the step it
  takes k. glmark2 terrain_overlay's blue is 88 on the hardware for this reason; the emulator
  gave 89.
- An **iterated pa varying** read by the program is 1 ulp above the exact value at u = 0.498046875
  and at 0.75, and exact at 0.5, 0.25, 0.123456789 and 1.0 (`itp`).

The emulator models the PDS case as one F32 step toward minus infinity on the coordinate the PDS
hands the sampler (a marked guess; `SGXEMU_SAMPLE_EXACT=1` turns it off). With that, all 114 probe
lines and the terrain_overlay pixel match the A31. The varying's +1 ulp is not modeled; its rule
is **U**.

superopt9 (2026-12-28, `itq`, the A31) read 48 constant varyings back exactly (red = 0.5 + 0.25 *
(v - k)* 2^25 with the uniform k = v), 24 values in each of the binades [0.25, 0.5) and [0.5, 1).
The error depends on the mantissa alone: both binades show the same pattern. Mantissas 0 to 3,
0xff, 0xff00, 0x0f0f0f, 0x100000 and 0x123456 come back exact. Every mantissa from 0x1f0000 up
(0x1f0000, 0x200000, 0x2aaaaa, 0x3f0000 ... 0x7f8000, 0x7ffffe) comes back 1 ulp high. The
all-ones mantissa 0x7fffff comes back 1 ulp **low**. No single multiply, nor two multiplies by
constants within 8 ulps of 1 under nearest, truncating or upward rounding, fits all 48 (the best
fits 46). So the iterator's arithmetic is **U**. The threshold lies between 0x123456 and 0x1f0000.
The values the Vulkan color stores showed exact (0, 0.5, 1) have mantissa 0. The emulator
still iterates exactly. Modeling this needs the threshold and a varying that changes across the
primitive.

superopt10 (2026-12-29, `itr`, the A31 and the S4) read the whole 16x16 target, not one pixel, for 32
more mantissas of [0.5, 1) (0x0fffff to 0x7fffff). There is no threshold: the error depends on the
pixel. A constant varying comes back exact over part of the target, and 1 or 2 ulps high or low
over diagonal bands three pixels wide, parallel to the quad's shared edge. The bands move with
the mantissa. Below about 0x1c0000 most pixels are exact, with a band of +1, +2 or -1. From
0x1d0000 to 0x7ffff0 most are +1, with a band of +2 or -1. At 0x7fffff the bands are -1 and -2.
So the iterator evaluates a plane equation whose x and y coefficients are not quite 0 for a
constant value: the per-triangle setup of A, B and C rounds, and the error grows across the
triangle. The single center pixel that superopt9 read saw one of the bands. The A31 and the S4
gave the same maps, word for word. The setup arithmetic is **U**, so the emulator still iterates
exactly. A model needs the coefficient arithmetic, from varyings that change across the primitive
by known steps.

superopt12 (2026-12-29, `itg`, the A31 and the S4) gave the varying known steps: one triangle with
vertices at pixels (0,0), (32,0) and (0,32) of a 16x16 target, the vertex values c0, c0 + 32 gx and
c0 + 32 gy (powers of two, so every vertex value, every barycentric weight and the exact value at
each pixel center is a short F32), for 6 values of c0 and 8 gradients (0, ±2^-10, 2^-8, mixed ones
down to 2^-14). The program subtracts the exact value it computes from gl_FragCoord and writes the
error in ulps of 2^-24 to green (byte 128 + 2n, off any rounding tie; the emulator gives 0 everywhere).
The A31 and the S4 gave the same 48 maps byte for byte. Errors are -2 to +2 ulps. For a constant
varying the map is the same for every c0 of one class: 0x100000, 0x130000 and 0x123457 give -1 on
38 pixels and 0 elsewhere; 0x200000 and 0x400000 give +1 on 178, +2 on 33 and 0 on 45; 0x7f0000
gives +1 on 211. The regions are bounded by straight lines across the target: one along x + y =
const (pixel-centre sums 20 and 23 for the +2 band), one steeper. A **negative** x gradient leaves the
constant map unchanged at every c0; a positive one changes it. That rules out an exact plane
evaluation with any rounding of the barycentric weights (they are exact here) or of the products
v_i b_i to any fixed grid or mantissa width, and a 1/w that is a few ulps off 1 with the products,
sums and final multiply in F32 in any order: about 2,000 such models were tried (runs-2026-12-29/superopt12/itp) and none predicts more
pixels than the exact model does (51%). So the setup arithmetic stays **U** and the emulator still
iterates exactly. The asymmetry in the sign of the gradient suggests the setup orders or picks a
vertex by value; a probe that moves the vertices (not the values) is the next step.

**A filtered texel's rounding (hardware, superopt9 em/em2, 2026-12-28).** A LINEAR read of an
RGBA8888 texture whose position falls between texels by half (c3-tx_nd_zw at (0.75, 1.0): channels
of 191.5, 126.5 and 127.5 between the taps) came back 192, 127 and 128 on all 256 pixels of the
A31. That held for the dependent read's F32 return (the byte values as floats) and for the
packed one. Nearest-even would give 126 for 126.5. c3-tx_dep_chain's second read, whose
coordinate is the first texel, lands where a first texel of 128, not 127.5, puts it. So the
filtered value is rounded half up to a byte value before it is handed back, even as F32. The
emulator now models this as a marked guess (`SGXEMU_TEX_F32_EXACT=1` is the old exact model).
The A31 per-pixel dumps of 31 programs then match on every pixel for 4 of them, and the rest
are off on 7-90 pixels each, almost all by 1 (a +1 ulp varying, above), where every pixel of the
24 programs the guess moved was off before. Other
formats than RGBA8888 were not probed.

**A dependent read's coordinate in r, its texel over another pa pair (hardware, superopt8,
2026-12-28).** `smp.2d pa18, r8, sa0` takes its coordinate from r8-r9 and writes the texel to
pa18 onward. Nothing else changes in the word: the bank bit h2 and the pair number name r8 as
they do for `smp.2d r0, r0`. Several reads of one coordinate pair in r, with no copies into each
read's pa, gave the same pixels and checksums as the copies on the A31: dep4, dep5, tx_nd_zw and
tx_dep_chain, 7 programs (res-tab/cpa, cpb). The compiler's coordprop rule writes this form for
plain 2D reads. When the read takes its
coordinate from r is **U**, so the rule writes nothing to the pair before the read's wait.

The bias form (the coordinate from r, the bias in its own register) does the same (superopt9
cx1, 2026-12-28): c1-tex_bias and tx_nd_bias gave the same pixels and checksums as the copies on
the S4 and the Fire, and dEQP-GLES3's texture bias cases pass (`coordpropx`, the default since).
The cube form (`smp.3d` with its three coordinates from r) is **not** the same in every case.
Over a cube without mipmaps (c1-tex_cube, tx_nd_cube, tx_dep_cube, tx_dep_cubeb) the pixels and
checksums matched on the S4 and the Fire. But dEQP-GLES3 `texture.mipmap.cube` basic.linear_linear,
base_level.linear_linear, max_level.linear_nearest and max_level.linear_linear failed on the S4, 4
of 7 in every one of five runs, and passed with the copies. Those are the seamless filter program's
dependent reads, with no lod operand. With the test build's form switch (cm3), the cube form
without a lod operand alone fails. A cube's bias form alone, and the explicit-lod form alone, pass
the same 7. Why a mipmapped cube read goes wrong with its coordinate in r is **U**. A cube's fourth
coordinate register (the pad) is one suspect. The rule writes neither form, nor the explicit-lod
one, which no corpus program reached. A gradient read keeps its copies.

**The cube form and the read's word index (hardware, superopt10, 2026-12-29).** The pad is not the
cause. Probes of a mipmapped cube with a different color at each level (sobench11 CORPUS_MIP), with
the fourth register at 0, 1, 2.5, -1 and 16, 16 to 128 pixel targets and 160 draws, gave the same
pixels with and without the cube form on the S4 and on the emulator. In dEQP the failing program is
the seamless filter's fast path. Its first word after the phase word is `smp.3d pa4, pa0, sa0`,
which reads the varying's own iterated pa0-pa2, in place of three `or` copies into pa4-pa6. In the
failures, whole 2x2 quads take another level's color. The wrong quads are scattered, and only 30 to
50% of them are the same from one run to the next, so it looks like a race. With nops put before
the read (a test build), the read at word 1 or 3 failed the same 3 or 4 of the 7 cases in every
run (9 runs). At word 2 or 4 it passed all 7 in every run (6 runs). The copy form with the read at
an odd word (5) passed, and so did the 2D bias form at an odd word (3; mipmap.2d.bias, 4 of 4).
Probable rule (**P**): an implicit-LOD cube read whose coordinate is a varying's iterated pa0-pa2,
at an odd word index, can pick the wrong level for a quad. Not reproduced on the Fire (it ran too
hot for dEQP's watchdog that day). The compiler still writes no cube form. The gain would be about 4%
of an ES3 seamless cube program, and the rule rests on four positions under one test. (superopt11:
the rule is confirmed on the A31 and the Fire, and the compiler now writes the form at an even word;
see the next paragraph.)

**The cube form's word index on three chips (hardware, superopt11, 2026-12-29).** The rule above holds on
the A31, the S4 and the Fire, and the failing cases are always the same four. The compiler rule
`coordpropcube` reads the varying's pa0-pa2 directly, and `SGX_CUBE_ODD_PROBE=1` moves that read to an
odd word with one nop. Cases are from dEQP-GLES3 mipmap.cube:

- At the odd word, four of the seven fail on every device: basic.linear_linear,
  base_level.linear_linear, max_level.linear_nearest and max_level.linear_linear. These are the four
  cases whose minification filter is LINEAR within a level.
- At the odd word, max_level nearest_linear and nearest_nearest pass, and so does bias.linear_linear
  (a bias read does not get this form).
- At an even word, all seven pass. So do the 22 cases of the cube list cme1.
Runs: three on the S4 and two on the A31, which gave the same counts each time (odd: 3 of 7 and 18 of
22). The Fire ran one case per job, dEQP pinned to one core, because on both cores a case took the SoC
past 75 °C in 10 s. Probable rule (**P**, now on three chips): an implicit-LOD cube read of a varying's
own iterated pa0-pa2, at an odd word index and with a LINEAR minification within the level, can take
another level's color for a 2x2 quad. The cause is **U**. The compiler places such a read at an even
word, with a nop before it when needed, and the form is a default rule. A textureCube of a varying
goes from 7 to 5 words. On the S4, eight trilinear 512x512 draws a frame took 4.5 to 6.1% less time,
with the same pixels.

**A fifth dependent read's state in sa16-sa19 (hardware, superopt8, 2026-12-28).** A read whose
four-word texture state is in sa16-sa19, written there by the draw's secondary like the first
four reads' sa0-sa15, samples correctly on the A31 and the S4 (dep5: the pixel 147 117 74 212
and the checksum 5b8209c7, the same as with the state built by four limms in r). It is the
`depquad5` rule, and it is opt-in because glmark2 terrain ran 8.6-10.7% slower with it. The
cause of the slowdown is **U**.
