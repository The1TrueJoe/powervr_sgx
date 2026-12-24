# Series 5 TA: the tail pointer cache around a partial render (clean-room spec, from the SGX530)

This page answers three questions for an SGX545 bug (#388). After a partial render resumes,
the tiler writes a region list header twice.
1. Does the stock clear or invalidate the tail pointer cache (TPC), as opposed to flushing
   it? Which register and bit start it, and in what order relative to the TA pause/unpause
   and the DPM control clear at the end of a partial render?
2. What does the stock do with the TA's per-tile tail state, in memory and on-chip, when a
   partial render resets the region lists, and what does it rewrite before the TA resumes?
3. Is register 0x224 used, and what is written there?

A follow-up (section 4) covers list blocks and the DPM's page state on an out-of-memory
resume. A TPC clear and a `TE_PSG` restore at the end of the partial render did not fix
#388. Every fault dump shows a region list header written twice inside a list block, always
84 words before the block's end, after the TA resumes.
4. How does the stock size region list blocks, and is there a "words left" or low-water mark
   that makes the TA start a new block? Does 84 words (0x150 bytes) appear?
5. What does the stock do with the DPM's per-list page state on an out-of-memory resume,
   and in what order relative to the `DPM_OUTOFMEM` restart? Does anything rewind or advance
   the TA's write position within a partly filled block?
6. Is there a DPM or TE "abort" or "partial render" flag that makes the TA close its open
   lists before the render and reopen them on resume?

**Every fact here comes from the SGX530.** The source is TI's SGX530 microkernel (DDK 1.14,
the SGX530 rev 1.2.5 build), and the GPL kernel module of the same DDK family. The Series 5
TA/DPM block should be close on the SGX545, but nothing here has been checked on an SGX545.
The SGX545 side checks it. Offsets are the SGX530's. They are written here in our own words as
behavior. No vendor code, tables or offsets inside vendor libraries are reproduced.

| Tag | Meaning |
|---|---|
| **decomp** | Read from the SGX530 microkernel. Not yet run by us. |
| **public header** | The Dual MIT/GPLv2 register headers and kernel module of the DDK (openpvrsgx). |
| **capture** | Seen on an OMAP3630 board running the stock stack (the observation-only captures in the log, cited). |

Each fact also says how sure it is: **high**, **medium** or **low**.

## Summary

1. **Yes, there is a TPC clear, and it is separate from the flush.**
   - Both go through `TE_TPCCONTROL` (0x224). Bit 31 starts a **clear**, and bit 30 starts a
     **flush**.
   - Completion is `EVENT_STATUS` bit 11 (clear) or bit 10 (flush).
   - **The stock's partial-render path never clears the TPC.** It flushes the TPC once, when
     it stores the TA context before the partial render.
   - At the end of the partial render, it does these in order:
     1. un-pauses the TA;
     2. runs the DPM control clear and waits for it;
     3. either switches the TA context (whose load half may flush the TPC again) or restarts
        the TA. It does one or the other, not both.

     None of these steps clears the TPC. Section 4 has the full sequence on both sides of the
     render.
   - The stock clears the TPC only when it frees a DPM context, and after one other
     microkernel-started TA run (section 1).
2. **On the partial-render path, the tail state is written to memory (flush) but never
   reset.**
   - Before the TA resumes, the stock rewrites `TE_PSG` back to the TA command's value. It
     sets that register's Z-store and complete-on-terminate bits for the partial render.
   - It also restores the DPM ZLS page threshold.
   - It does not rewrite `TE_TPC_BASE` or `TE_PSGREGION_BASE` before the resume.
3. **0x224 is `TE_TPCCONTROL`.**
   - The microkernel writes only two values there: `0x40000000` (flush) and `0x80000000`
     (clear). It never writes both bits at once, and never anything else.
   - It never reads the register.
   - Every write is followed by a wait for the matching `EVENT_STATUS` bit and an
     acknowledge in `EVENT_HOST_CLEAR`.
   - The public kernel module never touches 0x224.

## 1. TPC clear versus flush

### The register and the bits (decomp, public header)

