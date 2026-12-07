# SGX530: constant-color blends

**2026-12-07, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-12-07-0800](2026-12-07-0800-sgx530-stencil.md).

The SGX545's constant-color epilogue (STATE.md "Constant-colour blending") reads the blend
color, packed BGRA8, from sa2 and works in r0 and r1. It runs on the SGX530 unchanged, given
two things:
- **sa2.** A compiled program's secondary task loads its constants into sa9 and up. For a
  constant-color blend it starts at sa2 instead: the packed color, six zero words, then the
  constants at sa9 as before (`sgxws_ht_prog.sa_base`). The object control word's b18-21
  still size the secondaries from sa0.
- **r0 and r1.** The pixel size covers the primary attributes and the temporaries (2026-12-07-0400),
  so it grows to at least two temporaries. Over 16 registers, such a draw is refused with a
  warning.

`ff530`, every pixel of a 32x32 pbuffer, with a fixed program and with a compiled one:

| test | pixels off |
|---|---|
| CONSTANT_COLOR, ONE_MINUS_CONSTANT_ALPHA (color 0.5, 0.25, 1, 0.5) | 0 |
| CONSTANT_ALPHA, ZERO for RGB; ONE, ZERO for alpha | 0 |

The other 16 tests (blend, mask, depth, stencil) stayed at 0. There were no GPU resets.

## dEQP-GLES2 (C)

The same runner as 2026-12-05-0300, `fragment_ops`:

| group | cases | Pass, before | Pass |
|---|---|---|---|
| blend | 1,060 | 548 | 1,060 (one after a reset) |
| all of `fragment_ops` | 1,923 | 1,206 | 1,718 |

`blend` is all there. The 12 non-constant cases that failed in 2026-12-07-0600 (`reverse_subtract`
with `SRC_ALPHA_SATURATE`, the two mixed equations) pass now too. Why they failed then isn't
known: they run in the same process as the constant-color cases, which were refused then.

One case had a GPU reset, the rare stall, and its frame was redrawn.

What's left in `fragment_ops`:
- `random` (100) and `interaction` (99): image compare failures with no refusals. They
  aren't looked into yet; scissor, not applied on this core yet, is one candidate.
- `scissor` (4).
