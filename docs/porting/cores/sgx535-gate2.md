# SGX535 gate 2: the MMU and the BIF

Gate 2 in [sgx535.md](sgx535.md#bring-up-gates) is the BIF reset and set-up
on the SGX545's sixteen-list path, then a first translation through it. This
page is the plan, and what the driver on `sgx535-bringup` does so far. Tags
are the fact sheet's: **Public**, **Open HW**, **Board**.

Nothing here runs without `CONFIG_DRM_POWERVR_SGX_SGX535=y` and the module option
`powervr_sgx.enable_sgx535=1`, and nothing writes to the GPU unless the module is also
loaded with `powervr_sgx.bringup_gate=2`. The default (`1`) is the read-only gate 1.

## What the SGX545 path already gives

`pvrsgx_reset()` is per-core already, through the family's `num_dir_lists`
and the register table:

| Step | The SGX545 path | Right for the SGX535? |
|---|---|---|
| Soft reset, BIF included | `SOFT_RESET` (0x080), `soft_reset_bif` b0, the units b1 to b6 | Yes: the SGX535 table carries its own bits (Public) |
| Lists cleared | `BANK_SET`, `BANK0`, lists 0 to 15 (0xc84, 0xc38 to 0xc70) | Yes: same offsets (Public) |
| Scratch directory on list 0, fault loop (recovery) | `BIF_INT_STAT` fault field, `BIF_FAULT` b12 to b31 | Yes: the fault field is b0 to b13 on the SGX535, in its table (Public) |
| `BANK0` EDM index = 15, list 15 = the firmware's directory | `pvrsgx_dirlist_edm()` = `num_dir_lists - 1` | Yes: the GPL driver puts the EDM on the last list too (Public) |
| List 0 = an empty directory | `pvrsgx_idle_mmu()` | Yes: the SGX535 has multiple memory contexts (Public) |
| Directory cache invalidate | `BIF_CTRL` b3 pulsed | Yes: same bit (Public) |

What the SGX535 adds:

- **BRN_23944** (revisions 1.1.3 and 1.2.1): before the soft reset, pause the
  BIF (`BIF_CTRL` b1), wait, and if `BIF_INT_STAT` holds a fault, write pause
  with clear-fault (b4), wait, write pause alone, and wait (Public). Now
  `PVRSGX_QUIRK_BRN_23944` on the SGX535 family, done in `pvrsgx_reset()`. It
  is set for every revision: on one without the erratum it costs three
  register writes.
- **The 2D requestor.** The SGX535 has 2D hardware and no PTLA, and the GPL
  driver points the 2D's `BANK0` index (b16 to b19) at the EDM's list (Public).
  The SGX545 path leaves it 0. It only matters once something drives the 2D, and
  the 2D's writes go through the TA's index, not this one (Open HW, below).
- **BRN_23410** (revisions up to 1.2.1): the TA's `BANK0` index (b4 to b7)
  also on the EDM's list (Public). An open driver runs 1.2.1 without it (Open
  HW), so the SGX545 routing is the first thing to try. It waits for the
  board's revision, and gate 2 runs no TA.
- **`BIF_MEM_REQ_STAT`**: the reads field is b0 to b7 on the SGX535, b0 to b10
  on the SGX545 (Public). The idle wait in `pvrsgx_fw.c` masks with the
  SGX545's width. The SGX535's
  table now carries its own mask (`bif_mem_req_stat_reads`).

## Gate 2a: the reset and the lists (passed 2026-12-24)

With `bringup_gate=2`, after gate 1's log line, `bif_bringup()` in
`pvrsgx_device.c`:

1. Saves `CLKGATECTL`, then forces every unit's clock on (0x00111111), as an open
   Poulsbo driver does throughout. The microkernel start's automatic gating waits for
   later gates.
2. Runs `pvrsgx_reset(sdev, true)`: BRN_23944, soft reset, lists cleared,
   list 0 on the scratch directory with the fault loop, then `BANK0` EDM = 15,
   list 15 = the (empty) firmware directory, list 0 = the empty idle
   directory, an invalidate, cores out of reset.
3. Reads back and logs `CLKGATESTATUS`, `SOFT_RESET`, `BIF_CTRL`, `BANK0`,
   lists 0 and 15, `BIF_INT_STAT`, `BIF_FAULT`, `BIF_MEM_REQ_STAT`. It warns if
   a list or the EDM index didn't read back as written, or a fault is pending.
4. Puts the core back: BRN_23944, soft reset of everything, `BIF_CTRL`,
   `BANK0` and every list cleared, `CLKGATECTL` restored. Then identify
   returns `-ENODEV` as at gate 1, and the driver frees the directories, which
   no list points at any more.

What passes: the log line shows `SOFT_RESET` 0, `BANK0` 0x0000000f, list 0 and
list 15 equal to two different page-aligned addresses below 4 GB,
`BIF_INT_STAT` with b0 to b13 clear, `BIF_MEM_REQ_STAT` 0, and no warning.
`CLKGATESTATUS` should show every clock running.

The fault loop may log "reset: page fault" lines when the core was left
mid-request by firmware before Linux. That is not a failure if the loop ends
and the final `BIF_INT_STAT` is clear. Record the addresses.

Stop conditions, as in the board plan: a hang on any read or write, an oops,
`BIF_INT_STAT` fault bits that come back after the loop, or a list that
doesn't read back. Stop and report. No `reboot -f`, no sysrq.

