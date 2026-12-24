# SGX530: where its USSE and PDS instructions differ from ISA.md and PDS.md (clean-room spec)

[ISA.md](../../ISA.md) and [PDS.md](../../PDS.md) describe the SGX545. The SGX530 (rev 1.2.5,
the "USSE and its code base" section of [sgx530.md](sgx530.md)) shares the family, and our
compiler emits the SGX545 forms for it, with SGX530 exceptions in
`mesa/src/sgx/compiler/usse1/sgx_compile.c` and `mesa/src/gallium/drivers/sgx/sgx_program.c`. This
page lists what the stock SGX530 stack shows about where the two instruction sets differ:
- instructions and modifiers that exist on one core only;
- field widths (repeat counts, register numbers, immediates, predicates);
- the texture-sample forms and their limits;
- the emit and end forms;
- the PDS;
- what the stock avoids, or always pairs, which hints at a hazard.

The TA finish and the per-task resources (temporaries, partitions) are covered by other pages
and are left out here.

It is a clean-room spec. The facts come from TI's SGX530 user space (DDK 1.14, the build for
SGX530 rev 1.2.5): its GLSL back end (the USSE encoder of the shader compiler library), the
transfer-queue programs pregenerated in the services library, the programs the GLES driver
builds at run time, and the microkernel in the init library. They are written here in our own
words as behavior. No vendor code, tables or offsets are reproduced. Instruction words are
given in our own notation, as our disassembler (built from `sgx.xml`) prints them.

| Tag | Meaning |
|---|---|
| **decomp** | Read from the vendor user space: what it emits or builds for this core. Not yet run by us. |
| **public header** | The Dual MIT/GPLv2 register headers and kernel module of the PowerVR DDK. |
| **capture** | Seen on an OMAP3630 board running the stock stack (the earlier observation-only captures). |
| **hardware, open driver** | Confirmed by our own code on an OMAP3630 board (the ISA.md "SGX530" notes and their logs). |
| **open source** | Read from our own driver's source, not run for this question. |

Each fact also says how sure it is: **high** (read directly, in several places that agree),
**medium** (read once, or inferred from a strong pattern), or **low** (inferred only).

Each delta is marked:
- **confirmed**: the stock emits it (the form is in stock SGX530 code or in what its
  encoder writes);
- **inferred**: follows from what the stock does or never does, but no stock word shows it
  directly;
- **unknown**: the stock does not settle it.

## Summary

1. **The encoding space is the SGX545's.** Every word of the stock's pregenerated SGX530
   pixel programs (about 800 words in 55 programs) decodes as an ISA.md form with no unexplained
   bit. The differences are in what some fields mean, not in the opcodes or operand slots
   (decomp, high).
2. **The float classes use the hw 1 repeat form, with no per-source increments.** Every stock
   single float operation, move and pack has h21 clear and the write mask 1 in h12-15, never
   the SGX545's "h21 = moe, h12-13 = count" form. This matches the board result already in
   ISA.md (confirmed; decomp, high).
3. **src0 has a negate bit and an abs bit, in h7 and h8.** The stock encoder writes a two-bit
   source modifier for src0 of the three-source float forms into h7-h8, in the same order it
   uses for src1 (negate, then abs) in h5-h6. Our board test found that h7 negates src0. So h8
   is very likely src0's absolute value, and the SGX545's h8 (inc2) does not exist here
   (h7: confirmed, hardware and decomp; h8 = abs: inferred, decomp, medium).
4. **min/max take two sources.** The stock encoder gives the hw 3 forms two operands, in the
   src1 and src2 slots, as the board found (confirmed; decomp, medium).
5. **The texture sample:**
   - The stock encodes 1D, 2D and 3D/cube samples, each with no LOD, a bias, a replaced LOD
     or gradients, and with F16 or C10 coordinates.
   - Its encoder has no way to set PCF (h5/h6) or the return selects `.rdata`/`.rinfo`
     (h14/h15).
   - On revisions up to 1.2.5 it refuses a repeated sample: a sample is always one write
     with mask 1. On 1.3.0 it may repeat one.

   (decomp; high for the forms, medium for the revision rule.)
