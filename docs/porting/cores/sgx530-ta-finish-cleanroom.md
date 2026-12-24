# SGX530: from the TA kick to TA finished (clean-room spec)

This page collects what the stock stack does on the SGX530 between a TA kick and the TA
finished event: what the host sets up for a render target, which TA command fields the
microkernel reads, what it writes, polls and clears around the kick, and what it does when
the TA finishes.

The question comes from our TA. With our own code the SGX530's TA ran every stream to its
terminate and never raised TA finished (`sgx530.md`, "The TA stream"). Since the state
hand-off became data (`sgx530-ta-state-cleanroom.md` §5), it faults at address 0 right after
the state reaches the MTE, and the DPM never gives it the global page the stock's TA gets
(log 2026-11-30-0945, 1330, 1430).

It is a clean-room spec. The facts come from TI's SGX530 user space, its init library and
the microkernel inside it (DDK 1.14, the SGX530 rev 1.2.5 build). They are written in our
own words as behavior. No vendor code, tables or offsets are reproduced. Register and field
names are the SGX530's register names. Task resources (S2) and ISA differences (S3) are
covered elsewhere.

| Tag | Meaning |
|---|---|
| **decomp** | Read from the vendor user space, init library or microkernel. Not yet run by us. |
| **capture** | Observed on the stock stack on an OMAP3630 board (the dated logs cited). |
| **hardware, open driver** | Confirmed by our own driver running on the hardware. |
| **open source** | Read from our own microkernel's source, not run for this question. |

Each fact also says how sure it is: **high** (read directly, in several places that agree),
**medium** (read once, or inferred from a strong pattern), or **low** (inferred only).

Word numbers are 32-bit words from the start of the structure named.

## Summary

1. **Nothing TE, MTE or DPM is set up once.** The init script writes none of their
   registers, and the microkernel never writes `DPM_TA_EVM`. Everything is per kick (decomp,
   high).
2. **The stock never soft-resets the TA.** Its microkernel's only soft reset is the ISP's, in
   the 3D path. Ours resets the TA at the first kick of a scene (decomp, high; open source).
3. **The kick order is fixed:** parameter buffer and free lists, then the 17 TE/MTE/VDM
   registers, the vertex partitions, the cache invalidates, the DPM context slot, the DPM
   state clear, `TE_STATE`, `TE_PSG`, and `VDM_START` last (§4; decomp, high).
4. **The TA's DPM slot is the one the 3D isn't using.** After boot that is slot 1:
   `DPM_STATE_CONTEXT_ID` gets `ALLOC` (b2), then `LS` (b0) for the clear, giving 5. It is
   written after the free-list load. Ours uses slot 0 with no 3D in flight (decomp, high;
   capture 5; open source).
5. **The first TA of a scene clears the slot's DPM state and control and invalidates the MTE's
   context state memory together.** It writes all three, then waits for `EVENT_STATUS` b6, b9
   and b20 at once (decomp, high).
6. **At TA finished the microkernel clears only b13.** It never waits on or clears
   `TA_TERMINATE` (b12). It saves `TE_STATE`, signals the host with `SW_EVENT` (b14), and
   flushes the tail-pointer cache only at the end of the scene's last TA (§5; decomp, medium
   for b12, high otherwise).
7. **A render target's data set** has one tail-pointer area, one DPM control block and one
   OTPM block, shared by its targets. Each target also has region headers, a DPM state table,
   a macrotile last-region table and a special object. Their layouts are in §3 (decomp, high
   for sizes, medium for meanings).
8. **Region headers are grouped by macrotile, in 4×4-tile blocks.** The microkernel uses the
   last-region table to set b31 in each on-screen macrotile's last header. The TA kick does
   not use the table (§3.4; decomp, medium).

## 1. What is set up once (decomp)

- **The init script** writes the USE, PDS, cache and DMS registers covered in
  `sgx530-edm-partitions-cleanroom.md`. It writes no TE, MTE or DPM register (high).
- **The microkernel's own init** writes no TE, MTE or DPM register either. `DPM_TA_EVM` is
  never written anywhere in the microkernel (high).
- **No soft reset of the TA.** The only `SOFT_RESET` write in the microkernel is the ISP bit
  (b5), set and cleared in the 3D path. The TA (b3) and DPM (b2) bits are never used (high).
- So the TE, MTE and DPM get every value they use at the kick. The host's kernel module may
  write others at power-up; that is outside this page.