| Fact | How sure | How it is known |
|---|---|---|
| 0x224 is the TE's TPC control register (`TE_TPCCONTROL`), next to the TPC base address register `TE_TPC_BASE` (0x220). | High | The SGX530 register header names both. The public SGX530 and SGX545 headers do not list either. |
| Bit 31 (`0x80000000`) starts a **TPC clear**. | High | **decomp**: every write of this value is followed by a wait on `EVENT_STATUS` bit 11. **public header**: bit 11 is `TPC_CLEAR` on the SGX530 and the SGX545. |
| Bit 30 (`0x40000000`) starts a **TPC flush**. | High | **decomp**: every write of this value is followed by a wait on `EVENT_STATUS` bit 10 (`TPC_FLUSH` in the public headers). |
| The microkernel acknowledges each completion by writing the same bit to `EVENT_HOST_CLEAR`. | High | **decomp** |
| The host never touches the TPC. | High | **public header**: the GPL kernel module has no reference to `TE_TPCCONTROL`, the TPC or partial renders. All TPC work is in the microkernel. |
| There is no separate "invalidate" operation for the TPC. | Medium | **decomp**: the only TPC operations are these two bits. Invalidates exist for other caches (the MTE's OTPM, and the PDS and TSP caches). |

What the clear does to memory, as opposed to the on-chip cache, is **not established**. The
names and the waits are all the decomp gives.

### Where the stock clears the TPC (decomp)

There are only two kinds of place:

1. **When a DPM context is freed.**
   - The microkernel sets `DPM_FREE_CONTEXT` (0x6a0) to "now", then writes the TPC clear.
   - It waits for both `EVENT_STATUS` bit 11 (TPC clear) and bit 24 (`DPM_TA_MEM_FREE`).
   - This routine is copied into three of the four microkernel segments (all but the 3D
     one). It is the context teardown, not the partial render.
   - **High** that the sequence is this; **medium** that it runs only at teardown.
2. **After a TA run that the microkernel starts itself from a queued TA.**
   - Before starting that TA, the microkernel flushes the TPC and waits for it. It then
     marks a "clear owed" flag in its shared state, marks the TA busy, and loads
     `TE_PSGREGION_BASE`, `TE_TPC_BASE`, the TE tiling registers and the VDM control stream
     base.
   - Then it starts the VDM.
   - Later, on a path in the TA segment, if the flag is set: it clears the flag, clears the
     busy mark, writes the TPC clear and waits for bit 11.
   - **Medium** on the sequence. **Low** on what this run is for (the trigger is not
     decoded).

### Where the stock flushes the TPC (decomp)

- **Storing a TA context** (a context switch, and before a partial render). In this order:
  1. DPM state store, waiting on `EVENT_STATUS` bit 4.
  2. DPM control store (`DPM_TASK_CONTROL` = store).
  3. MTE OTPM CSM flush to the CSM flush base.
  4. `TE_TPC_BASE` written from the context being stored.
  5. TPC flush.
  6. One wait for `EVENT_STATUS` bits 7 (control stored), 10 (TPC flushed) and 19 (OTPM
     flushed), all together.

  **High.**
- **Loading a TA context.** DPM state load, DPM control load and an OTPM CSM load are done
  first. Then, if the context changed, the PDS caches are invalidated and **the TPC is
  flushed again**, before the TA is allowed on. `TE_TPC_BASE` is not rewritten in the load
  half. **Medium**: the branch conditions are only partly decoded.
- **Discarding a scene's DPM state** (a TA-segment path that marks the TA command's status
  as aborted or finished). It starts, back to back:
  - DPM state clear;
  - DPM control clear;
  - MTE OTPM CSM invalidate;
  - **TPC flush, not a clear**.

  It then waits once for `EVENT_STATUS` bits 6, 9, 10 and 20 together. **High** on the
  sequence; **medium** on what triggers it.
- Two other flushes stand alone, each with a wait on bit 10: one in the main segment's
  event handling, and one in the TA segment.

### The end of a partial render, in order (decomp)

The partial render is the 3D render the microkernel starts when the TA runs out of
parameter memory mid-scene (the "SPM" segment). The handler for its completion does these
in order. **High** on the order; **medium** where a step sits behind a flag whose meaning is
not fully decoded.
1. If one-page grants were made during the out-of-memory handling (section 4), it takes them
   back out of the DPM ZLS page threshold and reloads the TA free-list state.
2. Unless a flag says otherwise, `TE_PSG` is rewritten from the TA command's saved value. That
   undoes the Z-store and complete-on-terminate bits set during the out-of-memory handling.