6. **Backward branches.** The stock's only backward `br`s, in a transfer program, hold the
   offset as 12-bit two's complement, with l12-17 zero. The SGX545 field is 18-bit signed. So
   either the SGX530 reads 12 bits or its program counter wraps within a 4096-instruction
   window (inferred; decomp, medium).
7. **Calls.** The stock microkernel makes every call with `ba ... [link]` (absolute), about
   360 of them, and never with `br ... [link]`. ISA.md's board subset lists "call"
   (`br [link]` + `lapc`) among the forms that did not match on the SGX530 (inferred).
8. **Emits.**
   - `emit.t0` goes to the pixel back end, with three register sources and a 14-bit
     sideband immediate.
   - `emit.t1` goes to the MTE: src0 names the first output register and src1 holds the
     dword count as an immediate. The SGX545's assembler puts the count in the `n` field.
   - `emit.t2` appears only in the microkernel.

   (decomp, high.)
9. **The optional classes.** No stock SGX530 program uses fmad16, efo, fdual, three-source
   min/max, F16 format select or `setfc`.
   - The shader compiler has encoders for efo and fmad16, but its target description for the
     SGX530 sets only one of the 20-odd optional-feature flags the compiler tests.
   - No fdual encoder was found.
   - Whether the stock GLSL compiler ever emits efo or fmad16 for this core is not
     established (decomp: high that they are unused in the pregenerated programs; low on the
     compiler).
10. **Present and used on the SGX530:**
    - the sop2/sop3/sopwm blend ops on U8 operands;
    - pck with `scale`;
    - the FIR op `firv` (hw 17, which the SGX545 compiler never emits);
    - movc on u8 and i32;
    - byte loads from a lookup table;
    - bitwise ops writing an index register;
    - writes to `g0`;
    - `lock`.

    Output registers up to o126 are named, and predicates p0-p3 are all used (decomp, high).
11. **PDS.** The opcodes and the MOVS/DOUT layout are PDS.md's. The stock's 2-D DMA form puts
    the row length at word 1 bit 21, where PDS.md's unconfirmed 2-D form has bit 22. A
    conditional TST appears (decomp, medium to high).
12. **Hazard hints.**
    - A run of two or three `firv` is preceded by `nop [nosched]`; a run of three also
      starts with a no-schedule `firv`.
    - A sample repeat is barred on rev 1.2.5 by a per-revision flag.
    - Three more per-revision flags gate checks in the memory, sop and test encoders; what
      they guard is not established (decomp, medium).

## 1. Sources and method

- **The pregenerated pixel programs.** The services library carries the transfer queue's
  USSE programs as data: blits, color conversions, blends, logic ops, a palette lookup, a
  filtered YUV path, and a 500-instruction sub-twiddle routine. They are hand-written for
  this core and assembled by the vendor. Each was decoded with our disassembler built from
  `sgx.xml` (SGX545 forms).
- **The microkernel**, in the init library, decoded the same way (it is integer and control
  code).
- **Run-time programs** that the GLES driver builds word by word: the state-copy tasks, the
  vertex emit, and the end-of-tile and end-of-render programs.
- **The shader compiler's USSE encoder.** The library is generic code with one target
  table. It lists SGX530 revisions 1.2.0, 1.2.1, 1.2.5 and 1.3.0. Each revision has a
  per-revision flag word, and all of them share one feature description. The encoder
  functions for the sample, float, efo, special and branch forms were read for the bits
  they set.

A field's meaning on the SGX545 comes from ISA.md. A delta is called confirmed only when
stock SGX530 code or the stock encoder sets the field that way.

## 2. The encoding space (decomp, high)