## 2. The parameter buffer and the free lists

### 2.1 What the host computes (decomp, high; capture confirms the values)

For a parameter buffer of N pages (the sum of its page blocks):

| Value | Stock rule | Capture (N = 0x3dd) |
|---|---|---|
| Free-list head and tail (`DPM_TA_ALLOC_FREE_LIST`) | first page, last page << 16 | 0x03dc0000 |
| `DPM_TA_ALLOC` | (last page − 1) << 16 | 0x03db0000 |
| TA threshold (`DPM_TA_PAGE_THRESHOLD`) | N + 16 | 0x3ed |
| Global list (`DPM_TA_GLOBAL_LIST` b0-13) | N + 16, with b16 set by the microkernel | 0x103ed |
| ZLS threshold | N − 477 | 0x200 |
| PDS threshold (`DPM_PDS_PAGE_THRESHOLD`, 0x614) | ZLS − 473, or 0 if ZLS < 474 | 0x27 |

The TA and global limits are above the page count, so neither trips in normal use. App hints
can override each threshold; the host then flags which ones changed. Captures:
2026-11-20 (in `sgx530.md`) and 2026-11-30-0945.

### 2.2 The page table (decomp, medium)

On a parameter buffer's first use the microkernel links its pages into the TA page table
itself. Each page's entry has the next page in the low half and the previous page in the
high half, with 0xffff for "none" at both ends. Blocks of pages are chained in order. The
host only marks the descriptor as needing this. (Our devcoredump shows the DPM rewriting the
ends as 0x3fff, its 14-bit form; log 2026-11-30-0945.)

### 2.3 Loading the free lists at the kick (decomp, high)

When the render context's parameter buffer isn't the one loaded:
1. If a TA parameter buffer was loaded, save its state into its descriptor:
   `DPM_TA_ALLOC_FREE_LIST_STATUS1`, `STATUS2` << 16, and bits 16-29 of `DPM_PAGE_STATUS` and
   `DPM_GLOBAL_PAGE_STATUS` (pages in use, TA and global).
2. If the memory context changes, switch it (§4, step 4).
3. Build the page table if the descriptor asks for it (§2.2), or splice in added pages.
4. Load the TA side, in this order: `DPM_TA_ALLOC_PAGE_TABLE_BASE` (with b0-3 and b28-31
   cleared), `DPM_TA_ALLOC_FREE_LIST`, `DPM_TA_ALLOC`,
   `DPM_START_OF_CONTEXT_PAGES_ALLOCATED` (TA pages in use | global pages in use << 16, both 0
   on first use), `DPM_TA_PAGE_THRESHOLD`, `DPM_PDS_PAGE_THRESHOLD`,
   `DPM_ZLS_PAGE_THRESHOLD`, and `DPM_TA_GLOBAL_LIST` = limit | 0x10000.
5. `DPM_TASK_TA_FREE` = 1, wait for `EVENT_STATUS2` b0, clear it through
   `EVENT_HOST_CLEAR2`.
6. If this parameter buffer isn't the 3D's, load the 3D side from the same descriptor:
   `DPM_3D_PAGE_TABLE_BASE`, `DPM_3D_FREE_LIST`, `DPM_3D`,
   `DPM_START_OF_3D_CONTEXT_PAGES_ALLOCATED`, then `DPM_TASK_3D_FREE` = 1, wait for
   `EVENT_STATUS2` b1, clear it. This is the capture's "3D free list loaded with the TA's".

When the same buffer is already loaded, nothing is reloaded unless the host flagged new
thresholds. Then the thresholds are rewritten and the TA free list is reloaded from its
current status registers.

## 3. The render-target data set (decomp)

The host builds this when an app adds a render target. One data set can hold several
targets (the TA alternates between them). Allocation sizes and zeroing are high confidence;
the meanings are medium unless stated.

### 3.1 Shared by all targets of the set

| Block | Size, alignment | Zeroed | Use |
|---|---|---|---|
| Tail pointers | P × P × 4 bytes, 64 | yes | `TE_TPC_BASE`. P is the next power of two at or above the larger of the tile counts across and down (§3.3) |
| DPM control table | 0x40 bytes, 16 | yes | `DPM_CONTROL_TABLE_BASE`, only on a context store or load |
| OTPM block | 0x50 bytes, 128 | yes | `MTE_OTPM_CSM_FLUSH_BASE` and `_LOAD_BASE`, only on a context store or load |
| Special object | 512 bytes | no (filled, §3.5) | not used by the TA kick |
| Data-set record | 32 + 68 × targets bytes | yes | the per-target records below, read by the microkernel |

