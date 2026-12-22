# SGX530: how the TA's state reaches the MTE (clean-room spec)

This page describes how the SGX530's TA is handed its state on the stock stack: the VDM
entries, the PDS programs those entries start, and the USSE task that passes the state block
to the MTE. It also covers the two closing updates that end a TA pass. It answers the
question [sgx530.md](sgx530.md) parks the TA on ("The TA stream": what the stock's state
task hands the MTE).

It is a clean-room spec. The facts were read from TI's SGX530 user space (DDK 1.14, the
SGX530 rev 1.2.5 build) and are written here in our own words as hardware behaviour. No
vendor code or tables are reproduced. Instruction words are given in our own USSE and PDS
notation ([ISA.md](../../ISA.md), [PDS.md](../../PDS.md)), as our disassemblers print them.

Each fact is tagged with how it is known:

| Tag | Meaning |
|---|---|
| **decomp** | Read from the vendor user space: what it builds for this core. Not yet run by us. |
| **capture** | Seen on an OMAP3630 board running the stock stack (the earlier observation-only captures, cited). |
| **hardware, open driver** | Confirmed with our own code on the board. |

## Summary

- The state block reaches the MTE **as data, in output registers**. A PDS program DMAs the
  block into the task's primary attributes. A USSE task copies them to `o0`… and ends with
  one state emit whose count is the block's exact size in dwords. Nothing in the hand-off is
  an address (decomp).
- That state emit, in our notation, is `emit.t1 o0, #n, #0 [end f3_20]`. Its first source
  names the **o bank** (bank-extension bit set), and **f3_20 is set**. It has no f10, f12
  or f13 (decomp).
- The stock never uses a state block over **24 dwords**. It pregenerates one copy task for
  each size from 1 to 24 (decomp).
- A TA pass ends with two DOUTA-fed updates, not DMA-fed ones. The first hands the MTE the
  two dwords `0x800, 0`. The terminate hands it `0x2000` and the **last tile's position**,
  `(tiles_x − 1) << 16 | (tiles_y − 1)` (decomp).

## 1. The VDM entries (decomp; the shapes match the capture)

The stock TA stream uses three kinds of PDS-program entry. Each is two words:

- **Word 0:** the PDS program's address as an offset from `PDS_EXEC_BASE`, in 16-byte
  units, ORed with the entry type in the high bits.
- **Word 1:** the data segment's size in 16-byte rows in b26-31, ORed with a fixed info
  pattern.

| Entry | Word 0 high bits | Word 1 (b0-25) |
|---|---|---|
| vertex secondary update | b30 | `0x16100` |
| state update, per draw (DMA-fed, §2) | b30 | `0x2a200`, ORed with the primary-attribute size in 4-dword units ((n + 3) / 4) and with a 0/1 that flips on every per-draw state update |
| state update, fixed (DOUTA-fed, §4) | b30 | `0x2c201` |
| terminate (DOUTA-fed, §4) | b30 and b29 | `0x2a201` |

After these comes the end word `0xc0000000`. A frame with no geometry, which is the stream
the capture read ([2026-11-30-0330](../../log/entries/2026-11-30-0330-sgx530-ta-stock-stream.md)),
has exactly these entries in order:

1. a vertex secondary update;
2. the fixed state update `{0x800, 0}`;
3. the terminate `{0x2000, last tile}`;
4. the end word.

Each entry's data is three rows, so word 1 is `0x0c016100`, `0x0c02c201`, `0x0c02a201` (the
captured words, **capture**).

The per-draw form's flipping bit lands in the same low field as the attribute size. For a
block of at most 4 dwords, the low bits are 1 either way. For larger blocks the flip shows.
What the bit means is not known (**?**).

## 2. The per-draw state update's PDS program (decomp)

Data and code are in the SGX530's 8-word interleave
(`sgx530-vendor-setup.md` (branch `wip/sgx530-frame5`) §2): DS0 words 0-7 in memory words 0-7,
DS1 words 0-7 in memory words 8-15. The data segment is three rows (12 words), and the code
follows it.

One DMA, for a block of up to 16 dwords and some sizes above that:

| Data word | Holds |
|---|---|
| DS0[0] | the state block's device address |
| DS0[1] | the DMA control word (below) |
| DS0[2], DS0[3], DS1[0] | the task's DOUTU words 0, 1, 2 |

The code is `doutd ds0[0], ds0[1]`, then `doutu ds0[2], ds0[3], ds1[0]`, then halt.

Two DMAs, when the block doesn't split evenly (17, 19, 23 dwords and so on):

- DS1[0], DS1[1] hold the second DMA's address and control. It loads the remainder after
  the first DMA's whole rows.
- The DOUTU words move to DS0[2], DS0[3], DS1[2].
- The code is `doutd ds0[0], ds0[1]`, `doutd ds1[0], ds1[1]`, `doutu ds0[2], ds0[3], ds1[2]`,
  then halt.

**The DMA control word:**

| Bits | Field |
|---|---|
| b0-3 | row width − 1, in dwords (at most 16) |
| b4-7 | number of rows − 1 |
| b8 and up | the first primary attribute written (0 for the state block) |
| b21-24 | row width − 1 again (the source stride, in dwords) |

The width is the largest value up to 16 that divides the block's size. If none does, the
width is 16, and the remainder goes in a second DMA to the next attribute (pa16, …). A
256-dword chunk is 16 rows of 16, which is the control word `0x01e000ff` with attributes at
pa0. This agrees with the vendor microkernel's control-block DMA in
`sgx530-vendor-setup.md` (branch `wip/sgx530-frame5`) §5 (`0x01e0003f`, 4 rows of 16).

**The launch (DOUTU) words for the copy task:**