All of the pregenerated programs decode with no unknown word and no unexplained bit.

| Used by the pregenerated programs and the microkernel | Used by neither |
|---|---|
| fmad, fsubflr (as `fract`), frcp, flog2, fexp2 | fadm, fmsa, fdp/fddp, fdsx/fdsy, fminmax/fmaxmin |
| mov (with and without a repeat), movc (`.z.u8`, `.z.i32`) | fmad16, efo, fdual |
| pck (`f32.u8`, `u8.u8`, `u8.f32`, `u16.f32`, with `scale` and lane selects) | F16 format select (h22) in any float op |
| test (`xor`, `and`, `fsub`) | `setfc`, C10 operands |
| and, or, xor (and `.inv`), shl, shr, with rotated 16-bit immediates | the SGX545's `inc0-2` repeat selects |
| imae (`.sgn`), ima16 | `phas`, `atst8`, `depthf`, `pcoeff` |
| sop2, sop3, sop3l, sopwm | smp with a LOD, PCF or return select |
| firv (hw 17) | |
| smp (`.2d`), ld (`.a.b`), wdf | |
| limm, br, ba, nop, lock, emit, lapc, savl/setl, ldr/str (microkernel) | |

So no opcode or slot layout of these classes moved on the SGX530. A few fields mean
something else, or are missing (sections 3-7).

## 3. The float classes

### Repeat and write mask (confirmed; decomp, high)

- Every single float operation in the stock programs (fmad, fsubflr, frcp, flog2, fexp2) has
  h21 clear and h12-15 = 1, a write mask of one. Every move and pack does the same.
- The GLES driver's state-copy task is a move with h21 set and h12-15 = count − 1. It copies
  up to 16 registers in one instruction and splits longer blocks in two. So the count field
  is 4 bits (1-16) on the SGX530, as in ISA.md's hw 1 form.
- This is the hw 1 form of ISA.md applied to hw 0-4, and it matches the board result there:
  h21 is a count, and with h21 clear h12-15 is the write mask.
- The stock never repeats a float operation over some sources only, and no word sets h8,
  h14 or h15 as a source-step select.

Our compiler on the SGX530 sets h21 with the count instead of the write-mask form (open
source; `encode_ins`). The board shows that both forms work for a single operation (ISA.md
"SGX530").

### Source modifiers (h7 confirmed; h8 inferred)

- For the three-source float forms, the stock encoder writes three two-bit source-modifier
  fields:
  - src2's in h3-h4;
  - src1's in h5-h6;
  - **src0's in h7-h8**.

  (decomp, medium.)
- ISA.md has h5 = −src1 and h6 = |src1|, and the encoder fills all three fields from the
  same kind of value. So the low bit of each field is the negate and the high bit is the
  absolute value. That makes h7 = −src0 and h8 = |src0|.
- The board already shows h7 negating src0 on the SGX530 (ISA.md "SGX530", 2026-12-10). On
  the SGX545, h7 is |src0| and src0 has no negate bit.
- For the two-source forms the stock writes the first source's modifiers into h5-h6 and the
  second's into h3-h4, as ISA.md says for the SGX545.

Our compiler avoids src0 abs on the SGX530 by taking max(x, −x) into a register first (open
source). If h8 is |src0|, one instruction and one temporary per use can go.

### min/max (confirmed; decomp, medium)

The stock encoder gives both hw 3 sub-ops two operands, which it places in the src1 and src2
slots. That is the board result: sub 1 = max(s1, s2), sub 0 = min(s1, s2), s0 unused. A
clamp therefore needs two instructions on this core. Our compiler already does this.

### hw 1 source formats (decomp, medium)

The stock encoder sets the scalar functions' F16 source bit (h7), C10 source bit (h8),
channel (h3-4) and F16 destination (h2), as in ISA.md. Whether the stock ever produces F16
or C10 scalar sources for this core is not established. The board found sqrt, sin and cos
(sub-ops 4-6) aliased to rcp, rsq and log2 (ISA.md). No stock program uses them.