Neither `DPM_STATE_TABLE_BASE`, `DPM_CONTROL_TABLE_BASE` nor the OTPM bases is written at an
ordinary kick. They are written only when one DPM slot's context is stored or loaded for
another (§4, step 8). That is why the stock leaves 0x62c, 0x634, 0x230 and 0x234 at 0 through
its TAs (capture 2026-11-20).

### 3.2 Per target

| Block | Size, alignment | Zeroed | Use |
|---|---|---|---|
| Region headers | tiles across × tiles down × 12 bytes, 64 | **no** | `TE_PSGREGION_BASE` for this target |
| DPM state table | 0x88 bytes (17 × 8), 16 | yes | `DPM_STATE_TABLE_BASE` on a store or load: 16 macrotiles and the global list |
| Macrotile last-region table | 4 bytes per macrotile | filled | §3.4 |

The record for each target is 17 words, after an 8-word header:
- **Header:** word 0 is the address of a pending counter, word 2 the tile count across,
  word 7 the number of targets.
- **Per target:**

| Word | Holds |
|---|---|
| 0 | the memory context's record (its word 2 is the page directory) |
| 1 | the current render details, written by the microkernel at each kick |
| 2 | the index of the last on-screen macrotile in the last-region table |
| 3 | tiles per macrotile / 16 |
| 4 | region-header bytes per macrotile (tiles per macrotile × 12) |
| 5 | the last-region table's address |
| 6 | the region headers' address |
| 7 | the address of the target's last region header |
| 8 | the special object's address |
| 9 | the DPM state table's address |
| 10 | the DPM control table's address |
| 11 | the OTPM block's address |
| 12 | the tail pointers' address |
| 13 | the tail pointers' size in bytes |
| 14 | the address of word 16 |
| 15 | cleared by the microkernel at every kick |
| 16 | flags, 0x10 at creation (below) |

Word 16's bits, as the microkernel uses them (medium):
- b4: the target is free for a new scene. A scene's first TA waits for it, then clears the
  word to 0.
- b5: set at the end of a scene's last TA. A later context load then skips the control table
  and OTPM block.
- b6, b7, b8: abort, out-of-memory and partial-render markers. With b8 set, the next kick
  adds `ZLOADENABLE` (b21) to `TE_PSG`.

### 3.3 Macrotiles and the region-header order (decomp, medium; capture confirms the 64×64 case)

- `TE_MTILE1` `NUMBER` (b31) picks the grid. Set: 4×4 macrotiles, each `X1` tiles wide.
  Clear: 2×2, each `X2` tiles wide. `TE_MTILE2`'s `Y1`/`Y2` give the heights the same way.
  With multisampling, the widths and heights are multiplied by the sample factor per axis.
  For example, the stock's 64×64 target (0x01004004 in both) is a 2×2 grid of 4×4-tile
  macrotiles.
- The region headers cover the whole macrotile grid, not just the screen: tiles across =
  macrotile width × macrotiles per side, and the same down.
- **Order:** macrotile by macrotile, all of the first column of macrotiles first. Inside a
  macrotile, 4×4-tile blocks, left to right and then down. Inside a block, tiles row by row.
  So the header for tile (x, y), with w and h the macrotile's size in tiles, is number
  w·h·(mx·M + my) + w·4·(ry / 4) + 16·(rx / 4) + 4·(ry mod 4) + (rx mod 4). Here M is
  macrotiles per side, mx = x / w, rx = x mod w, and likewise for y.
- `TE_MTILE`'s stride is w·h, the headers per macrotile (0x10 in the capture).
- In the capture, one 4×4-tile macrotile gives one header per tile in row order (2026-11-20).
- The host doesn't zero the region headers. The TE writes them.

### 3.4 The macrotile last-region table (decomp, medium)

- One word per macrotile, in the order macrotile column × M + macrotile row.
- Each word is the byte offset, from the region headers' base, of that macrotile's last
  on-screen header. b0 is set when the macrotile overlaps the screen. A macrotile off the
  screen holds the offset of the clamped tile, with b0 clear.