- **Word 0:** USE code base 10 (the vertex code window), the in-window offset in the
  16-byte-unit encoding of `sgx530-vendor-setup.md` (branch `wip/sgx530-frame5`) §3, and
  **b21 set**.
- **Word 1 = 0. Word 2 = 0.** The copy task asks for no temporaries. On this core, a task's
  temporary count is word 1 b27-31 (low 5 bits) and word 2 from b0 (the rest), with word 2
  b5 set when there are any. This is how the stock fills them for programs that do use
  temporaries (decomp, from its shader launches).

## 3. The state-copy USSE task (decomp)

The task's whole program is:

1. `mov o0, pa0 [skipinv rcnt rpt=16]` for up to 16 dwords per instruction. Further
   instructions do `o16…`, `pa16…` for larger blocks. Each mov's repeat is the dwords left,
   up to 16, and the movs use `rcnt` with `skipinv`.
2. `emit.t1 o0, #n, #0 [end f3_20]`, where n is the block's exact size in dwords.

There is no prologue: no `phas`, no load, no predicate. The program is the movs and the emit.

Field by field, the emit is:

| Field | Value |
|---|---|
| target | t1 |
| first source | register 0 of the **o bank**, with the bank-extension bit (h19) set |
| second source | the immediate n (the dword count) |
| third source | the immediate 0 |
| f3_20 | set |
| f10, f12, f13, nosched | clear |
| end | set |

For a 16-dword block, the first instruction is the word pair `0xa0000000 0x28a1f001` and the
emit is `0xa0200800 0xfb2f4000`. For n dwords, the emit's low word is `0xa0200000 | n << 7`.

The stock pregenerates 24 of these programs, one per block size from 1 to 24 dwords, and
picks one by size. So no state block is ever larger than 24 dwords (decomp).

**Compared with vertex emits.** The stock's fixed-function vertex programs end with
`emit.t1 r0, #0, #0 [end f12 f3_20]`. That emit has f12 set, names the r bank, and has a
count of 0. So on this core, f12 is what tells a vertex emit from a state emit, and a state
emit names `o0` with the exact count (decomp).

**Compared with the open stack (dev, `SGXGEN_EMIT530=state1`).** Its state task has the same
movs and the same f3_20 emit, but its emit's first source is `r0` (bank-extension bit clear)
where the stock's is `o0`. Nothing else in the program differs. The open generator also
makes blocks up to 32 dwords, where the stock stops at 24. The stock form has never run under
the open microkernel.

## 4. The closing updates: pre-terminate and terminate (decomp)

These two updates hand the MTE a 2-dword block through DOUTA, not a DMA.

**The PDS program** (three data rows, 8-word interleave):

| Data word | Holds |
|---|---|
| DS0[0] | the block's first dword (the header) |
| DS0[1] | 0, the DOUTA control for pa0 |
| DS0[2] | the block's second dword |
| DS0[3] | 0x100, the DOUTA control for pa1 |
| DS0[4], DS0[5], DS1[0] | the DOUTU words |

The code is `douta ds0[0], ds0[1]`, `douta ds0[2], ds0[3]`, `doutu ds0[4], ds0[5], ds1[0]`,
then halt. The DOUTU words are those of §2 (code base 10, b21, words 1 and 2 zero). The task
is the 2-dword copy program of §3: `mov o0, pa0 [rpt=2]`, `emit.t1 o0, #2, #0 [end f3_20]`.

The two blocks, in stream order:

| Update | VDM word 1 | Dword 0 | Dword 1 |
|---|---|---|---|
| fixed state update | `0x2c201` | `0x800` | 0 |
| terminate (word 0 b29) | `0x2a201` | `0x2000` | `(tiles_x − 1) << 16 \| (tiles_y − 1)` |

The last tile is in 16-pixel tiles, rounded up: a 64×64 target gives `0x00030003`. When
the target changes size, the stock patches that dword in place and reuses the same program.

## 5. What this settles, and what it leaves open

- **The hand-off is data, not a pointer** (decomp). The MTE is meant to take n dwords from
  the task's outputs, starting at o0. A form in which the MTE reads o0 as an address is not
  the stock's. Our 2026-11-30 direct-mode run, which got the MTE signature and a DPM
  allocation ([2026-11-30-0730](../../log/entries/2026-11-30-0730-sgx530-ta-state-reaches-mte.md)),
  is the closest open-stack match.
- **Untested differences** between the stock's TA tail and ours, each a single-change test:
  1. the emit's first source in the o bank (§3);
  2. the fixed `{0x800, 0}` update before the terminate (§4);
  3. the terminate's second dword as the last tile, x in the high half (§4);
  4. the per-draw info word's flipping bit (§1).
- **The page-0 fault after the state** (2026-11-30-1330) isn't explained by anything on this
  page. Per render target, the stock also allocates, besides region headers and tail
  pointers:
  - a **special object**: a 512-byte block in the parameter-buffer heap holding a full-target
    object, with 1.0 depths and the target's far corner in 12.4 plus the 0x4000 bias;
  - a **macrotile last-region table**.

  These are given to the microkernel in the render details. Neither is written by the TA
  kick's host side, so they are candidates for what the TA reaches through page 0 (decomp
  for the allocations; what the hardware does with them is **?**). Topic 2
  (`sgx530-3d-setup-cleanroom.md`) covers the macrotile layout.

## Board captures that would confirm this

Observation only, on the stock stack. Each is one GPU-memory read during a TA with one draw:

1. The per-draw state update's PDS data rows and DMA control word (§2).
2. The copy task's two instructions, read at the DOUTU word 0 address (§3).
3. The terminate's data rows, checking the last-tile dword (§4).

None of them is needed to start the open-side tests above.
