# Series 5 TA: the tail pointer cache around a partial render (clean-room spec, from the SGX530)

This page answers three questions for an SGX545 bug (#388). After a partial render resumes,
the tiler writes a region list header twice.
1. Does the stock clear or invalidate the tail pointer cache (TPC), as opposed to flushing
   it? Which register and bit start it, and in what order relative to the TA pause/unpause
   and the DPM control clear at the end of a partial render?
2. What does the stock do with the TA's per-tile tail state, in memory and on-chip, when a
   partial render resets the region lists, and what does it rewrite before the TA resumes?
3. Is register 0x224 used, and what is written there?

**Every fact here comes from the SGX530.** The source is TI's SGX530 microkernel (DDK 1.14,
the SGX530 rev 1.2.5 build), and the GPL kernel module of the same DDK family. The Series 5
TA/DPM block should be close on the SGX545, but nothing here has been checked on an SGX545.
The SGX545 side checks it. Offsets are the SGX530's. They are written here in our own words as
behavior. No vendor code, tables or offsets inside vendor libraries are reproduced.

| Tag | Meaning |
|---|---|
| **decomp** | Read from the SGX530 microkernel. Not yet run by us. |
| **public header** | The Dual MIT/GPLv2 register headers and kernel module of the DDK (openpvrsgx). |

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
     3. (on some paths) switches the TA context, which may flush the TPC again;
     4. restarts the TA.

     None of the four steps clears the TPC.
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
parameter memory mid-scene (the "SPM" segment). **High** on the order of these writes, in
the straight-line path. **Medium** where a step is behind a branch whose condition is not
decoded.

**Before the render:**
- If the out-of-memory handling decides on a partial render, the microkernel sets the
  `TE_PSG` bits for Z store (bit 20) and complete-on-terminate (bit 22).
- It pauses and un-pauses the TA around an MTE OTPM CSM invalidate, and adjusts the DPM ZLS
  page threshold. "Pause" here means setting `DMS_CTRL` bit 0 (vertex data master
  disabled), then waiting until the DPM TA free-list status stops changing. "Un-pause" means
  clearing bit 0.
- It stores the TA context, with the TPC flush listed above.
- It juggles the DPM state context IDs with `DPM_LSS_PARTIAL_CONTEXT` set (state clear,
  store and load), sets `DPM_PARTIAL_RENDER` = 1, and programs the 3D registers.
- It sets `DMS_CTRL` bit 0 again (vertex data master held off for the render) and starts
  the render.

**After the render:**
1. MTE OTPM CSM flush to its flush base, waiting on `EVENT_STATUS` bit 19.
2. DPM state-context bookkeeping, with `DPM_LSS_PARTIAL_CONTEXT` back to 0.
3. The DPM ZLS page threshold restored.
4. `TE_PSG` rewritten from the TA command's saved value, which undoes the partial-render
   bits.
5. **TA un-paused:** `DMS_CTRL` bit 0 cleared.
6. Unless a flag says otherwise:
   - `DPM_LSS_PARTIAL_CONTEXT` = 1;
   - **`DPM_TASK_CONTROL` = clear (2)**;
   - `DPM_PARTIAL_RENDER` = 0;
   - a wait for `EVENT_STATUS` bit 9 (DPM control clear done), then its acknowledge;
   - `DPM_LSS_PARTIAL_CONTEXT` = 0.
7. On some paths, a TA context switch. Its load half may flush the TPC (above).
8. **`DPM_OUTOFMEM` = restart (bit 0):** the TA resumes.

**No TPC clear is anywhere in this sequence.** The un-pause comes **before** the DPM control
clear, and the restart is the last write.

## 2. The TA's per-tile tail state across a partial render

| Fact | How sure | How it is known |
|---|---|---|
| Before the partial render, the stock writes the TPC's contents out to memory (a flush) at the address in `TE_TPC_BASE`. It writes that register from the TA context just before the flush. | Medium | **decomp** for the order. That a flush writes the tails to the `TE_TPC_BASE` memory is read from the names. |
| It never clears the TPC around a partial render, either on-chip or in memory. | High | **decomp**: no clear on the path or in any routine it calls |
| The region-list reset at the end is done by the DPM: a DPM control clear with the "LSS partial context" operation selected. The microkernel writes no tail pointers itself. | High for the writes; low for what the DPM resets | **decomp** |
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

## What to check on the SGX545

1. Bit 31 of 0x224, followed by a wait on `EVENT_STATUS` bit 11. That shows whether the
   SGX545 has the same clear.
2. A trace of 0x224, `DMS_CTRL`, `DPM_TASK_CONTROL` and the DPM out-of-memory register
   through one partial render. Compare it against the order in section 1.