- The record's word 2 is the index of the last word with b0 set, and word 7 the address of
  the last header overall.
- **Use:** when a scene's last TA finishes, before the 3D, the microkernel walks the table.
  For each word with b0 set it sets b31 in word 0 of that header, under conditions not fully
  decoded. The TA kick doesn't use the table. So it marks macrotile ends for the 3D's region
  parser, and isn't something the TA depends on.

### 3.5 The special object (decomp, medium)

A small primitive covering the target:
- Words 0-2 are 0. Words 3-8 depend on a host mode with three values not decoded here. The
  default is 0, 0, a host value, 0, 0, 1.0.
- Word 9 is 2 and word 10 is 0.
- Then three vertices, each a packed position word followed by a depth word of 1.0. The
  position packs x in b16-31 and y in b0-15, each in 12.4 fixed point with a +1024 bias
  (0x4000 is 0.0).
- The vertices are the origin (or −0.5, −0.5 in one pixel-center mode), (width, 0) and
  (0, height), with a half-pixel offset in the other mode. Together they make one
  triangle over the whole target.
- The host also keeps a reference to it: the object's offset in its heap in 16-byte units,
  with b25 set.
- The TA kick and TA finish never touch it. It belongs to the 3D side.

## 4. The TA kick, in order (decomp, high unless stated)

**Inputs.** The render context, the TA command, the command's render details (word 19),
and the target's record (word 22). The parameter buffer descriptor is the render context's
word 6.

1. **Wait for the dependencies.** The command's sync words: the value at word 28's address
   must equal word 27, and the value at word 30's address must equal word 29. Word 1 b10
   adds a second pair (words 37-38). A scene's first TA (word 1 b0 or b2) also waits for the
   target's b4 (§3.2).
2. **Store other memory contexts' DPM slots** if a slot holds a different memory context's
   target. This doesn't happen with one app.
3. **Parameter buffer and free lists** (§2.3).
4. **The memory-context switch,** when the page directory changes. This always happens at
   the first TA after boot, from the firmware's directory to the app's. Each step:
   - `PDS_INV0` = 1 and `PDS_INV_CSC` = 1; poll `PDS_CACHE_STATUS` until the 0x23 bits are
     all set, then clear them.
   - `CACHE_CTRL` b28 (the MADD cache invalidate).
   - `TE_TPCCONTROL` = `FLUSH` (b30). This comes **before** `TE_TPC_BASE` is written, so it
     writes back the previous context's tail pointers.
   - `USE_CACHE` = 1.
   - Wait for `EVENT_STATUS` b10 (`TPC_FLUSH`) and b26 (`MADD_CACHE_INVALCOMPLETE`), then
     clear both.
   - `BIF_DIR_LIST_BASE0` = the new directory, read back, then `BIF_CTRL` b3 set and cleared.

   While another TA or 3D is running, the switch holds task issue first: it sets
   `DMS_CTRL` b0-2 and waits for the pipeline's signatures to settle. Neither is running at a
   first kick.
5. **The 17 TE, MTE and VDM registers,** from command words 307-323 in this order: `TE_AA`,
   `TE_MTILE1`, `TE_MTILE2`, `TE_SCREEN`, `TE_MTILE`, `TE_PSG`, `VDM_CTRL_STREAM_BASE`,
   `MTE_CTRL`, `TE_PSGREGION_BASE`, `TE_TPC_BASE`, `MTE_WCOMPARE`, `MTE_WCLAMP`,
   `MTE_SCREEN`, `USE_LD_REDIRECT`, `USE_ST_RANGE`, `BIF_TA_REQ_BASE`,
   `MTE_MULTISAMPLECTL`. Where the host gets them (high):
   - `TE_AA`: b31 if the x sample factor is 2, b30 if the y factor is 2.
   - `TE_MTILE1`/`2`/`TE_MTILE`: the target's macrotile fields (§3.3).
   - `TE_SCREEN`: last tile x | last tile y << 12.
   - `TE_PSG` from the host is 0. It is nonzero only when the app asks for depth load or
     store (b22 or b23, and b19 in one case). The microkernel adds b24 later (step 10).
   - `VDM_CTRL_STREAM_BASE`, `MTE_CTRL` (0x1a2 in the capture), `USE_LD_REDIRECT`,
     `USE_ST_RANGE`: from the app.
   - `TE_PSGREGION_BASE`: this target's region headers. `TE_TPC_BASE`: the set's tail
     pointers.
   - `MTE_WCOMPARE` and `MTE_WCLAMP`: always 1e-6 (0x358637bd).
   - `MTE_SCREEN`: (height − 1) << 12 | (width − 1), in pixels.
   - `BIF_TA_REQ_BASE`: the TA heap's base rounded down to 1 MB.
   - `MTE_MULTISAMPLECTL`: the target's sample positions (0x88 in the capture).

   Words 324-330 hold a second, smaller block for another target. The ordinary kick doesn't
   read it.