3. **TA un-paused:** `DMS_CTRL` bit 0 cleared.
4. Then:
   - `DPM_LSS_PARTIAL_CONTEXT` = 1, **except when the TA was aborted** (section 4);
   - **`DPM_TASK_CONTROL` = clear (2)**;
   - `DPM_PARTIAL_RENDER` = 0;
   - a wait for `EVENT_STATUS` bit 9 (DPM control clear done), then its acknowledge;
   - `DPM_LSS_PARTIAL_CONTEXT` = 0.
5. **Either** a TA context switch (whose load half may flush the TPC, as above), **or**
   `DPM_OUTOFMEM` = restart (bit 0), which lets the TA go on. The restart is written only on
   the path without the switch.

**No TPC clear is anywhere in this sequence.** The un-pause comes **before** the DPM control
clear.

An earlier version of this page put an MTE OTPM CSM flush and DPM state-context bookkeeping
at the start of this list. Both happen **before** the render, in the out-of-memory handling
and the partial-render kick (section 4), not after it.

## 2. The TA's per-tile tail state across a partial render

| Fact | How sure | How it is known |
|---|---|---|
| Before the partial render, the stock writes the TPC's contents out to memory (a flush) at the address in `TE_TPC_BASE`. It writes that register from the TA context just before the flush. | Medium | **decomp** for the order. That a flush writes the tails to the `TE_TPC_BASE` memory is read from the names. |
| It never clears the TPC around a partial render, either on-chip or in memory. | High | **decomp**: no clear on the path or in any routine it calls |
| The region-list reset at the end is done by the DPM: a DPM control clear with the "LSS partial context" operation selected (not selected after an abort). The microkernel writes no tail pointers itself. Before the render, though, it does edit the DPM's page lists in memory (section 4). | High for the writes; low for what the DPM resets | **decomp** |
| `TE_PSG` is restored from the TA command before the resume. During the partial render it carries Z store and complete-on-terminate. | High | **decomp** |
| The DPM ZLS page threshold is set for the render and restored before the resume. | Medium | **decomp** |
| `TE_TPC_BASE`, `TE_PSGREGION_BASE` and the MTE tiling registers are **not** rewritten before the resume. Only a full TA context switch touches `TE_TPC_BASE`. | Medium | **decomp**: no write to them on the path |
| Every normal TA kick loads `TE_TPC_BASE` from the TA command. | High | **decomp** |

**Not established:**
- Whether the DPM control clear (with LSS partial context) also resets the tail pointers
  the TPC holds or has written to memory. Something must stop a resumed TA from appending
  through tails that point into freed region-list pages. On the SGX530 that is not the
  microkernel, so it would be the DPM or the TE in hardware. That is an inference.
- What the TPC clear writes to memory.

## 3. Register 0x224

- On the SGX530, 0x224 is `TE_TPCCONTROL`. The writes and what they mean are in section 1.
  **High.**
- Only `0x40000000` and `0x80000000` are ever written. There is no read-modify-write, and
  the microkernel never reads the register back. **High.**
- In this build, the microkernel writes 0x224 at 16 places in all: 12 flushes and 4 clears.
  Most are copies of the same few routines in each microkernel segment. **High.**
- Whether the SGX545 has the same register at 0x224 is **not known from here**. The public
  SGX545 header does not list it, but it does list `EVENT_STATUS` bits 10 and 11 as TPC
  flush and clear, the same as the SGX530.

## 4. List blocks, DPM page state and aborts around an out-of-memory resume

### Summary of section 4

1. **Nothing in the stock programs a region list block size or a "words left" mark.**
   - Region list memory comes from 4 KiB DPM pages.
   - In a fresh scene each region's control stream starts in its own 64-byte chunk.
   - The DPM's thresholds count whole pages.
   - **84 words / 0x150 bytes appears nowhere** in the stock's TE or DPM programming.
2. **On the way into a partial render, the microkernel edits the DPM's page lists in memory
   itself, a whole page at a time.**
   - If it granted the TA an extra page during the out-of-memory handling, it finds the
     macrotile whose list ends in that page.
   - It takes that page **out** of the list the 3D render will free.
   - It leaves the TA's context with that macrotile's list holding **only that page**, so the
     TA can go on filling it.
   - It never writes a position inside a page, and it never touches a TE write or tail
     pointer.
