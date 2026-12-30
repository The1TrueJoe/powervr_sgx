# SGX545 USSE instruction set (isaspec)

`sgx.xml` describes the 64-bit USSE (universal scalable shader engine)
instructions of the PowerVR SGX545 in Mesa's isaspec format. isaspec
generates the encoder and the disassembler from it; the C files here are the
glue and a small text assembler for the notation below.

| file | what |
|---|---|
| `sgx.xml` | the instruction set: one bitset hierarchy per class (h27-31), operand hierarchies per slot |
| `sgx_isa.h` | the API: `struct sgx_isa_instr`, `sgx_isa_encode()`, `sgx_disasm()` |
| `sgx_isa_encode.c` | leaf selection for the generated encoder, the helpers the XML's `<map>`s call |
| `sgx_isa_disasm.c` | the generated decoder plus custom fields, setfc tracking, bracket tidying |
| `sgx_isa_asm.c`, `sgx_isa_asm_int.c` | the text notation into `struct sgx_isa_instr` |
| `sgx_isa_coissue.c` | co-issue for a compiler: what an fdual's two halves read and write (`sgx_isa_fdual_use()`), and the same-word races of fdual and efo (`sgx_isa_coissue_hazard()`) |
| `assembler.c`, `disasm.c` | `sgx-asm` and `sgx-disasm`, the command-line tools (`-Dtools=sgx`) |
| `sgx_isa_enums.py` | generates `sgx-isa-enums.h`: the opcode and operand-kind enums the encoder switches on, and the field-value enums |
| `tests/sgx_isa_test.c` | text -> struct -> words -> text round trip; checks expected words where a line gives them |
| `tests/tools_test.py` | the lists again through `sgx-asm` and `sgx-disasm` |
| `sgx2.xml`, `sgx2_*` | USSE2 (SGX544): see "USSE2 (SGX544): sgx2.xml" |
| `tests/*.txt` | the test lists (`gles2.txt`: the forms a GLES2 compiler emits; `int.txt`: the integer, fixed-point and dual-issue classes; `coissue.txt`: the efo control words and the other spellings of efo and fdual, as `a == b` lines, and the co-issue hazards; `reject` lines must not assemble) |

Generated: `sgx-isa.c` / `sgx-isa.h` (decoder), `sgx-isa-encode.h`
(encoder), `sgx-isa-enums.h`.

## Text notation

What `sgx_disasm()` prints and the assembler reads, one instruction per
line:

    [(pred)] mnemonic[.suffix...] operand, operand, ... [item item=value ...]

- **Bits.** l<n> is bit n of the low word, h<n> bit n of the high word; an
  instruction is stored low word first. h27-31 is the class.
- **Operands**, destination first: `r<n>` temporaries, `pa<n>` primary and
  `sa<n>` secondary attributes, `o<n>` outputs, `c<n>` hardware constants,
  `g<n>` special registers, `i<n>` internal registers, `idx<n>` index
  registers, `p<n>` predicates, `#<n>` immediates. An indexed operand is
  `bank[idx<k>+<off>]`, the offset always written. `-x`, `|x|` and `-|x|`
  are the float source modifiers. Under format select an F16 operand is
  `r<n>.f16.lo` / `.hi` and a C10 one `r<n>.c10`.
- **Predicate**: `(p0)`-`(p3)`, `(!p0)`, `(!p1)`, `(pn)`.
- **Items** in brackets are flags and fields; a field the text doesn't show
  holds its default. Bracket order doesn't matter, and any whitespace may
  come before `[`.
- Numbers are decimal; large immediates print in hex.

## Tests

`meson test --suite sgx` runs `sgx_isa` (with `-Dbuild-tests=true`):
every line of the lists is assembled, encoded, disassembled and compared
with its input, and a line that gives `; <lo> <hi>` must encode to those
words. `sgx_isa_tools` puts the same lines through `sgx-asm` and
`sgx-disasm`, as hex and as binary.

## Tools

With `-Dtools=sgx`, Mesa builds two command-line tools; both
only read and write files.

    sgx-asm [-c core] [-F fc] [-b | -L] [-o out] [file...]
    sgx-disasm [-c core] [-F fc] [-x] [-w] [file...]