6. **Vertex partitions:** `DMS_CTRL` b25-27 replaced by command word 5. The host sets it to
   the app's count << 25, or 0x08000000 by default.
7. **Cache invalidates, by command word 1:**
   - b6: `CACHE_CTRL` b28, wait `EVENT_STATUS` b26, clear.
   - b5: `PDS_INV0` and `PDS_INV_CSC`, wait 0x23 in `PDS_CACHE_STATUS`, clear.
   - b4: `USE_CACHE` = 1 and a read back, once per microkernel run.
8. **The DPM slot:**
   - The TA's slot is the opposite of `DPM_STATE_CONTEXT_ID` b1, the 3D's slot.
   - Record the target as the slot's resident, clear its record word 15, and write
     `DPM_STATE_CONTEXT_ID` with `ALLOC` (b2) set to the slot (1 → b2 set). The other bits
     are kept.
   - If the slot held a different target: switch to that target's memory context, store its
     context, and switch back:
     - `LS` = slot, `DPM_STATE_TABLE_BASE` = its word 9, `DPM_TASK_STATE` = `STORE`, then
       wait b4 and clear it.
     - Unless its b5 is set: `DPM_CONTROL_TABLE_BASE` = word 10 with `DPM_TASK_CONTROL` =
       `STORE`, `MTE_OTPM_CSM_FLUSH_BASE` = word 11 with `MTE_OTPM_OP` = `CSM_FLUSH`, and
       `TE_TPC_BASE` = word 12 with `TE_TPCCONTROL` = `FLUSH`. Then wait for b7, b10 and b19
       together, and clear them.
9. **The DPM state:**
   - **A scene's first TA (command word 1 b0 or b3):** `DPM_STATE_CONTEXT_ID` `LS` (b0) =
     slot, then `DPM_TASK_STATE` = `CLEAR` (2), `DPM_TASK_CONTROL` = `CLEAR` (2) and
     `MTE_OTPM_OP` = `CSM_INV` (1), back to back. Then wait until `EVENT_STATUS` b6, b9 and b20
     are **all** set, and clear the three together. After boot this leaves
     `DPM_STATE_CONTEXT_ID` = 5 (capture 2026-11-30-0945).
   - **Any later TA of the scene, if its target isn't resident:** load it. `LS` = slot,
     `DPM_STATE_TABLE_BASE` = word 9, `DPM_TASK_STATE` = `LOAD`, wait b5 and clear it. Then,
     unless b5 is set, `DPM_CONTROL_TABLE_BASE` = word 10 with `DPM_TASK_CONTROL` = `LOAD`,
     and `MTE_OTPM_CSM_LOAD_BASE` = word 11 with `MTE_OTPM_OP` = `CSM_LOAD`. Wait for b8 and
     b21, and clear them.
10. **TE state:**
    - `TE_STATE` = render details word 51 (where the last TA finish saved it; §5).
    - Read `TE_PSG` back and set `ENABLE_CONTEXT_STATE_RESTORE` (b24), plus `ZLOADENABLE`
      (b21) if the target's b8 is set. The capture shows 0x01000000 at a first TA.
11. **Bookkeeping:**
    - A scene's first TA (word 1 b0 or b2) zeroes the target's word 16.
    - Set the TA-busy flag.
    - Copy command words the 3D phase needs into the render details.
    - Do the command's memory writes: word 24 pairs, starting at word 331, each an address
      and a value. The host uses them to update render-details fields that changed since the
      last kick.
12. **`VDM_START` = 1.** It is the last write. Nothing is polled after it: completion comes
    only through the TA finished event.

## 5. TA finished (decomp)

The TA finished event task runs on `EVENT_STATUS` b13. It does the following.