3. **The stock's "close the lists" operation is `DPM_OUTOFMEM` abort-all (bit 2).**
   - It uses abort-all when the TA is out of memory and the DPM has no page request pending.
   - The TA then terminates (`EVENT_STATUS` bit 12), and that event starts the partial
     render.
   - After an abort, the "LSS partial context" mode is left off on both sides of the render,
     and the 3D also deallocates the global list.
   - Single-macrotile abort (bit 1) is never used.

### 4.1 How list blocks are sized

| Fact | How sure | How it is known |
|---|---|---|
| DPM pages are 4 KiB. The user space sizes the parameter buffer in pages and converts with a 12-bit shift. Page indices in the DPM registers and tables are 14 bits. | High | **decomp**; the 14-bit fields are in the register header |
| In a fresh scene, each region's control stream starts in its **own 64-byte chunk** (16 words). The chunks sit at 64-byte strides in one DPM page. A stream is two-word entries, ended by `0xc0000000`. The chunk's last words hold something else, presumably the link to the next chunk. | Medium (one small scene) | **capture**: `docs/log/entries/2026-11-30-1230-sgx530-stock-pb-format.md` |
| No register, command word or user-space value sets a region list block size, a "words left in block" count or a low-water mark. | High for what is programmed | **decomp**: every TE, MTE and DPM register write in the microkernel, and the TA command builder |
| The only TE fields with a size meaning are `MTE_CTRL` `TE_PAD64` (bit 9) and `TE_PAD128` (bit 10). The stock leaves both 0: its `MTE_CTRL` is 0x1a2 (`GLOBALMACROTILETHRESH` 2, W clamp, OpenGL, the partitions bit). What they pad is not established. | High on the value; low on the meaning | **capture**: `docs/log/entries/2026-11-30-1030-sgx530-stock-ta-command.md`; the field names are from the register header |
| The DPM thresholds (`DPM_TA_PAGE_THRESHOLD`, `_ZLS_PAGE_THRESHOLD`, `_PDS_PAGE_THRESHOLD`, and the `DPM_TA_GLOBAL_LIST` size) are page counts. They decide when the DPM raises out-of-memory, not where the TE starts a block. | High | **decomp** |
| The default ZLS threshold is the parameter buffer's page count less 477. The default PDS threshold is 473 below that, or 0. App hints ("TAThreshold", "ZLSThreshold", "GlobalThreshold", "PDSThreshold") override them. The global-list policy bit (16) is always set. | Medium | **decomp** |
| **84 words / 0x150 bytes is not programmed anywhere.** The microkernel's only constant 84 is a byte offset into its own data, the record it reads `TE_PSGREGION_BASE` and `TE_TPC_BASE` from. 0x150 occurs in the user space only as structure offsets in transfer code. | High that it is not programmed | **decomp**. This does not rule out a constant inside the hardware. |

### 4.2 The DPM tables the microkernel edits (decomp, medium)

The microkernel reads and rewrites two of the DPM's memory tables directly. The layouts
below are what its code assumes.
- **State table** (at `DPM_STATE_TABLE_BASE`): **17 entries of two words**, one per
  macrotile (16) plus one for the global list.
  - Word 0 bits 0-13: the list's first page.
  - Word 0 bits 14-27: the number of pages in the list.
  - Word 0 bits 28-31: the low 4 bits of the list's last page.
  - Word 1 bits 0-9: the high 10 bits of the last page.
- **TA page table** (at `DPM_TA_ALLOC_PAGE_TABLE_BASE`): **one word per page**.
  - Bits 0-13: the next page.
  - Bits 16-29: the previous page.
  - 0x3FFF in either field means none.
  - The free list and every macrotile's list are chains through this table.

The DPM moves this state between its registers and memory with `DPM_TASK_STATE` (store 1,
clear 2, load 4). It moves its "control" state with `DPM_TASK_CONTROL` (same values, at
`DPM_CONTROL_TABLE_BASE`). `DPM_STATE_CONTEXT_ID` selects which of the two DPM contexts
allocates (the TA's, bit 2), which deallocates (the 3D's, bit 1), and which one a store or
load moves (bit 0). The microkernel never reads or writes the control table's contents. What
it holds is not established.

### 4.3 Out-of-memory handling, in order (decomp)