`sgx-asm` assembles a whole file in one run, one instruction per line. It
writes one output per instruction, in order: `<lo> <hi>` in hex (the
default), the words in binary, low word first and little endian (`-b`), or a
listing of offset, words and disassembly (`-L`). Blank lines and lines
starting with `#` are skipped, and `;` starts a comment. An error is reported
as `<file>:<line>: <text>: <message>`, and the exit status is then 1.
`sgx-disasm` reads binary, or with `-x` the first two hex words of each line
(so the output of `sgx-asm` and of `sgx-disasm -w` read back). It prints the
text, or with `-w` the words and the text.
`-c` selects the core (545, the default), and `-F` the starting format
control (1 = C10, 2 = F16; 1 by default). Both tools follow `setfc` from
there.

## Cores

`ISA_GPU_ID()` (the encoder's `gen`, the decoder's `gpu_id`) is
`core * 100 + format control`, from `sgx_isa_gpu_id()`: the core's number in
the hundreds, so a `<gen>` range selects a core (`min="54500"
max="54599"` is SGX545), and the format-control bits in the low digits. The
root bitset carries SGX545's range, so a word for a core `sgx.xml` doesn't
describe doesn't decode, and `sgx_isa_core_supported()` refuses it.
`struct sgx_isa_fc` carries the core; 0 means SGX545. A field another core
encodes differently gets a `<gen>` range, or an override that reads
`ISA_GPU_ID() / 100`.

## isaspec features it relies on

Two isaspec behaviors that other descriptions don't use: `<param>`s on a
`<derived>` field of bitset type, and, when several `<override>`s define one
field, the encoder taking the first that holds (as the decoder does). See
below.

## How the XML is laid out

- Bit n < 32 is `l<n>`, bit 32 + n is `h<n>`.
- Each class is a bitset extending `#instruction` with its opcode pattern on
  bits 59-63; sub-ops are leaf patterns.
- **Operands.** A register operand's number, bank and extension bits are
  spread over the word (dst: l21-27, h0-1, h19). Each slot is one field per
  piece plus a `<derived>` field that joins them (`NUM | BANK << 7 | EXT <<
  9`) and is typed with an operand hierarchy (`#dst`, `#src`, `#src0`,
  `#dst1`) whose leaf patterns are the bank codes. A `MODE` parameter
  tells the operand how its number reads (plain, format select F16/C10,
  format control C10/F16): F16 numbers count halves (`r3.f16.hi`), C10
  numbers are flagged whole registers (`pa4.c10`), indexed operands shrink
  their offset to 3 bits under format select.
- **Split fields** (`h6-8, h24`, limm's three-part immediate, fmad16's
  src1 swizzle) are one field per range and a `<derived>` field for display.
  The encoder fills each range from its own `<map>`.
- **Defaults in the text** ("a field the text doesn't show holds its
  default") are enums whose default value displays as nothing, or `custom`
  fields printed by `sgx_isa_disasm.c` only when they differ.

## What isaspec can't express, and what is done instead

- **Fields made of several bit ranges.** One field per range plus a
  `<derived>` field of bitset type, which takes `<param>`s like a bitset
  field.
- **Several `<override>`s defining the same field.** The encoder takes the
  definition in the first override that holds, as the decoder does (an
  indexed operand under format select relies on it for its F16 flag).
- **Modal state outside the word.**
  - Format control (`setfc`): the encoder takes it as `struct
    sgx_isa_fc` and hands it to the XML's expressions in the low digits of
    `ISA_GPU_ID()` (bit 0 = C10 enable, bit 1 = efo F16 enable; see
    "Cores"). The disassembler and the tools track
    `setfc` in a straight line from the program-start state (they do not
    follow branches).
  - MOE state (`smlsi`, `smbo`, ...) and the repeat it drives: only the
    word's own fields (`moe`, `inc0-2`, `rpt`) are encoded. Which registers
    a repeated operand steps through is the compiler's business.
  - Dual issue: `fdual` is one 64-bit word, so it is one form with the
    primary and secondary ops as fields; nothing pairs two instructions.
- **"Any value but N" patterns** (movc's type 1-5 next to mov's 0;
  ssum16's format 0-2 next to ssum16i's 3): one leaf per value, with the
  value as a constant `<derived>` field for the display.
- **Internal registers in slots without an extension bit** become r(124 +
  n) in the encoder's glue (`SGX_DSTX`, `SGX_SRCX`, the src0 and 1-bit-bank
  leaf selection); the disassembler prints them as `r124`-`r127`.