1. **Clears b13** through `EVENT_HOST_CLEAR` (high). There is no `EVENT_STATUS` b12
   (`TA_TERMINATE`) handling on this path, and no wait on it anywhere in the normal TA
   handling (medium: the PDS event program may clear it, which this page didn't check).
2. **If the TA was being discarded** (a context drop), `TE_TPCCONTROL` = `CLEAR` (b31), wait
   for `EVENT_STATUS` b11, clear it, and stop there (high).
3. **Out-of-memory and abort follow-ups** if any were flagged during the TA. These are in
   `sgx5-ta-partial-render-cleanroom.md` (high).
4. **The normal finish** (high unless stated):
   - Clear the TA-busy flag and mark the command consumed (its word 25 b0).
   - Sync: write word 29 + 1 to the address in word 30.
   - Write the pages the TA used (`DPM_PAGE_STATUS` b16-29) into word 5 of a status record
     the host reads (command word 9).
   - Do the command's end writes: word 26 address/value pairs, starting at word 235.
   - Set `SW_EVENT` (b14) by writing it to `EVENT_STATUS`. This is the host's TA-done
     interrupt.
   - If this is the scene's last TA (word 1 b1): set the target's b5.
   - If, as well, command word 7 b3 is set: forget the slot's resident target, then
     `TE_TPCCONTROL` = `FLUSH` (b30), wait for b10, and clear it. `TE_STATE` isn't saved in
     this case.
   - Otherwise: save `TE_STATE` to render details word 51.
   - A scene's first TA appends its render details to the render context's list.
   - If more TAs are to come (word 1 b1 clear): count it in the data set and stop. No 3D.
   - If the scene is complete: mark the macrotile ends through the last-region table (§3.4),
     then queue the 3D.
5. **What the finish doesn't do:**
   - It doesn't store the DPM state or reload the free list.
   - It doesn't touch the region headers except for the b31 marking.
   - The DPM keeps the slot's allocations for the 3D.

## How it compares with ours

From our microkernel's source (`ukernel/ukernel.py`, `ukernel/cores/sgx530.py` on dev; open
source unless stated) and the logs:

