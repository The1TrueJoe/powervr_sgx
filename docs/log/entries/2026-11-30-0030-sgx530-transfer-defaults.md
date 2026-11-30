# SGX530: the PBE transfer as the default, and where its stray pixels come from

**2026-11-30, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-11-29-2345](2026-11-29-2345-sgx530-host-triangle-every-tile.md).

## The transfer path's SGX530 defaults

`sgxtex` gains a core flag, `sgx530`. `powervr_sgx_blit` sets it for core 0x0112. Every
change is behind it, and the SGX545's words are byte-identical (`sgxtex_test`'s output
matches dev's).

| what | the SGX545 | the SGX530 |
|---|---|---|
| PBE word 1 | `(h−1) << 16 \| (w−1)` | `(h−1) << 12 \| (w−1)` |
| PBE word 2 | the pitch in b16-27, write enable b15 | b15 only |
| the pitch | in word 2 | `pitch/2 − 1`, the emits' third operand (r0) |
| the end-of-tile program | `phas`, then r0-r3, `emitpix2` ×2 | r0 the pitch, r4-r7 the words, **`emitpix1`**, then `emitpix2` with the sideband (0x204) |
| the end-of-tile task's temporaries | 4 | 8 (it uses r0-r7) |
| the background's PDS control word | 0x00030001 | 0x10030001 (`PDSTASK` 8) |
| the end-of-tile tile word | the SGX545's | the SGX535's (`-G`'s, now the default here) |
| the ptoff event's task | the emit task | `ptoff [end]` |
| the blit's built-in clear shader | `limm o0, #c` | `limm r0, #c` (below) |
| the blit's copy shader | `mov o0, pa0` | `mov r0, pa0` |

The driver already writes 0xa64 = 0x4ffe for the SGX530 (7d80f6f6, 2026-11-26). The modules
these runs loaded predate it, so they passed it with `probe_xfer=11,0x4ffe`, which writes the
same command word. The CI's other module set for this board is built for the kernel in its own
artifact, not the board's running one ("invalid module format"). The driver default itself wasn't loaded here.

**Result (C):** `powervr_sgx_blit -c` (64x64, 16 tiles) completes with no other probe flag:
3822 to 3880 of 4096 pixels right, the rest stray (below). Before, the same clear stalled
after its first tile. About one run in five still times out after two tiles (470 pixels).

**The copy doesn't work yet**: 0 of 4096 pixels right, with the copy shader's `mov o0, pa0`
changed to `mov r0, pa0` on this core as well. Texture sampling (the copy's DOUTT) hasn't
been tried on the SGX530.

## Every host-PB image so far relied on the probe page (C)

The 11-27 finding holds: a pixel task's `limm o0, #c` makes requestor b1 read the address c,
masked to 28 bits. For our green 0xff00ff00 that's page 0x0f00f000. Every bring-up run since
11-26 mapped a page there (`probe_kpage`), filled with 0x0e900000 + 0x100·i.

**The stray words in the host-PB images of 11-29 were that page's contents:** 0x0e93c000,
0x0e93c100, 0x0e93d500 are its words 0x3c0, 0x3c1, 0x3d5. Without the page, `limm o0` faults
at 0x0f00f000.

The register bank doesn't matter for what reaches the tile: r0 or pa0 work as well as o0, and
only o0 is read as an address. So the SGX530's built-in clears now write r0.

## The stray pixels that remain (C)

With r0 (or pa0), 216 to 274 pixels of the 4096 are wrong. They're:
- in the same places inside every tile (top rows, a diagonal);
- off by a few dozen from run to run;
- values like 0xf83fffff, 0x00208200, 0x0ec10000 and 0x0f002000, which our microkernel holds
  in its own registers (a mask in `k_transfer`, the 0xa74 image, the event kicker).

So the PBE reads output slots that hold another task's register values. These don't change it:
- the pixel task's temporaries (`-t 8`);
- `PDSTASK` 4, 8 or 16, and `USETASK` 2 or 3. 12 blocks, and `USETASK` 0 with 1 block, time out;
- `DMS_CTRL` at the stock's values (0x09bf8200, 0x05208200);
- `EVENT_PIXEL_PDS_INFO`'s SD bit (0x4fff). Its PNS bit off (0x4bfe) stalls after one tile;
- `skipinv` off (`limm r0, #c [end]` stalls after a few tiles).

`limm o0` with the page mapped gave 9-16 stray pixels instead. That fits a race between the
pixel tasks' writes and the end-of-tile emits, with the b1 read slowing the pixel task down.
A test with a delay before the emits needs a looping end-of-tile program in a code object of
its own. Thirty-two `nop`s overrun the 128-byte slot.

## Next

- **The stray pixels:** the delay test, then what orders the end-of-tile emits after the
  tile's pixel tasks.
- **The copy:** a copy shader that writes r0, then texture sampling (DOUTT) on this core.
- **A design for a host-tiled 3D path:**
  [sgx530-host-tiling.md](../../porting/cores/sgx530-host-tiling.md) (for Joseph to decide on).

## 01:00-02:00 UTC: the fragment output convention (C)

**The 0xa64 default, loaded.** On modules built from dev (`powervr-sgx-omap3630`), plain
`powervr_sgx_blit -c` completes with no probe flag at all: 3844/4096, three runs of three.

**The stray pixels come from one output partition.** The bad pixels are in tiles 0, 3, 6, 9,
12 and 15: every third tile in render order, where the other ten are exact. The period
follows `DMS_CTRL`'s pixel-partition field:

| 0xa74 b22-24 | bad tiles |
|---|---|
| 2 or 3 | every tile |
| 4 | every second |
| 7 (ours) | every third |

So the tiles rotate through output partitions, and partition 0 is the one with stale words,
the values our microkernel's `k_transfer` computes. A pixel task's r0 or pa0 "reaching the
tile" was the temporaries aliasing the other partitions, not an output.

**o0 is the output.** The SGX535's own default fragment program is
`sop2 o0, pa1, pa0 [skipinv end]` (img-sgx's captured frame, L). Ours as
`limm r1, #c; or o0, r1, r1 [skipinv end]` writes **4096/4096 pixels right**, every partition
included.

But the read at the colour's address (requestor b1) still happens. It doesn't depend on any
of these:
- the end-of-tile program (it happens with `nop [end]` too);
- the pixel-event program (a bare DOUTU);
- DOUTU word 1 (0, 4, 0x10);
- `PIXELBE` (0x400) b8;
- `USE_MOE`, `USE_CTRL`;
- the microkernel's EDM temporaries (its launch with 32 instead of 0 changes nothing;
  reverted).

Until it's understood, the SGX530's built-in clears stay on r0 (no fault, partition 0 stale).
o0 is the convention, and the b1 read is what's left in its way.

**The copy** with the SGX535's texture words now times out where it finished with nothing.
Those changes stay out of this PR until it works:
- word 0 without the SGX545's stride bits;
- type 3, the linear form;
- DOUTI 0x0c00f900;
- TEXDEP;
- DOUTU word 1 without punch-through.

## 02:00 UTC: what the b1 read isn't (C)

With the o0 clear (4096/4096 right), the job still faults at the colour's address (requestor b1).
After it:
- `EVENT_STATUS` b18 (end of render) is pending and unhandled;
- the driver has reset once.

These don't move it:
- `USE_LD_REDIRECT` (0xa04) at a mapped address;
- `USE_CTRL`'s REGBOUND_ZERO;
- `EVENT_OTHER_PDS_INFO`'s OBUFFER_REQD, written by the microkernel before the kick (it reads back
  unchanged, so this one is inconclusive);
- **the microkernel's temporaries from `phas.i`**: its entry is `phas.i #0, #0`, and `#8` (32
  temporaries) changes nothing.