- **Text-only details**: empty `[]`, the space before `[`, items printed
  only when non-default, hex for large immediates. isaspec strips leading
  spaces from field displays, so bracket items are space-separated in the
  XML and `sgx_disasm()` collapses the runs.

## USSE2 (SGX544): sgx2.xml

`sgx2.xml` describes the USSE2 classes the microkernel uses, from
[usse2-isa.md](../../../../docs/porting/cores/usse2-isa.md): test and
testmask (0x09, 0x0f), the bitwise classes (0x0a-0x0d), the vector move
(0x07), the select (0x05), the lowp classes sop2, the sop3 family, sopwm,
dot3/dot4 and fpma
(0x10-0x12, 0x18, 0x19), ima16, imae and
ima32 (0x14, 0x15, 0x1a), the texture read smp (0x1c), ld and st
(0x1d, 0x1e), and the special class's
nop, br, ba, lapc, wdf, emit, smlsi and limm (0x1f), and the single word
`00000000 fa440700`; and of the float classes, fma (0x00), the two-source
ops (0x01), the dot products (0x03), the scalar functions (0x06) and the
moves and color pack (0x08), as
[sgx2-float-classes.md](../../../../docs/porting/sgx2-float-classes.md)
plans them. It goes through the same
generators as `sgx.xml` (`sgx_isa_enums.py` with `--prefix sgx2_isa`) and
shares no bitsets with it. Its glue is `sgx2_isa.h` (`struct
sgx2_isa_instr`, `sgx2_isa_encode()`, `sgx2_disasm_one()`,
`sgx2_isa_asm_line()`), `sgx2_isa_encode.c`, `sgx2_isa_disasm.c` and
`sgx2_isa_asm.c`; the tools are `sgx2-asm` and `sgx2-disasm`
(`sgx2_assembler.c`, `sgx2_disassembler.c`), with sgx-asm's and
sgx-disasm's options except `-F` (`-c` takes 544).

The text notation is the one above. Where USSE2 differs from the SGX545:

- the bitwise classes write `rpt=n` (h12-15 = n - 1, up to 16) and have no
  `rcnt` or `mask`;
- br's target is 20 bits, -524288 to 524287; ba's 0 to 1048575;
- `ld` and `st` take `.q`;
- test's h12-15, whose meaning is unknown, is `h12_15=n`;
- test's sources and testmask's operands count bank r in register pairs
  (`r2` is field 1; "Register numbering" below);
- h18 is `end` in nop and emit, where the hardware confirmed it ends the
  program, and `end_guess` in the classes where it is still the candidate
  (limm, the bitwise and integer classes); nop takes `end_guess` too, as a
  second spelling;