## 4. Moves, pack, bitwise, test and integer forms (decomp, high)

- **Index registers from a bitwise op.** A transfer program builds an index with `and idx1,
  r0, #15` and then reads `mov o0, sa[idx1+4]`. That is a bitwise op writing the index bank,
  where ISA.md only names ima16/imae, and an indexed secondary-attribute source.
- **A special register written.** The sub-twiddle routine flips `g0` with `xor g0, g0, #1`.
  It spins while `test.xor.ne p0, g0, g17` holds, emits, then flips `g0`: a turn-taking
  between the core's two pipes (inferred). It also picks a path on `test.and.ne p0, #1, g17`.
  So g17's low bit tells the two pipes apart, as ISA.md reads the SGX545's g17 (likely the
  pipe, four values).
- **Output registers up to o126** are named, in the sub-twiddle routine's permutations of
  the output buffer. The full 7-bit o numbering is in use.
- **Predicates:** the microkernel uses p0-p3, `!p0` and `!p1`, and predicated `limm`. The
  four-predicate file and limm's own predicate field are as on the SGX545.
- **Blend and color ops** (sop2, sop3, sop3l, sopwm) run on plain register operands, read
  as U8. No stock program sets format control. Whether the SGX545's C10 format control
  exists here is not shown; the board found C10 operands and `setfc` not matching (ISA.md).
- **firv** (hw 17, runs of one to three with coefficient selects 0, 1, 2) does the
  YUV-to-RGB conversion. ISA.md has its fields from the SGX545's assembler, and the stock words fit
  them.
- **Immediates:** 7-bit in the ALU source slots, 16-bit with rotate in the bitwise forms,
  and 32-bit in `limm`, as on the SGX545.

## 5. The texture sample

### Forms (decomp, high)

- The stock encoder writes the sample's dimension in h10-11 (1D, 2D, 3D/cube) and its LOD
  mode in h8-9 (none, bias, replace, gradients). All twelve pairs exist.
- It also writes:
  - an F16 coordinate (h3) or a C10 coordinate (h4);
  - a destination in r or pa (h7);
  - the predicate, skipinv (h23), sync-start (h20) and no-schedule (h22).

  All as in ISA.md.
- The stock transfer programs' samples are `smp.2d dst, coord, sa0` with mask 1. They carry
  no skipinv, and each is followed by a `wdf` before its result is read.

### What the stock cannot encode (decomp, high for the encoder, medium for the hardware)

- **No PCF** (h5, h6). The encoder never sets either bit. A depth compare is done in the
  program, as our compiler does on this core.
- **No return select** (h14 `.rdata`, h15 `.rinfo`). The encoder never sets them. On the
  SGX545 they share h12-15 with the mask.

That the encoder lacks them suggests that the SGX530's sample unit has no such modes. It
does not prove it.

### Repeats (decomp, medium)

- On revisions 1.2.0, 1.2.1 and 1.2.5 the encoder requires a sample to have no repeat and
  mask 1. The rule is keyed to a per-revision flag that 1.3.0 lacks. On 1.3.0 a repeated
  sample is encoded with h21 and the count in h12-15.
- ISA.md says the SGX545 assembler accepts no sample repeat at all. Our compiler emits
  none.

So the rule only matters if someone adds sample repeats: on rev 1.2.5 they look like an
erratum (section 10).

## 6. Flow control

### Backward branches (inferred; decomp, medium)

- The only backward `br`s in stock SGX530 code are in the sub-twiddle routine:
  - a spin loop back one instruction;
  - a loop back 18 instructions.
- Both hold the offset as 12-bit two's complement: l0-11 = 0xfff and 0xfee, and l12-17
  zero. Read as ISA.md's 18-bit signed field, those would be forward jumps of 4095 and 4078,
  far past the end of the program.