Out-of-memory events (macrotile or global), the TA-terminate event and the 3D-complete event
all run in the SPM segment. After an abort-in-progress check and some others that are not
fully decoded, the out-of-memory handler polls `DPM_REQUESTING`, then takes one of
two paths. **Medium** on the path conditions, **high** on the writes within each.

**A. A page request is pending (`DPM_REQUESTING` bit 0 set): grant one page and go on.**
1. If the request's source field reads 3, record the page at the head of the TA free list
   (from `DPM_TA_ALLOC_FREE_LIST_STATUS1`). Mark that a page was granted.
2. Count one grant.
3. Pause the TA: `DMS_CTRL` bit 0 set, then wait for the free-list status to settle.
4. MTE OTPM CSM invalidate (`MTE_OTPM_OP` = 1), waiting on `EVENT_STATUS` bit 20.
5. `DPM_ZLS_PAGE_THRESHOLD` += 1. That lets the DPM hand out one more page from the ZLS
   reserve.
6. `TE_PSG` |= Z store (bit 20) and complete-on-terminate (bit 22).
7. Reload the TA free-list state into the DPM: `DPM_TA_ALLOC_FREE_LIST`, `DPM_TA_ALLOC`, the
   start-of-context page counts, then `DPM_TASK_TA_FREE` = load.
8. `DPM_OUTOFMEM` = restart. **The vertex data master stays held off** (`DMS_CTRL` bit 0 is
   not cleared here), so the TA finishes the work it already has.

A second variant, when an earlier flag is set and the TA's page count has reached the ZLS
threshold, does the same with the threshold set to "TA pages + 2". It un-pauses before the
restart.

**B. No request is pending: abort the lists.**
1. MTE OTPM CSM invalidate, waiting on `EVENT_STATUS` bit 20.
2. Mark the TA as aborted.
3. **`DPM_OUTOFMEM` = abort-all (bit 2).**
4. `DMS_CTRL` bit 0 set.

The TA then terminates. On the TA-terminate event (`EVENT_STATUS` bit 12, acknowledged), the
microkernel starts the partial render.

**The partial-render kick:**
1. Choose the DPM contexts: the TA's context for store and load, the other for the 3D to
   deallocate.
2. **If a page was recorded (path A, step 1):**
   1. Store the TA's DPM state to memory. Search the 16 macrotile entries for the one whose
      **last page** is the recorded page.
   2. Store the TA's DPM state again, with `DPM_LSS_PARTIAL_CONTEXT` = 1, or 0 after an abort.
   3. In memory, **unlink that page from the macrotile's list**:
      - fix its neighbors' links in the page table;
      - set its own page-table word to "no next, no previous";
      - take one off the macrotile's page count;
      - move the first-page or last-page field if the page was at either end.
   4. Switch the store/load selector to the 3D's context and load. The 3D's context now
      holds every list **without** that page.
   5. Switch back to the TA's context. After an abort only, also clear and store the TA's
      state, which empties every list.
   6. Write that macrotile's entry as a **one-page list of the recorded page**: first page
      = last page = it, count 1.
   7. Load it into the TA's context. `DPM_LSS_PARTIAL_CONTEXT` = 0.
3. **Otherwise:**
   1. Clear the 3D's context.
   2. With `DPM_LSS_PARTIAL_CONTEXT` = 1 (left at 0 after an abort): store the TA's state,
      clear it, switch to the 3D's context and load the stored state there, then switch back.
   3. `DPM_LSS_PARTIAL_CONTEXT` = 0.
4. `DPM_3D_DEALLOCATE` = enable (bit 1). After an abort, the global bit (bit 0) is set too.
5. `DPM_PARTIAL_RENDER` = 1, unless a state flag says otherwise. That flag is not decoded.
6. The 3D registers, then `DMS_CTRL` bit 0 set and `ISP_START_RENDER`.

**The end of the render** is the list in section 1, in that order:
1. take back the grants;
2. restore `TE_PSG`;
3. un-pause;
4. DPM control clear, with LSS partial context except after an abort;
5. context switch **or** `DPM_OUTOFMEM` restart.

So relative to the restart:
- every DPM state store, load and table edit happens **before** the render;
- only the control clear happens after it;
- the restart is the last thing written.

