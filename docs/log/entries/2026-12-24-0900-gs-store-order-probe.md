# Does a draw see the stores of the draw before it?

**2026-12-24 09:00-09:55 UTC. A CE5300 board on its normal boot (kernel 7.3.3,
the open microkernel), this branch's `sgx_hwt` (CI kits of 7e6f19da and
7b403b32). Under the box lock and the GPU lock. Two probe bugs faulted the GPU
(below); the driver's reset recovered both, once on its second microkernel
start, and the board ended healthy.**

## Why

docs/GL3.md "Geometry shaders on the GPU" runs a geometry shader as two draws:
a pass that `st`s each primitive's output vertices into slots, then a draw of
the slots. The draw must see the pass's stores. Whether a later draw in the
same TA kick does was not measured.

## How

`tools/isa/hwt_gs_order.py` writes the tests. The first draw (`vs`) stores
each vertex's (x, y, index) at `BUF + 12 * index`. The second (`vs2`), in the
same kick, reads them back: `ld_*` with `ld.a.d` in its program, `fetch_*`
through its PDS vertex fetch from the buffer (the pass-through draw's path).
It stores what it got where `dump` prints it. The slots start as
(-2, -2, index), so a stale read shows as `c0000000 c0000000`. `slow_*` puts
40 ALU instructions before the first draw's stores. Sizes: 3, 48 and 192
vertices. `sgx_hwt -f MS` (new) submits the first draw as a job of its own
before recording the second, waiting up to MS ms for it when MS > 0.

## Results

| test | one kick | `-f 0` | `-f 2000` |
|---|---|---|---|
| ld_3 | 3 of 3 stale | fresh | fresh |
| ld_48, ld_192, ld_slow_192 | fresh | fresh | fresh |
| fetch_3 | 3 of 3 stale | fresh | fresh |
| fetch_48 | 30-32 of 48 stale | fresh | fresh |
| fetch_192 | fresh | fresh | fresh |
| fetch_slow_192 | 184-191 of 192 fresh | fresh | fresh |

Every store landed in every run. `-f 0` held on three more runs of ld_3,
fetch_3, fetch_48 and fetch_slow_192.

- **One TA kick gives no order.** The second draw reads fresh data only when
  enough vertices lie between a store and its read; the fetch, which runs
  ahead of the program, needs more than `ld`. The 192-vertex runs pass by
  distance, not by a guarantee (one slowed fetch run still missed some).
- The `ld`/`st` bits `f2_2` and `f2_3` (on the stores, and on the loads) and
  `idf [drc=0 path=0]` / `path=1` with a `wdf` after the stores: no change.
- **Separate jobs give order, with no CPU wait.** `-f 0` (submit, don't wait)
  is as good as `-f 2000`.

So a geometry pass goes into a job ahead of the scene's: one pre-pass job a
flush for all its geometry draws.

## Pitfalls hit

- `-t 1` (a TA kick every draw) is a no-op on powervr_sgx: the kernel
  interface has no TA-only kick, so `ta_split` stays 0. The first "control"
  runs were one kick like the rest.
- In `sgx_hwt` vertex programs only r0-r3 are an instance's own: the first
  version computed slot addresses in r4, got another instance's value, and
  page-faulted (twice, at 2 GB off and at 0). With r1-r3 every address came
  out right.