- So on the SGX530 either the offset field is 12 bits (with its sign at l11), or the
  program counter wraps within a 4096-instruction window.
- Our compiler writes ISA.md's 18-bit form, so a backward branch sets l12-17 too (open
  source). If the hardware reads 12 bits, the result is the same. If those bits mean
  something else here, the loop breaks.
- Forward branches of more than 2047 instructions are open either way.

### Calls (inferred)

- The microkernel calls with `ba target [link]` about 360 times. It returns with `lapc`,
  and nests calls with `savl`/`setl`. It never uses `br [link]`.
- The shader compiler's branch encoder can set the link bit (h9) on either form. Which form
  its calls use is not established.
- The board subset in ISA.md lists "call" (hwt_p7's `br #3 [link]` ... `lapc`) among the
  forms that differ on the SGX530.
- Our compiler emits no calls. The open microkernel calls with `ba [link]` (open source).

## 7. Emit and end forms (decomp, high)

| Use | Form, in our notation | Compared with ISA.md (SGX545) |
|---|---|---|
| Pixel back end, end of tile | `emit.t0 r0, r1, r0 [imm=<sideband>]`, then `emit.t0 r2, r3, r4 [end]`, the five PBE words loaded with `limm` before | Same target; three register sources and the 14-bit immediate |
| Pixel back end, end of render (transfer queue) | one `emit.t0 r0, #0, r0 [end imm=4]` after `limm r0, #0` | as above |
| Sub-twiddle store | `emit.t0 r0, r1, #0 [imm=16]` followed by a `nop`; the last one `emit.t0 r0, r3, #0 [end f3_20]` | f3_20 on a t0 emit |
| State block to the MTE | `emit.t1 o0, #n, #0 [end f3_20]`, n = the block's dwords, 1-24 | The count is src1's immediate and src0 names o0. The SGX545's t1 forms use src1/src2 and the `n` field with f10/f12/f13 |
| Vertex output to the MTE | `emit.t1 r0, #0, #0 [end f12 f3_20]` | f12 kept, f3_20 added |
| Microkernel | `emit.t2 r20, r18, r16 [f12 f13 imm=…]` | t2 with three register sources |
| Punch-through off | `ptoff [end]` alone | as ISA.md |

- Programs that end on an ALU op set h18 (`end`) on it, as on the SGX545. The transfer
  programs end on `mov o0, … [end]`, `pck … [end]`, `sop2 … [end]` or a bitwise op.
- [sgx530.md](sgx530.md) already records (hardware, open driver) that t2 and t3 start a PDS
  fetch and that the MTE takes the task's o0 as the state block whatever the emit names.

## 8. The optional classes

| Class or mode | Stock SGX530 programs | Stock compiler | Board (ISA.md "SGX530") | Delta |
|---|---|---|---|---|
| fmad16 | never | has an encoder (hw 6) | swizzles differ | unknown whether it exists; avoid |
| efo | never | has an encoder (hw 7, repeat up to 4) | differs | unknown; avoid |
| fdual | never | no encoder found | differs | inferred absent |
| F16 format select (h22) | never | can set it when a source is F16 | `.f16` sources gave the SGX545's results with h21 set | unknown for the stock; the board result stands |
| C10 / `setfc` | never | not read | differs | unknown; avoid |
| three-source min/max | never | two-source only | two-source | confirmed absent |
| per-source repeat steps | never | | absent | confirmed absent |

- The compiler's SGX530 feature description sets a single optional-feature flag. Every
  other flag the compiler tests is clear for this core.
- Which flag gates which class was not traced. The low score is consistent with a core that
  lacks most of the SGX545's optional forms. It does not prove that any one is missing.

## 9. The PDS

| Item | SGX530 stock | PDS.md (SGX545) | Status |
|---|---|---|---|
| Opcodes and MOVS/DOUT layout | DOUTA, DOUTD, DOUTU, AND, OR, XOR, TST, BRA, HALT, all in PDS.md's encoding (microkernel entry and event programs, GLES state programs) | same | no delta (decomp, high) |
| TST with a condition | a TST that runs only if p0 (condition 0) is in the event program | TST examples all have condition 7 | form seen (decomp, high); the condition field is PDS.md's |
| Data interleave | 8 dwords | 2 dwords | known: public header (no `PDS_DATA_INTERLEAVE_2DWORDS`), hardware, open driver ([sgx530.md](sgx530.md)) |
| 2-D DOUTD word 1 | row length − 1 in bits 0-3 (at most 16), rows − 1 in bits 4-7, destination at bit 8, row length − 1 again from **bit 21** | the unconfirmed 2-D form has it at bit 22 | delta (decomp, medium); the stock picks the row length as the largest divisor of the size up to 16 |
| DOUTU word 0 | code offset in bytes, bits 3-14 at 7-18, bit 15 at bit 4; bit 21 set on stock tasks | 8-byte units at bits 4-21; temporaries in bits 24-31 | known (hardware, open driver; PDS.md) |
| DOUTU temporaries | word 1 bits 27-31 and word 2 | word 0 bits 24-31 | known; see `sgx530-edm-partitions-cleanroom.md` |
| DOUTI layout | sample set in bits 0-3 (15 = none), USE issue in bits 12-15, last sample bit 11, last iteration bit 25 | sample set + 1 in bits 0-4, last sample bit 30, last iteration bit 29 | known (capture; hardware, open driver: `sgx_program.c` `ht_finish_fs`) |
| PDS pipes | not given | 2 (a feature the header sets for the SGX545 only) | public header |

## 10. What the stock avoids or pairs (hazard hints)

| Pattern | Where | Reading |
|---|---|---|
| `nop [nosched]` before every run of two or three `firv`; in the three-long runs the first `firv` is no-schedule too | the filtered YUV transfer programs | The firv of a run likely share accumulator state, and the scheduler must not split them (inferred; decomp, high for the pattern) |
| Never a repeated sample on revs up to 1.2.5 | the shader compiler's sample encoder, keyed to a per-revision flag | likely a hardware erratum on those revisions (inferred; decomp, medium) |
| Three more per-revision flags (set for 1.2.0-1.2.5, clear for 1.3.0) gate checks in the memory-load encoder, the sop-family encoder and the test encoder | shader compiler | errata workarounds; what each guards was not decoded (unknown) |
| Single operations always in the write-mask form (h21 clear, mask 1) | every pregenerated program and the microkernel | The vendor's habit. Both forms run (hardware, open driver) |
| A `nop` after a mid-program `emit.t0` | the sub-twiddle routine | may let the PBE emit drain before the next output-register write; seen once (low) |
| `wdf` between every `smp` or `ld` and the first use of its result | all programs | as on the SGX545 (no delta) |
| Leading `nop`s in transfer programs | most transfer programs | slots the transfer queue patches at run time, not a hazard (decomp, medium) |

## 11. Revisions

- The shader compiler knows four SGX530 revisions: 1.2.0, 1.2.1, 1.2.5 and 1.3.0.
  - The first three share one per-revision flag word.
  - 1.3.0 has only one of those flags.
  - All four share the same feature description.

  (decomp, high.)
- The kernel header lists the same two errata for every SGX530 revision from 110 to 130
  (public header, [sgx530.md](sgx530.md)). The compiler-side flags are separate from those.
- So the ISA deltas in sections 2-9 are the same for every revision. Only the errata-keyed
  rules (the sample repeat, and the three unknown checks) depend on the revision.

## How this compares with our compiler (open source)

| Delta | Our compiler on the SGX530 today | Agrees? |
|---|---|---|
| hw 0-4 repeat is h21 + count; no per-source steps | sets h21 with the count; splits partial repeats | yes |
| src0 negate in h7, abs (likely) in h8 | avoids h7, takes \|x\| into a register | safe; one instruction lost per src0 abs |
| two-source min/max | two-source forms; clamp in two | yes |
| no sqrt/sin/cos sub-ops | lowered | yes |
| no fmad16, efo, fdual, F16 format select, C10 | refused | yes |
| no PCF, no return select | compares in the program; no `.rdata`/`.rinfo` | yes |
| no sample repeat on 1.2.5 | none emitted | yes |
| backward `br` offset: 12 bits in stock code | 18-bit signed, so l12-17 are set on a backward branch | **open** |
| calls with `ba [link]` | no calls | n/a |

## Deltas most likely to affect our compiler's output today

Each item has the board test that would settle it. All run as `tools/isa/hwt530.py`
fragment programs on an OMAP3630 board, which end `mov o0, rN [mask=1 end]` and read the
pixel.

1. **Backward branch offset width.** Our loops encode `br #-n` with l12-17 set. The stock
   writes only l0-11.
   - Test: a loop of five trips that adds 1 to a register, closed once with `br` l0-17 =
     0x3fffd and once with 0x00ffd.
   - Read the count in each case. Add a forward `br` of 2100 instructions over a filler of
     `nop`s, to see whether forward offsets past 2047 work.
2. **h8 as src0 abs.** If true, our max(x, −x) workaround can go.
   - Test: `fmad o0, src0, c52, c48` with h21 set (count 1), src0 = −3.0, and h8 alone,
     h7 alone, then h7 + h8.
   - Expect 3.0, 3.0 (already shown for h7), and −3.0 if h8 is abs and h7 negate.
   - Repeat on fadm and fmsa.
3. **`br [link]` against `ba [link]`.**
   - Test: hwt_p7's `call_lapc` with the call as `br #3 [link]` and as `ba #<abs> [link]`,
     with the same `lapc` return.
   - If only `ba` works, the link bit or the saved address differs for relative branches.
     Any future call support then uses `ba`.
4. **smp with PCF or a return select.** Not emitted by us. A board test prevents a future
   regression: a 2D depth texture sampled with h5 set, then h14 set, compared with h5/h14
   clear.
   - If the pixel is unchanged, the bits are ignored.
   - If the task hangs or changes, record the result.
5. **The write-mask form for singles.** Our encoder's h21 form works, so this is no defect.
   - Test: the stock form (h21 clear, mask 1) for frcp, fmad, mov and pck, to confirm that
     they give the same words.
   - Check also that a mask of 3 on fmad with h21 clear writes two registers from one
     source set. This decides whether masked partial writes, which the SGX545 lacks, are a
     cheap way to write vec2 results here.

Once a result is in, the encoding fact goes into ISA.md's per-class "SGX530" notes and
through the blind encoder check (`tools/isa/blind.py`), as the SGX545's facts did.

## Not established

- Whether the SGX530 hardware has fmad16, efo, fdual or C10 format control in any form. The
  stock pregenerated code never uses them, and which of the compiler's feature flags gates
  each was not traced.
- What h8 does in the three-source float forms on the hardware (inferred to be |src0|).
- Whether the `br` offset is 12 bits, or 18 bits with a wrapping program counter, or
  something else in l12-17.
- Why `br [link]` did not match on the board, and whether the stock GLSL compiler's calls
  use `ba` or `br`.
- What the three unknown per-revision flags guard in the memory, sop and test encoders.
- Whether a repeated sample really misbehaves on rev 1.2.5, or whether the rule is only
  the vendor's caution.
- Whether the SGX530 sample unit has PCF or the raw-data and info return modes.
- The meaning of f3_20 on `emit.t0` and `emit.t1`, and of the `emit.t2` flags in the
  microkernel.
- Whether masked partial writes (h21 clear, mask other than 1) behave on every float class
  as on hw 1.
