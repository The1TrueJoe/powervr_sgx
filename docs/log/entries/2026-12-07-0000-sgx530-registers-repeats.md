# SGX530: a pixel task's registers come from its pixel size; repeats step every operand

**2026-12-06, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-12-06-2100](2026-12-06-2100-sgx530-fmad-mask.md).

## Four registers, then wrap (C)

A program that writes r<n> with `limm` and reads it back with `or o0`, with r0 loaded first:

| object's pixel size (control word b0-6) | r4 | r8 | r16 | r24 |
|---|---|---|---|---|
| 1, 2, 3, 4 | r0's | r0's | r0's | r0's |
| 5, 8 | own | r0's | r0's | r0's |
| 16 | own | own | r0's | r8's |

So a pixel task's temporaries come from its pixel size, in fours. Register numbers wrap
modulo that.

The DOUTU count (word 0 b24-31) doesn't grant them, from 4 to 24. Neither does any single bit,
or pair of adjacent bits, in the DOUTU's three words (word 0 from b19, words 1 and 2 all). A
few of those bits reset the GPU, and word 0 b5-6 move the code fetch.

That explains two earlier findings:
- **The end-of-tile program's `limm` words landing in other tiles' pixels** (2026-12-01):
  its r4-r7 weren't its own.
- **Every hwt result using r4 and up in the first pass** (2026-12-05), and the two open
  items of 2026-12-06. `mov r4, r3` reading 2.0 was r0's leftover, and the repeat result
  was r0-r3.

The hwt530 hook now sets the flat objects' pixel size to `SGX_HT_HWT_TEMPS` (16).

## The suites again, 16 registers (C)

| | same as the SGX545 | different | not written | hung |
|---|---|---|---|---|
| first pass (4 registers, 2026-12-05) | 431 | 258 | 52 | 6 |
| SGX545 words, 16 registers | 482 | 202 | 60 | 3 |

Raw results are in `tools/isa/hwt_out/sgx530/results-psize16*.txt`.

What's left:
- **p12 (efo, fdual): 104 differ.** Still the biggest unknown.
- **p3 (scalar ops): 26 differ.** These are the sub-op aliases.
- **p4: 28 differ and 25 aren't written.** fminmax/fmaxmin, and fmad16 without h21.
- **p6 (sop2 on C10): 8 differ.**
- **p7, p10: 24 differ** (F16 numbering and test format select).

## Repeats (C)

With h21 set and h12-15 = count - 1, `fmad r12, r0, r4, r8` (count 4, r0-3 / r4-7 / r8-11)
gives r12-r15 = r0*r4 + r8 lane by lane, in every variant. That's the SGX545's
`inc0 inc1 inc2` (or `moe`) result. The SGX545's h8/h14/h15 increment bits don't pick
operands on the SGX530: h14-15 are part of the count. A repeat that steps only some of its
sources has no SGX530 form; it has to be split.

## The SGX530 rules a compiler needs, so far

| rule | from |
|---|---|
| hw0/2/3/4: h21 set (a count), h12-15 = count - 1, h8/h14/h15 clear | 2026-12-06, this entry |
| repeats only where every operand steps; others split | this entry |
| fmin(a, b) = hw3 sub 0 on (-, a, b), fmax(a, b) = sub 1 on (-, a, b) | 2026-12-06 |
| no sqrt, sin, cos: lower them (rcp/rsq/log2/exp2 only) | 2026-12-05 |
| mov's mask nonzero (the SGX545's forms already carry one) | 2026-12-06 |
| the object's pixel size covers the program's temporaries | this entry |

## Next

- **Whether the primary attributes share that allocation with the temporaries**, i.e.
  whether r0 is pa0. A compiled program reads its varyings from pa.
- **An unpacked float iteration.** 2026-12-01 had one delivering 0; that may also have been
  the pixel size.
- **efo and fdual,** with registers that are real now.
- **Then the compiler:** an SGX530 option applying the rules above, and the SGX530's PDS side
  for a compiled program.
