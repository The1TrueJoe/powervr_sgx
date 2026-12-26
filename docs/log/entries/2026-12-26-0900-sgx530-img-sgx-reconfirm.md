# SGX530: facts taken from img-sgx, re-confirmed or dropped

**2026-12-26. Docs and comments only; the evidence is the board runs and dEQP results the
repo already holds.** img-sgx (a public SGX535 driver, read for reference on 2026-11-27)
cites a vendor header by line number, so it stops being a source. The 2026-11-27 to
2026-12-01 log entries that quote it stay as history. This entry lists what each place that
took a fact from it now rests on.

| where | fact | now |
|---|---|---|
| STATE.md "SGX530 discard" | DOUTU word 1: b24-25 punch-through mode, b0 valid, b1-11 phase 1's entry | b24 = 1, b0 and the entry (0x16) are in the capture; our encoding from word 0's b8-18 passes all 26 dEQP-GLES2 discard cases on the board (dev run, 2026-12-21). Mode 2 is open |
| STATE.md "SGX530 discard" | the program's form: no phas, pcoeff first, atst8 on sa3 and sa4 | board evidence (the same 26 cases). That the depth plane must not be in pa0 is untested and open |
| sgx530-host-tiling.md | ISP word A's fields | depth compare, depth write and pass type are the SGX545's fields and work (dEQP-GLES2 fragment_ops depth, stencil and blend cases pass in lp, t519 and gate-lz); the tag-write bit is untested and open |
| sgx530.md "DPM init" | INIT once after the TA list load, in img-sgx's order | a tried probe, no effect on the hang (C); attribution dropped |
| sgx530.md "stream and state task" | its forms match ours word for word | dropped (a claim about the source). The probe knobs and the board's hang and fault stay (C); b31 stays a knob |
| sgx530.md "PBE writes a tile" | DOUTU word 2 b28 for the end-of-tile task | board (C, log 2026-11-27-0900: b28 enables the write, the SGX545's b23 stops it) |
| sgx530.md "PBE writes a tile" | the emit form with first immediate 16 needs no mapped page | board (C, log 2026-11-27-1000) |
| sgx530.md "end-of-tile DMA" | the PBE words DMA'd into pa0-pa4 | board (C, log 2026-12-01-1000: limm copies lost tiles, the DMA form comes out exact) |
| sgxtex.c | twiddling the whole level; the texture words; the primary program; the end-of-tile word; the PBE DOUTD | board (C): transfers, copies, mipmaps and the texture size cases come out exact; the end-of-tile word is log 2026-11-27-0900 |
| mkusse.py | the one-emit state copy (`=state1`) | a parked probe (C), attribution dropped |
| sgx_frame530.c | the tile word; the texture words | board (C), "SGX535's" dropped |

Not changed: the TI header facts (their own source), the facts from poulsback (MIT, a
separate source, linked where used) and the SGX530 stock's captures.

Nothing was probed again: every fact that code uses is backed by a board result above, and
the three that no run backs are now open questions, not claims.