- `emit.<t0..t3> src0, src1, src2 [nosched end n f10 f12 f13 f3_20 sa imm]`
  sends the task's result on, ending it where `end` is set. The target is
  h14-15, `end` h18 and `f3_20` l21 (sgx544-a31.md, "Hand-off: the PBE
  phase"), so the fields follow the SGX545's emit; all three source slots
  exist whatever the target, and `imm` is the 14-bit immediate l22-27, h3-8
  and h22-23 less h7, which is `sa`. A task's ending word names its target and flags: the vertex
  task ends `emit.t1 r0, #0, #0 [end f12 f3_20]` (`a0200000 fb275000`), the
  state task `emit.t1 o0, #0, #0 [end f3_20]` (`a0200000 fb2f4000`), and
  `f12` marks a vertex emit (sgx544-a31.md, "TA bring-up"). An event task
  starts a worker with `emit.t2 r0, r2, r4 [f12 f13 imm=2115]`
  (`00c00082 fb20b108`, usse2-isa.md "Settled on the hardware"). emit.t2's
  bank r fields count register pairs (usse2-isa.md "Round 3"): the control
  word, the program's address >> 4 and a third word the program reads as in0
  (b0-23) and in2 (b24-31), so the text names even temporaries and the
  assembler refuses odd ones. `sa` (h7, `fb20b188`) sends the emitted
  program's DOUTD words to the core's secondaries (sgx544-a31.md "Round 3");
  `imm` with its old bit 10 still assembles as `sa`;
- `ldr rD, #idx` and `str #idx, rS` are the core register accesses with an
  immediate word index (0-16383); `ldr`'s destination is one temporary
  (l21-27, sgx544-a31.md "ldr with a register index");
- `move[.x|.y|.z|.w] [slot=n ...]` (class 0x07) is the vector move: the
  destination output slot (l19-21; gl_Position 0, the varying writes that
  follow 1-4) and the source component select (l6 and h3), printed as the
  mnemonic suffix; the word carries no register number - the source's
  register never reaches it - and no write mask. The bits no varied value
  explains are raw fields named by their bits (`l7_8=n` ...), printed only
  when they differ from their usual value, the value of the smallest
  vertex program's word `83000000 38801521`;
- `smp.<dim>[.f16|.c10][.bias|.lod|.grad] dst, coord, state[, lod]` (class
  0x1c) is the dependent texture read: the coordinate, the texture state and
  the lod source count register pairs in every bank, and the destination
  too; with no lod mode the lod source is the unused pattern (the SGX545's,
  printed as part of the three-operand form); the state's numbering is not
  settled by any word seen (all are `sa0`). h1, h5-6 and h19-22 are never
  set in the words the page quotes, and h12-15 is open: they print as
  `h1=n`, `h5_6=n`, `h19_22=n` and `h12_15=n`, only when they differ from
  their usual value (0);
- the lowp classes - `sop2` (0x10), the sop3 family `sop3`, `sop3l`, `lrp1`,
  `sop3x` (0x11), `sopwm` (0x12), `dot3`, `dot4`, `dot3s`, `dot4s` (0x18) and
  `fpma` (0x19) - are the C10 fixed-point math, ported from the SGX545's
  layouts (usse2-isa.md, "The lowp classes"; every word the page quotes
  decodes with no unexplained bit). They carry no format control, so their
  operands print plain (no `.c10`) and read the number field whole: the
  page's word `b000004a 908079c2` is `sopwm pa0, pa0, sa74 [skipinv c1=s2a c2=zero]` here, where the
  SGX545 reads the same word under format select as `sa10.c10`.
  The operand selects print as `c1=`, `c2=`, `a1=`, `a2=` etc. with the
  `1-x` complement spelling; sopwm's write mask prints `mask=n` only when
  not all 16 lanes;
- `sel r<n> [items]` (class 0x05) is the select an if-converted `if`,
  `else` or `?:` needs after its testmask: l21-27 is the mask register,
  the condition and the destination, counting single registers (the field
  would need r252 for 126, past the end of a 128-register file), and it
  prints as `r<n>` (r124-r127 are the internal registers i0-i3). The
  comparison is not in the word - flipping the operator changes only the
  testmask - so the select carries no sign, zero or combine bit. The two
  value operands are not decoded (no sweep moved them), so their bits and
  the unknown halfword bits print as fields named by their bits
  (`l0_20=n` ...), only when they differ from their usual value - the
  value of the compiler's fif select `dfd41b85 28c40010`;
- `fa440700` is the word `00000000 fa440700`, spelled as its high word
  because what it does is unknown (an event task needs it between `emit`
  and `nop [end]` for the emitted task to start); it has no fields;
- `fma dst, srca, srcb, addend` (class 0x00) is dst = srca * srcb + addend
  over a **register pair**: lane 0 from each operand's first register, lane 1
  from its second (see "Register pairs" below);
- `fmul fadd fsub ffrc fdsx fdsy fmin fmax dst, a, b` (class 0x01, the sub-op
  l12-14; `fdp2` is sub-op 7, a.x *b.x + a.y* b.y, which no compiler emits) and `frcp frsq flog2 fexp2 dst,
  src` (class 0x06, the op h9-10), over register pairs too;
- `fdp3 fdp4 dst, A.sel, i<n>.order` (class 0x03) is the dot product of A,
  a register operand, with i0 or i1; `c03` is the class's other width
  codes (see "The dot products" below);
- `pck dst, xy.swizzle, zw` (class 0x08) packs a vec4 to 8-bit unorm, and
  `vmov` / `movi i<n>` move one, `movi` into the internal registers (see
  "The moves" below);
- a word of a class `sgx2.xml` doesn't describe is `unknown <lo>, <hi>`, the
  raw words in hex; `unknown` assembles such a word back, and is refused for a
  class that has forms.

The assembler refuses a number too wide for its field before encoding (the
generated encoder asserts on one).

### Register numbering: pairs or single

A register field counts either single registers (field n is rN) or
register **pairs** (field n is r(2n)), by class and by bank
(usse2-isa.md, "Register numbering by class", on the hardware). The text
always names the register the word reads or writes, so `r2` is field 1
where the field counts pairs, and the assembler refuses an odd register
there.

| class | bank r | other banks |
|---|---|---|
| fma, the two-source ops, the dot products, the scalar functions (0x00, 0x01, 0x03, 0x06) | pairs | pairs (o, pa, `b3_`; see below) |
| pck, vmov, movi (0x08), sources | pairs | pairs |
| pck, vmov, movi (0x08), destination | single (field 1 is r1; i0 is r124) | single |
| test (0x09), sources | pairs; it compares lane 0, r(2n), only | o single (field 1 is o1); pa, sa and the rest print the field |
| test (0x09), destination | the field (not known) | the field |
| testmask (0x0f), sources and destination | pairs | the field (not known) |
| ldr's destination | pairs | (r only) |
| smp (0x1c), every slot | pairs | pairs (the state slot is not settled: every word seen has field 0) |
| the lowp classes (0x10-0x12, 0x18, 0x19) | single (the number field reads whole; not tested on the hardware, so no format select applies) | single |
| sel (0x05), the mask register | single (the field is a plain r number; the page reads 126/125, which pair numbering cannot) | (no bank bits: the field is the whole register) |
| ima16, imae, ima32, the bitwise classes, limm, ld, st, str | single | single |

Under format select (test's `fmt`) the test classes keep the F16 / C10
numbering above; whether bank r counts pairs there is not known. Where
the table says "the field", the text prints the field's number, `pa3` for
field 3, because how that bank counts in that class is open.

### Register pairs (the float classes)

The float classes' operand fields are 6-bit pair numbers: pair n is the
registers 2n and 2n+1. The operand hierarchies `#pdst`, `#psrc` and
`#psrc0` (fma's srca, whose bank is one bit) take `NUM | BANK << 6`; the
bank codes are 0 r, 1 o, 2 pa (srca: 0 r, 1 pa), and code 3, whose meaning
is unknown, prints as `b3_<n>`. The text names the pair's first register,
so `r10` is pair 5, and the assembler refuses an odd register as it does
for `ldr`. It names what the word encodes: under a register window "bank r,
pair 5" may be where pa0 is (usse2-isa.md, "Ops on hardware"), and the text
still says `r10`.

- **A source** is a vector, `r10` (both lanes), or a broadcast of one of its
  registers, `r10.x` or `r10.y`: the vec flag clear, and the suffix the
  lane-select bit. `r10.vy` is a vector with its lane-select bit set: on
  the hardware, fma's srca then reads the pair's lane 1 in lane 0 and zero
  in lane 1, and srcb lane 1 in both. fma's addend has no lane-select bit,
  so it is `r10` or `r10.x`.
- **The destination** is `r10`, or `r10.x` / `r10.y` when the write mask
  (fma's h7-8) writes one lane only, and `r10._` when it writes nothing.
  The mask is `struct sgx2_isa_instr`'s `wmask`; the assembler sets it from
  the suffix.
- **Modifiers** are `-x`, `|x|` and `-|x|`. fma's product negate (h5) is
  written on srca; srcb has none, and `-` on it is refused.
- **Bits with no known meaning** are fields named by their bits, `h9_11=n`
  or `h14=n`, printed only when they differ from their **usual value**, the
  value every word usse2-isa.md quotes has. The encoder writes the usual
  value when the text leaves the field out (`struct sgx2_isa_instr`'s
  `unnamed[]` holds each as its value XOR the usual one, so a zeroed struct
  encodes the usual word). They are never pattern bits: a word with an
  unusual value decodes and assembles back.

fma's fields, and where they stand on usse2-isa.md ("fma on hardware",
"The fma's high bits", "Ops on hardware"):

| field | bits | text | status |
|---|---|---|---|
| addend, srcb, srca pair numbers | l0-5, l6-11, l12-17 | the operands | hardware |
| sela, selb | l18, l21 | srca's / srcb's lane select | hardware |
| destination pair | l22-27 | | hardware l22-24; l25-27 probable |
| banks | l28-29 addend, l30-31 srcb, h0-1 dst, h2 srca | `r`, `o`, `pa` | hardware |
| negadd, absadd, negprod, absb, absa | h3, h4, h5, h6, h18 | `-` and `\|x\|` | hardware |
| write mask | h7-8 | the destination's suffix | hardware |
| vec flags | h21 srca, h12 srcb, h15 addend | no suffix (vector) or `.x` / `.y` | hardware for h15; **probable** for h21 and h12 (both product sources were pair 0 on the hardware) |
| h13 | h13 | `h13` | moves one product source's lane 1; which is not known |
| unnamed | l19-20, h9-11, h14, h16-17, h19-20, h22, h23, h24-26 | `l19_20=n` ... | usual 0, h23 1 |

fma has no predicate, skipinv or nosched in the text: no bit of its word is
known to be one. Nor do the other float forms.

Class 0x01 (`fadd dst, a, b`: a op b) keeps fma's slots without srca, the
sub-op in srca's place:

| field | bits | text | status |
|---|---|---|---|
| a | l0-5, bank l28-29 | reads per lane: no suffix | hardware |
| b | l6-11, bank l30-31 | | hardware |
| sub-op | l12-14 | 0 `fmul`, 1 `fadd`/`fsub`, 2 `ffrc`, 3 `fdsx`, 4 `fdsy`, 5 `fmin`, 6 `fmax`, 7 `fdp2` | hardware for mul, add, min, max, fdp2, and frc on one word; probable for the derivatives |
| b's lane 1 | l18 | set: `b` (a vector); clear: `b.x` (lane 1 reads lane 0) | hardware |
| destination | l22-27, bank h0-1 | no suffix (no write mask is known) | hardware |
| negate b | h5 | `-b`; with the add sub-op it is `fsub` | hardware |
| unnamed | l15-17, l19-21, h2, h3, h4, h6, h7-8, h9-11, h12 ... h24-26 | `h9_11=n` ... | see below |

The quoted class-0x01 words differ in h2, h9-11, h12, h16-17, h18 and h21,
so for those there is no value every word has: the usual value is the
hardware probes' base word, `08a44185` (h2, h14, h18, h21, h23 = 1, h7-8 =
3, the rest 0). h3 changed nothing on the hardware; the compiler reads h6
as an abs, on a source the page doesn't name, so both stay unnamed.

Class 0x06 (`frcp dst, src.x`) reads one register of a pair and writes the
lanes its mask enables (all hardware):

| field | bits | text |
|---|---|---|
| write mask | l0-1 | the destination's suffix |
| src | l7-12, bank l30-31 | always `.x` or `.y` |
| src lane | h3 | `.y` when set |
| destination | l21-26, bank h0-1 | |
| op | h9-10 | 0 `frcp`, 1 `frsq`, 2 `flog2`, 3 `fexp2` |
| unnamed | l2-6, l13-20, l27-29, h2, h4-8, h11-22, h23, h24-26 | usual 0, h23 1 |

### The dot products (class 0x03)

`fdp4 dst, A.sel, i<n>.order` (usse2-isa.md, "The dot products on
hardware") sums the products A[sel k] * B[order k], four for fdp4 and three
for fdp3, into the lanes of the destination pair its mask enables. A is a
register pair and the next one (x, y from pair n, z, w from n + 1); B is an
internal register that a `movi` fills first. So the hardware probe is:

    movi i0, r0.xyzw, r2              ; 0f998002 40c00dbc
    fdp4 o0.x, r0.xyzw, i0.xyzw       ; 0011a200 18918081

| field | bits | text | status |
|---|---|---|---|
| A | l0-5, bank l30-31 | a pair source, `r0` | hardware for bits 0-1 and r; bits 2-5 and pa by the compiler |
| sel0-sel3 | l6-8, l9-11, l12-14, l15-17 | A's suffix, one letter per product: `x y z w`, `0` for zero (4); `5 6 7` print the codes never seen | hardware |
| B order | l18-21 | B's suffix, the table's lanes: `xxxx yyyy zzzz wwww xyzw yzww xyzz xxyz xyxy xywz zxyw zwzw yzxz xxyy xzww xyzx` for 0-15 | hardware |
| destination | l22-27, bank h0-1 | a pair | hardware l22-23, r and o |
| B | l28 | `i0` or `i1` | hardware |
| absa, the sum's negate | h5, h6 | `\|A\|`, `-A` (the negated sum is written on A) | hardware |
| mask | h7-8 | the destination's suffix, as fma's | hardware |
| absb | h14 | `\|i0.xyzw\|` | hardware |
| width | h20-22 | 0 `fdp3`, 1 `fdp4`; 2-7 are the class's other ops, `c03 ... [h20_22=n]`, with the dot's fields | hardware for 0 and 1 |
| unnamed | l29, h2-4, h9-10, h11, h12-13, h15, h16, h17-19, h23, h24-26 | `l29=n` ... | usual: h15, h16, h23 1, the rest 0 (the probe's word) |

### The moves (class 0x08)

`pck dst.mask, xy.swizzle, zw` reads a vec4 from two register pairs, x, y
from the first (l8-13, bank l30-31) and z, w from the second (l1-6, bank
l28-29), and writes each output lane k the input lane its select names
(l0 + l7, l16-17, l14-15, l19-20, written as the first source's suffix),
where the mask (h2-5, the destination's suffix: none for all four, `.xz`,
`._`) enables it. The destination (l21-27, bank h0-1) counts single
registers. `pck` converts to 8-bit unorm, lane 0 in the low byte
(hardware). `vmov` is the same word with h22 set; into r124-r127 it is
`movi i0`-`i3`, the move that fills a dot product's B (hardware for i0 and
i1). That h22 is the difference is a guess: the words also differ in l18
and h7-8, which are therefore per-form unnamed fields (l18 usual 1 in pck
and 0 in vmov, h7-8 0 and 3). The other unnamed fields are h6, h9-11
(usual 6), h12-15, h16 (set by broadcast swizzles and mediump packs), h17-21,
h23 (usual 1) and h24-26.

Tests: `tests/sgx2_isa_test.c` and `tests/sgx2_tools_test.py` over
`tests/sgx2/usse2.txt` (kept apart from the SGX545 lists): every word
usse2-isa.md quotes for these classes, with the page's own text where it
gives one, and the other fields of each form. A word the page ran on the
GPU carries `; hw:` and the result; a word built from the page's field
descriptions rather than quoted carries `; constructed:`. A quoted word of
a class with forms must not decode as `unknown`. `tools/isa/blind2.py` runs the
same round trip over a file of `<lo> <hi>` words and lists every word that
doesn't come back.

## Users

`src/sgx/compiler` encodes through this library: it fills a `struct
sgx_isa_instr` per instruction and calls `sgx_isa_encode()` at the
program-start format control (it emits no `setfc`).
`sgx_isa_fdual_use()` and `sgx_isa_coissue_hazard()` give a scheduler
the co-issue rules of fdual and efo.
