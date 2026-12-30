# sgx2.xml: the float, vector and lowp classes (design)

This is the plan for describing the remaining USSE2 classes in
`mesa/src/sgx/isa/sgx2.xml`, so that `sgx2-disasm` prints them and
`sgx2-asm` and the compiler can emit them. Today every class it doesn't
describe decodes as `unknown <lo>, <hi>`.

The source is [usse2-isa.md](cores/usse2-isa.md), and only that page.

- Test words are the words the page quotes, as in `tests/sgx2/usse2.txt`
  today.
- The decoding tool's corpus (`tools/usse2/usse2dis/tests/known.txt`) and
  the lab outputs are research material. They are not inputs here.
- If a form needs a word the page doesn't quote, the page gets it first.

## Classes and order of work

Each phase is one commit: its bitsets, its glue, its test lines and its
README section.

| Phase | Class | Forms | Standing on the page |
|---|---|---|---|
| 1 | 0x00 | `fma` | hardware: operands, banks, modifiers, lanes, write mask, vec flags |
| 2 | 0x01 | `fmul fadd fsub ffrc fdsx fdsy fmin fmax` (sub-op l12-14) | hardware, except dFdx and dFdy |
| 2 | 0x06 | `frcp frsq flog2 fexp2` (h9-10) | hardware |
| 3 | 0x03 | `fdp3 fdp4` | hardware (dp4 on i0); other width codes unknown |
| 3 | 0x08 | `movi` (to i0-i3), `pck` (float to unorm8), `vmov` | pack and movi on hardware |
| 4 | 0x10-0x12, 0x18, 0x19 | `sop2 sop3 lrp1 sop3x sopwm fdot3 fdot4 fpma` | usse1-fit: the SGX545 layout |
| 5 | 0x1c | texture sample | after the 0x1c decoding job lands on the page |

Phase 4 copies `sgx.xml`'s SGX545 bitsets for these classes rather than
sharing them, as `sgx2.xml` shares nothing with `sgx.xml` today. It then
changes them where the page differs.

## Operands: register pairs

The float classes 0x00-0x03 and 0x06 address registers in **pairs**. A
6-bit number names pair n, which is registers 2n and 2n+1. An operand also
has a 1- or 2-bit bank: 0 is r, 1 is o, 2 is pa. A new operand hierarchy
handles them, `#pdst`, `#psrc` and `#psrc0` (srca's 1-bit bank),
alongside the existing `#dst` and `#src`.

The text names the **first register of the pair**:

- **A vector source** (vec flag set) is `r10`: both lanes, r10 and r11.
- **A broadcast source** (vec flag clear) is `r10.x` or `r10.y`, where the
  suffix is the lane select: one register, used for both lanes.
- **The destination** is `r10`, or `r10.x` / `r10.y` when the write mask
  (h7-8) writes one lane only. Mask 0 is `r10._`.
- **The assembler refuses an odd register,** as it does for `ldr` today.
- **Modifiers** use the existing notation: `-x`, `|x|`, `-|x|`. fma's
  product negate (h5) has no operand of its own; it is written `-` before
  srca, and the encoder moves it to h5. A separate `-` on srcb is refused
  (there's no bit for it).

The window note goes in the README, not the text. "Bank r, pair 5" is r10
in the text, even where the window makes r10 the pa0 slot. The text says
what the word encodes.

So the hardware probe word `00000000 00a09181` reads:

    fma o0, r0, r0, r0

That is o0 = r0 * r0 + r0, on the pair: lanes r0/r1 into o0/o1.

**As built (phase 1).** Three spellings the plan above doesn't give, for
words the page quotes or describes:

- **`r10.vy`, a vector with its lane select set.** The quoted words
  `00040040 00a09181` (F28) and `00a00040 00a09180` (G15) set sela or selb
  with the vec flag set, so the select isn't only a broadcast's lane. `.x`
  and `.y` stay the broadcasts; `.vy` is the fourth combination.
- **The addend has no lane select:** none is known, so it is `r10` or
  `r10.x`, and `r10.y` is refused.
- **Bank code 3 is `b3_<n>`.** The page names codes 0-2 only, but the
  compiler's fma low words carry 3 in the source banks (`e0004142`,
  `f0000145`), so the code decodes, under a name that claims nothing.

The write mask is `struct sgx2_isa_instr`'s `wmask`, which the assembler
sets from the destination's suffix. fma has no predicate, skipinv or
nosched in its text: no bit of its word is known to be one.

**As built (phase 2).**

- **Class 0x01 is `op dst, a, b`,** a in fma's addend slot and b in its
  srcb slot, with b's l18 as its vec flag (`b` or `b.x`). Its destination
  has no suffix: no write mask is known for the class. `fsub` is its own
  form (the add sub-op with h5 set), so `-` on fadd's or fsub's b is
  refused; the other sub-ops write h5 as `-b`. Sub-op 7, which no compiler
  emits, is `fdp2` (a.x *b.x + a.y* b.y; hardware, usse2-isa.md "fdp2").
- **Class 0x06 is `op dst, src.x`:** the source is always one register,
  so it always has a lane suffix.
- **Usual values where the quoted words differ.** Class 0x01's quoted
  words disagree in h2, h9-11, h12, h16-17, h18 and h21, so there is no
  value every word has. Those take the hardware probes' base word,
  `08a44185`, as their usual value; the compiler's words then print a
  few items (`[h9_11=7]`).

**As built (phase 3).**

- **Numbering first.** The hardware has since settled which fields count
  pairs (usse2-isa.md, "Register numbering by class"). The text names the
  register a field reaches: test's bank r sources and testmask's bank r
  operands count pairs (`r2` is field 1, and odd registers are refused),
  test's bank o counts single registers, and the pack's destination counts
  single registers while its sources count pairs. Where the page leaves a
  bank's numbering open (test's pa and sa, its destination), the text
  prints the field's number. The README's table lists every class.