With the colour's page mapped, the job completes normally. In earlier runs, the stray words in
partition-0 tiles were that page's contents. So on this core a partition-0 tile's pixels are
read from memory at an address taken from o0. Whether the stock stack ever does that, or what
allocates that partition, is the next question.

## 03:00 UTC: one cause for the strays and the fault (C)

Partition 0's stale words include 0x0f003000, 0x0f003100 and 0x0f002000. Those are the
microkernel's control-block base (r17) and its neighbours: **the microkernel's temporaries
and pixel output partition 0 are the same storage.** Two symptoms follow from it:
- with an r0 shader, the microkernel's register values are what the PBE writes for
  partition 0;
- with an o0 shader, the pixels overwrite the microkernel's registers. `k_transfer` kept
  loading through r17/r1 after it started the 3D (the CCB advance and the idle check), so
  those loads read the colour as an address. That's the b1 fault.

**The fix ([#113](https://github.com/The1TrueJoe/powervr_sgx/pull/113), the SGX530's
microkernel):** advance the CCB first, start the 3D last, end the task. With the clear as
`limm o0, #c [skipinv end]` (now the blit's SGX530 default), plain `powervr_sgx_blit -c`:

| microkernel | 8 runs |
|---|---|
| the branch's | o0: a fault on every run |
| kick last | **7 runs 4096/4096**, no fault; 1 stall after 2 tiles |

Other microkernel tasks can still touch partition 0 now and then: 2 of another 8 runs had
8-9 stray words in partition-0 tiles.

The clear's `phas` and `skipinv` matter: `phas` + `limm o0` without `skipinv` gave 3 of 6
exact, plus one stall and one fault.

These don't change the remaining stall, at the point where the ISP and TSP are still clocked:
- the end-of-tile program from pa via DMA (img-sgx's SGX535 form);
- 4 or 8 temporaries for the end-of-tile task;
- `CACHE_CTRL` partitions.

The SGX530's built-in clear and copy go back to o0; the r0 variants are dropped.

## The TA with the microkernel out of the way (C)

The same reasoning applies to the TA. `do_ta` returns (`lapc`) after the TA kick, and its
caller goes on loading through r17. A scratch microkernel that ends its task right at the TA
kick changes the pointer-mode recipe (11-27) from a hang to **a fault at 0x00000000,
requestor b1**, with the same image otherwise.

So with the microkernel quiet, the TA's reader takes an o0 that holds 0 as an address. The
state task wrote its block's address to o0, so the reader looks at a different output
partition than the one the state task wrote. The 11-15 value-mode fault at 0xd000 (the
block's first word, 0xd4c3) has the same signature.

Next for the TA: which partition the state task's o0 lands in, against the one the MTE
reads. Then the same kick-last change in `do_ta`'s callers.

## The TA, revisited (C)

`do_ta` returns to `k_ta`, which only restores its link register and goes to the same CCB
advance and idle check as the transfer. So ending the task at the TA kick (scratch) is a fair
"microkernel quiet" test. It suggests a reading of the 11-15 to 11-27 TA results:
- **"The MTE takes the state task's o0 as an address" was most likely the microkernel.**
  - In value mode, the state task's o0 (the block's first word, 0xd4c3) overwrote a
    microkernel register, and a microkernel load then faulted at 0xd000.
  - In pointer mode, the overwrite was a valid pointer (the block), so no fault: the
    microkernel went wrong and the TA hung.
- **With the microkernel quiet, the pointer-mode TA faults at 0 (requestor b1).** The fault
  stays at 0 when the DMA'd pointer moves (`SGXGEN_STATE_PTR_ADD`). So whatever reads there
  isn't reading the state task's o0. The state task's conditional load is skipped (p0 is
  false), so it does only `mov o0, pa0` and the emit.
- **Vertex partitions don't change it.** `DMS_CTRL` b25-27 at 3 holds and faults the same;
  1 or 0 time out with no MTE signature (no state task). 4 doesn't stick (b27 reads back 0).
  The stock's TA value is 0x083f8200; its 0x23c matches ours (0x1a2).

Next for the TA:
- a real kick-last `do_ta`, so the CCB advance also happens before the kick and the frame can
  complete;
- then what reads 0 with the microkernel quiet: the state DMA's destination (pa0), against the
  MTE's own fetch.

## The TA, corrected (C)

The "microkernel quiet" image above was flawed. **Ending the microkernel's task within a few
instructions of the TA kick stops the VDM from issuing the state task.**
- With it, even the known `emit.t3` control (which faults at the PDS base when the state task
  runs) gives the same fault at 0. That fault at 0 came from the early end, not from the TA.
- After 32 register reads before the end, the control faults at the PDS base again: the state
  task runs.

With that delay, the microkernel stays quiet for the rest of the TA, and the pointer-mode
recipe **hangs exactly as on 11-27**:
- the VDM is past its first block;
- no MTE signature;
- no DPM page.

So microkernel clobbering isn't what stops the TA, and neither is the DPM context: 0x630 = 5,
the stock's value during its TA, changes nothing. The state task runs, but its emit never
reaches the MTE. That's where the TA stands.

The stock's TA-start registers (11-20 capture) against ours, apart from layout:
- 0x250 (the MTE's sample positions): stock 0x88, ours 0;
- `DMS_CTRL`'s 4 vertex partitions (ours doesn't keep b27);
- the DPM thresholds and free lists, whose values differ with the PB size;
- 0x804, 0xa00, 0xabc, the event-PDS words.

The earlier statement that the 11-15 value-mode fault at 0xd000 was the microkernel's own load
is still plausible, but this image can't test it.

## The stall, more data (C)

On the kick-last microkernel (#113), plain `powervr_sgx_blit -c` in a later batch was
pixel-exact on 6 of 12 runs. The failures nearly always stop at **512 pixels, two tiles**.

| change | 12 runs (6 for the temporaries) |
|---|---|
| none | 6 exact; the rest 512, as stalls or faults |
| only end of render among the PDS events (`probe_a58`) | the same |
| end-of-tile words DMA'd into pa0-pa3, pitch as `#31` (no temporaries, `-t 0`) | **11 of 12 stop at 512** |
| the same with 4 temporaries (`-t 1`) | 2 of 6 exact |
| the same with 8 temporaries (`-t 2`) | none exact (256 or 512) |

So the end-of-tile task's resources move the stall, but not monotonically, and the batch-to-
batch variation is large: 7 of 8 exact earlier against 6 of 12 here. The two-tile point fits
the third tile being the first to wait on a partition the first two tiles' end-of-tile tasks
should have freed. Open.

## The stall was the pixel partitions (C)

`k_transfer` ORs the transfer command's 3D field into `DMS_CTRL` b22-26. The driver sent the
SGX545's 0x07c00000, so the SGX530 ran its transfers with **7 pixel partitions** (and 3
vertex). The kick-last microkernel with 0xa74 written after the transfer setup (scratch), 10
plain `-c` runs each:

| 0xa74 | pixel partitions | stalls | runs |
|---|---|---|---|
| ours, 0x07e08200 | 7 | about 1 in 2 to 1 in 8 | many |
| 0x09bf8200 (the stock render's) | 6 | 2 | 10 |
| 0x093f8200 | 4 | 0 | 10 |
| 0x08ff8200 | 3 | 0 | 20 |
| 0x08bf8200 | 2 | 0 | 10 |
| **0x06e08200** (3 vertex, 3 pixel) | 3 | **0, and 10/10 pixel-exact with no fault** | 10 |

The driver now sends 0x06c00000 on the SGX530, which gives 0x06e08200 with the init's 0x208200.
That value with 4 vertex partitions (0x08ff8200 and the others above) also had occasional
faults at the colour's page after a complete image. 3 vertex partitions had none in its 10.
Each run was the first transfer after a module load: later transfers hang (2026-11-30-0500).

## `DMS_CTRL` b27 during the TA (C)

The microkernel's `CR_PWRLOG` snapshot shows 0xa74 = 0x083f8200 (4 vertex partitions) at the TA
kick. It reads 0x003f8200 at the hang: **b27 is cleared while the TA runs**, with the
microkernel quiet. 2 and 3 vertex partitions are kept. With 4 in place at the start, the TA
still hangs. So the missing b27 is a symptom, not the cause.

## The copy (C)

- With the clear's `limm o0` shader in the copy's place, the copy job completes.
- With `mov o0, pa0`, it hangs, even with no DOUTI/DOUTT at all.

So on the SGX530 a pixel task that reads pa0 waits for primary-attribute data, and a texture
issue's result never arrives there. The SGX535 texture words (img-sgx), TEXDEP, the SGX535
DOUTI and no `phas` don't change that. That's the TAG and iterator side, not yet brought up on
this core.

**With the driver change on CI-built modules and the plain sgx530 microkernel (#113):** 0xa74
reads 0x06e08200, and plain `powervr_sgx_blit -c` is 10 of 10 with no stall and no fault: 8
pixel-exact, 2 with 7-8 stray words in partition-0 tiles (the residual microkernel overlap).

## `mov` hangs on the SGX530 (C)

- A pixel task's `mov o0, pa0` hangs the transfer, with or without a texture issue.
- `or o0, pa0, pa0 [skipinv end]` in its place completes.
- `mov o0, r1` timed out the same way in the clear tests.

The SGX535's own fragment program uses `sop2`, not `mov`. The TA's state task copies its
words with `mov o0, pa0`, but replacing that with `or` (the patch confirmed by an `emit.t3`
control) doesn't unblock the TA. The copy, with `or` and the texture on, still times out:
the texture issue's result never arrives.