| Step | Stock | Ours |
|---|---|---|
| TA soft reset | never | `SOFT_RESET` b3 at a scene's first kick |
| Free-list loads | TA then 3D from the same descriptor, at the kick | TA at the kick, the same registers |
| DPM slot | opposite of the 3D's; slot 1 after boot (4, then 5), written after the free-list load | slot 0 with no 3D in flight (0x630 left at 0, or written 0 twice in the overlap build) |
| DPM clear | state, control and OTPM issued together, one wait for b6/b9/b20 | state and control, wait b6/b9; then `MTE_OTPM_OP` = 9, wait b20 |
| `MTE_OTPM_OP` value | 1 (`CSM_INV`) | 9 (b3 isn't named on this core); 1 under `otpm1` |
| `TE_PSG` | read back, \| b24, \| b21 if resuming | \| b24 always, \| b23 (`ZONLYRENDER` here) on a target flag |
| TPC flush at the first TA's memory-context switch | yes, before `TE_TPC_BASE` | no |
| TE table | 17 named registers | also writes SGX545-only registers (tested null, 2026-11-30-1330) |
| `TE_STATE` | render details word 51, saved at each finish | render details +0x124 (word 73) |
| TA finished | clear b13, `SW_EVENT`, `TE_STATE` save, TPC flush only at a scene's end | (not reached) |

**Run before the state hand-off became data.** Most of the 2026-11-20 microkernel variants
in `sgx530.md` were run in pointer mode, where the state never reached the MTE: no TA soft
reset, no free-list load, no invalidates, the `TA_KICK` values. Their null results don't
carry over to the data-mode recipe. The 2026-11-30 runs (context ID 4/5 before the
parameter buffer load, `nodpmload`, `otpm1`, EVM INIT, TPC clear, the stock TE layout) were
in data mode.

## Not established

- What the DPM needs before it hands the MTE a global page. The stock gets one as its TA
  starts (0x72c = 0x00010001); ours never does. Nothing in the stock microkernel asks for it.
  It comes from the hardware's own decision, given the state set up in §2 and §4.
- What makes `TA_TERMINATE` turn into `TA_FINISHED` in hardware. The stock does nothing
  between them.
- The host mode that changes the special object's words 3-8, and the exact condition for the
  b31 marking in §3.4.
- Which PDS event word bits start the TA finished task (the microkernel reads them from its
  task inputs).

## Ordered single-change tests

Each starts from the current data-mode recipe (2026-11-30-1330: direct state, the SGX535-form
state task, a fresh boot, RAM only) and changes one thing. Each also needs `EVENT_STATUS`
b12/b13 read after the kick. The "fixed" signal throughout:
- no TA fault at 0 (`BIF_INT_STAT` clear);
- `DPM_GLOBAL_PAGE_STATUS` (0x72c) = 0x00010001 after the state reaches the MTE;
- `EVENT_STATUS` b13 set;
- the MTE signature (0x26c) moving past 0x40 (the stock ends at 0x44a).

1. **Drop the TA soft reset at the first kick.** The stock never resets the TA, and the
   earlier null result for this was in pointer mode. If the reset puts TA-internal state (the
   MTE's context state memory, say) in a form the DPM/OTPM clear doesn't undo, that would fit
   the symptom; the stock relies on the clear alone (the reasoning is low confidence). *Confirms if* 0x72c becomes 0x00010001 and the fault at 0
   goes away.
2. **Put the TA in slot 1 the stock's way.** After the free-list load and just before the
   DPM clear: `DPM_STATE_CONTEXT_ID` = 4, then 5. The clear then acts on slot 1. The earlier
   test wrote 4 and 5 before the parameter buffer load, then ran the clear and the free-list
   load in our order. *Confirms if* 0x630 reads 5 at the kick and 0x72c becomes 0x00010001.
3. **Issue the DPM clear as the stock does.** `DPM_TASK_STATE` = 2, `DPM_TASK_CONTROL` = 2
   and `MTE_OTPM_OP` = 1 back to back, then one wait for b6, b9 and b20 together. That
   replaces our two waits and the value 9. *Confirms if* the wait completes with all three
   bits, and 0x72c becomes nonzero after the state.
4. **TPC flush at the first TA's memory-context switch.** `TE_TPCCONTROL` = 0x40000000,
   wait `EVENT_STATUS` b10, clear it. Do this before `TE_TPC_BASE` is written, alongside our
   directory switch. *Confirms if* the fault moves or goes; a TPC clear (b31) was already
   tried and isn't the same operation.
5. **Set the thresholds by the stock's rule for our page count.** TA threshold and global
   limit N + 16, ZLS N − 477, PDS ZLS − 473, and `DPM_TA_GLOBAL_LIST` = (N + 16) | 0x10000.
   This checks that our global limit isn't 0 or below the pages we use. *Confirms if* 0x628
   reads (N + 16) | 0x10000 at the kick and 0x72c becomes nonzero.
6. **Use `ZLOADENABLE` (b21), not b23, for the resumed-TA bit in `TE_PSG`.** On this core b23
   is `ZONLYRENDER`. It only matters on a TA that resumes after a partial render. *Confirms
   if* `TE_PSG` never has b23 set at a kick (read 0x218 just before `VDM_START`).
7. **The tail-pointer area at the stock's size, zeroed.** P × P × 4 bytes, with P the power of
   two at or above the larger tile count, 64-byte aligned, zeroed once at creation. Also:
   no TPC clear at the kick, a flush at the scene's end. *Confirms if* the TE's region
   headers then point at control streams for every touched tile after a finished TA (our
   devcoredump).
8. **Region headers in the stock's macrotile order** (§3.3), with `TE_MTILE` = headers per
   macrotile. This only matters for targets with more than one macrotile. *Confirms if* a
   target bigger than one macrotile gets its headers at the §3.3 positions.
9. **Once TA finished appears: the stock's finish.**
   - Clear only b13.
   - Raise `SW_EVENT`.
   - Save `TE_STATE` to the render details and restore it at the next kick.
   - Flush the TPC only at the scene's last TA.
   - Before the 3D, set b31 on each on-screen macrotile's last header through a
     last-region table.

   *Confirms if* consecutive frames keep finishing and the 3D renders every tile of a
   multi-macrotile target.

## Board captures that would settle the rest

Observation only, on the stock stack:
1. `EVENT_STATUS` b12 and b13 sampled across a stock TA, to see whether b12 ever shows and
   who clears it.
2. The DPM registers (0x700-0x734) and the MTE signature sampled every few microseconds from
   `VDM_START`. This would order the global page against the state reaching the MTE.
3. `SOFT_RESET` (0x080) sampled across a whole stock boot and first frame, to confirm the TA
   bit is never set.