- **Class 0x03 is `fdp3` / `fdp4 dst, A.sel, i<n>.order`.** The plan's
  operands don't fit the dot: its second operand is an internal register
  (i0 or i1, l28), not a pair, and it reads four lanes from two pairs. A
  is written as its first pair with four lane selects (`r0.xyzw`, `0` for
  the zero code 4); B as `i0` with one of the sixteen orders l18-21 picks
  (`i0.xyzw`). The sum's negate (h6) is written on A, `-r0.xyzw`, as fma's
  product negate is on srca. Width codes 2-7 are the class's other ops:
  they decode as `c03 ... [h20_22=n]` with the dot's fields rather than as
  `unknown`, as the class has forms.
- **Class 0x08 is `pck`, `vmov` and `movi`.** One layout, split on h22
  (clear in every pack, set in every move into i0/i1); a vmov into
  r124-r127 prints as `movi i0`-`i3`. Which bit makes the difference is a
  guess (the two kinds of word also differ in l18 and h7-8), and a vmov to
  another register was never seen. The sources are two pairs, the swizzle
  of the vec4 written on the first (`pck o0, r0.xyzw, r2`), and the
  destination's suffix is the four-lane mask h2-5.
- **Usual values per form.** l18 and h7-8 differ between the pack and the
  move, so each has a field per form (`C08P_`, `C08V_` in the XML),
  printed against that form's hardware word: the pack `001d8002 40800c3d`
  and the move `0f998002 40c00dbc`. Class 0x03's usual values are the
  probe's dot word `0011a200 18918081` (h15, h16 and h23 set).
- **Quoted low words.** The page gives some dot and move words by their
  low word only (E5-E7, F3); the tests pair them with the probe's high
  word and mark them constructed.

## Bits the page hasn't named

Every class keeps a few bits with no known meaning: fma's h9-11, h14,
h16-17 and h19-20, for example. The rule follows test's `h12_15=n` today:

- **Each unnamed range is a field printed as `hA_B=n`** (or `hN=n`),
  shown only when it differs from its **usual value**: the value every
  word on the page has. The encoder writes the usual value when the text
  omits it. A word with an unusual value still decodes and round-trips;
  it doesn't fall back to `unknown`.
- **Constants seen in every word** (fma's h23 = 1, say) are such fields
  too, never pattern bits. We don't know that they are fixed.
- **As built:** fma's are l19_20, h9_11, h14, h16_17, h19_20, h22, h23 and
  h24_26 (h19-26 split where h23 sits). `struct sgx2_isa_instr`'s
  `unnamed[]` holds each as its value XOR its usual value, so a zeroed
  struct encodes the usual word; the field and its usual value are named
  in `sgx2_isa.h` (`SGX2_ISA_C00_H23_VAL_USUAL`).

## Status in the text

The page marks each field hardware (C), compiler-only (probable) or a
guess.

- **Hardware and probable fields** print under their names. Their `<doc>`
  says which they are, and the README lists the probable ones per class.
- **Guessed fields** take a `_guess` suffix (`end_guess` today), so a
  listing shows at a glance what rests on a guess. When the hardware
  settles a field, the suffix goes, and the old spelling stays accepted
  for one phase.
- **fma's h13** (it moves a product source's lane 1; which source is not
  known) prints `h13` until a probe settles it.

## Glue

`struct sgx2_isa_src` gains the pair operand's state: `lane`
(none/x/y for a broadcast), `neg` and `abs`. Pair numbers are derived
from `num` in the encoder's maps, as `ldr` does now. `struct
sgx2_isa_instr` gains `wmask`. Named constants for the
class and sub-op codes go in `sgx2_isa.h`, following docs/NAMING.md.

## Tests

- **`tests/sgx2/usse2.txt`** gets a section per class. Each quoted word
  is listed with the page's text where it gives one, plus, for each form,
  one line per field value that isn't the default. The page's hardware
  words are marked `; hw` in a comment, with the value the GPU computed
  (e.g. `; hw: o0 = 12.0 for r0-r3 = 2, 3, 0.5, 5`).
- **The existing `sgx2_isa_test.c` and `sgx2_tools_test.py`** run the
  round trip.
- **New:** no word of a described class in the list may decode as
  `unknown`.

## Not in scope

- **The SGX545 file `sgx.xml`:** unchanged.
- **Scheduling, co-issue and timing:** the page has none of it yet.
- **The compiler's use of these forms:** that is the draw-path work after
  this.