On the CE4100 on 2026-12-24 every pass condition held, with no fault-loop lines
([sgx535.md](sgx535.md#gate-2a-the-first-writes)).

What 2a doesn't prove: the BIF has walked a directory. Every list now points
at real directories, but nothing has issued a request.

## Gate 2b: the first translation (passed 2026-12-24)

A request through the MMU needs a requestor. Without the microkernel, the 2D core is one:
two open Poulsbo drivers drive it from the host, and its command format is public
([sgx535-open-drivers.md](sgx535-open-drivers.md#the-2d-core-settles-gate-2b)). So gate 2b
uses the 2D, and gate 3's first fetch is no longer the first MMU test. The CE4100's BAR 0
is 16 MiB (gap 1), so the slave port is in reach.

It needs a register window of at least 0x8000: the 2D slave port is at 0x4000. If the
CE4100's BAR 0 is smaller (gap 1), gate 2b falls back to gate 3, with one deliberate fault
first: `USE_CODE_BASE` 0 pointed at an unmapped page, and an EDM-requestor fault at that
address expected before the real start.

The 2D writes through `BANK0`'s TA index and reads through its 2D index, so both are
pointed at the list under test. The steps, all with the core as gate 2a leaves it before
it goes back into reset:

1. **A deliberate fault.** `BIF_TWOD_REQ_BASE` at an unmapped 256 MiB window, `BANK0` TA
   and 2D on list 0 (the empty idle directory), and a packet that opens with a fence. On
   Poulsbo that fence faults at exactly the request base. Expect `BIF_INT_STAT` b2 (the TA
   requestor) with b14 (write), and `BIF_FAULT` at the base. Then BRN_23944's pause and
   clear-fault, and a reset.
2. **A fill through a mapped page.** One page mapped in the firmware directory on list
   15, `BANK0` TA on list 15, `BIF_TWOD_REQ_BASE` at its window, `2D_ALPHA` set (0xff00 is a **Lead**: try it, record what the board needs). Then a
   1×1-page ARGB8888 fill with no leading fence and a trailing flush, waited for on
   `2D_SOCIF` reading 0x80, `2D_BLIT_STATUS` b24 clear and `EVENT_STATUS` b27, with a
   bounded poll. The CPU reads the color back. That proves a walk through list 15, a PTE,
   and a write.
3. **EDM-protect (gap 6).** The same page mapped EDM-protected in a client directory
   on list 0, filled through the TA route. Expect a fault and the word unchanged, as on
   Poulsbo. That decides how much BRN_23410's option 1 would protect, if it is ever
   needed.

Every wait is bounded; a timeout puts the core back in reset and stops. Each step logs
`BIF_INT_STAT`, `BIF_FAULT`, `2D_SOCIF` and `2D_BLIT_STATUS`.

### What the driver does at `bringup_gate=3`

`twod_bringup()` in `pvrsgx_device.c` runs after gate 2a's checks pass, before the core
goes back into reset. The 2D's registers and command words are mainline gma500's
(`psb_reg.h`, Public): `2D_SOCIF` and `2D_BLIT_STATUS` for idle, the slave port at 0x4000
fed in bursts of at most 0x60 words and posted with a read, surface addresses as byte
offsets from `BIF_TWOD_REQ_BASE`. Each job is one 32×32 ARGB8888 fill (stride 128 bytes,
exactly one 4 KiB page): destination surface, a blit with `USE_FILL` and ROP 0xf0f0, the
color, position and size, then a flush. It waits up to 100 ms for a fault in
`BIF_INT_STAT`, or for the 2D idle with `EVENT_STATUS` b27.

1. `BIF_TWOD_REQ_BASE` 0x30000000, nothing mapped there, `BANK0` as gate 2a leaves it
   (the TA and 2D on list 0, the empty idle directory). The fill must fault. Recovery is
   `pvrsgx_reset()` with the fault pending: BRN_23944's clear-fault branch, then the
   reset's fault loop. Both run here for the first time.
2. One page, prefilled 0xdeadbeef, mapped at 0x40000000 in the firmware directory (list
   15); `BANK0`'s TA and 2D indices on list 15. The fill writes 0x12345678 and the CPU
   counts the words.
3. The same page mapped EDM-protected at 0x50000000 in a fresh client directory on list
   0, with `BANK0` back to the EDM alone. The fill must fault and leave every word
   0xdeadbeef.

Each step logs `BIF_INT_STAT`, `BIF_FAULT`, `2D_SOCIF`, `2D_BLIT_STATUS` and
`EVENT_STATUS`, and a step that fails ends the gate. Then the core goes back into reset as
at gate 2a, `BIF_TWOD_REQ_BASE` is cleared, and the page, its mappings and the client
directory are freed.

On the CE4100 on 2026-12-24 all three steps came out as planned, with `2D_ALPHA` left
alone ([sgx535.md](sgx535.md#gate-2b-the-first-translation)).

`2D_ALPHA` is left alone. Its value is a **Lead**, so it stays out of the code:
`powervr_sgx.bringup_2d_alpha=<value>` writes it before each job, for a board run that
needs it.

The SGX545 heap layout (`pvrsgx_core.c`) fits for later gates: 32 bits, the EDM's PDS data
reachable over the full range. Gate 2b doesn't need it.

## What stays the same elsewhere

The SGX545 and SGX530 never take these paths: the family table is the only
one with `PVRSGX_QUIRK_BRN_23944`, the parameter and `bif_bringup()` exist
only with the option, and the reset's errata check is dead code without it
(`IS_ENABLED()`). Nobody has compared the option-off objects byte for byte
yet. The KUnit
case `core_test_sgx535` checks the quirk is on the SGX535's family.