**A third, less frequent path** (behind a flag that is not decoded) does the opposite of
the kick's unlink.
1. It flushes the MTE OTPM to memory.
2. It looks through the 16 per-macrotile words for one with bit 24 set, and takes a page
   index from its bits 10-23.
3. By hand, it moves that page from the free list to the **end** of that macrotile's list.
   It also adds one to the page counts.

**Low** on what bit 24 means.

### 4.4 What the stock does not do (decomp)

- **It never writes a TE write pointer, tail pointer or position inside a page.** Every
  adjustment is a whole page in the DPM tables (4.3). **High.**
- **It never rewinds the TA within a partly filled block.** The one page it treats
  specially is kept **whole** for the TA: it is left out of the render and becomes the
  macrotile's only page. Where in that page the TA resumes writing is left to the hardware.
  **High** on the writes; **medium** on the intent.
- It handles at most **one** page per partial render this way: the recorded page. What
  becomes of other macrotiles' partly filled last pages is up to the DPM's "LSS partial
  context" store and load, which the microkernel does not inspect. **Not established.**
- It never reads `DPM_ABORT_STATUS_MTILE`, and it never reads `TE_STATE` on this path.
  - `TE_STATE` (the aborted-macrotile mask and the ISP state ID) is saved into the render
    context when a TA finishes.
  - It is written back on a TA kick whose command flags ask for it.
  - That kick also clears the DPM state and control, invalidates the OTPM, and sets `TE_PSG`
    `ENABLE_CONTEXT_STATE_RESTORE` (bit 24, plus Z-load bit 21 when the render context says
    so).
  - The stock's first TA of a scene carries that bit: `TE_PSG` 0x01000000 in the capture.

  **Medium.**

### 4.5 Abort and partial-render flags (decomp)

| Register / field | What the stock does | How sure |
|---|---|---|
| `DPM_OUTOFMEM` restart (bit 0) | Ends every out-of-memory episode, with or without a render. | High |
| `DPM_OUTOFMEM` abort-all (bit 2) | Path B above. Also written by a main-segment check after ten passes that see no out-of-memory or TA-finished event (a stuck-TA recovery). | High on the writes; medium on the second's purpose |
| `DPM_OUTOFMEM` abort (bit 1, one macrotile) | Never written. | High |
| TA terminate (`EVENT_STATUS` bit 12) | Starts the partial render after an abort-all. | Medium |
| `TE_PSG` complete-on-terminate (bit 22) and Z store (bit 20) | Set by the page-grant paths (A), and taken back at the end of the render. | High |
| `DPM_PARTIAL_RENDER` | 1 at the partial-render kick. 0 at its end and at every normal 3D kick. | High |
| `DPM_LSS_PARTIAL_CONTEXT` | 1 around the state store and load at the kick, and around the control clear at the end. **Left at 0 in both places after an abort.** | High |
| `DPM_3D_DEALLOCATE` global bit | Set for the partial render only after an abort. | High |

So the stock has two kinds of partial render:
- **After an abort-all:** every list is closed, the 3D frees the global list too, and the
  DPM's partial-context mode is off.
- **Otherwise:** the TA was held off, not aborted. The DPM's partial-context mode is on, and
  the page granted during the out-of-memory handling is kept for the TA.

**Not established:**
- what the "LSS partial context" store, load and control clear do to the pages and the
  list heads;
- what complete-on-terminate makes the TE write;
- whether the SGX545's DPM tables have the same layout.

## What to check on the SGX545

1. Bit 31 of 0x224, followed by a wait on `EVENT_STATUS` bit 11. That shows whether the
   SGX545 has the same clear.
2. A trace of 0x224, `DMS_CTRL`, `DPM_TASK_CONTROL` and the DPM out-of-memory register
   through one partial render. Compare it against the order in section 1.
3. Whether the twice-written header sits in the page that was being filled when the TA ran
   out of memory, and whether 84 words before the block's end is 84 words before the end of
   a DPM page or of a smaller chunk.
4. A dump of the DPM state table and the TA page table before and after the partial-render
   kick. On the SGX530, the open page leaves the rendered list and is the macrotile's only
   page afterward (4.3). Check whether the same page instead goes to the 3D, is freed, and is
   handed out again while the TA still writes into it.
5. Whether the out-of-memory path is an abort-all (with LSS partial context off) or a
   held-off TA (with it on). The two need different DPM handling (4.5).
