# SGX535 gate 2: the MMU and the BIF

Gate 2 in [sgx535.md](sgx535.md#bring-up-gates) is the BIF reset and set-up
on the SGX545's sixteen-list path, then a first translation through it. This
page is the plan, and what the driver on `sgx535-bringup` does so far. Tags
are the fact sheet's: **Public**, **Open HW**, **Board**.

Nothing here runs without `CONFIG_DRM_POWERVR_SGX_SGX535=y`, and nothing
writes to the GPU unless the module is loaded with
`powervr_sgx.bringup_gate=2`. The default (`1`) is the read-only gate 1.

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
  The SGX545 path leaves it 0. It only matters once something drives the 2D.
- **BRN_23410** (revisions up to 1.2.1): the TA's `BANK0` index (b4 to b7)
  also on the EDM's list (Public). That is the isolation decision the fact
  sheet describes. It waits for the board's revision, and gate 2 runs no TA.
- **`BIF_MEM_REQ_STAT`**: the reads field is b0 to b7 on the SGX535, b0 to b10
  on the SGX545 (Public). The idle wait in `pvrsgx_fw.c` masks with the
  SGX545's width. It needs a per-core mask before gate 3.

## Gate 2a: the reset and the lists (in the code)

With `bringup_gate=2`, after gate 1's log line, `bif_bringup()` in
`pvrsgx_device.c`:

1. Saves `CLKGATECTL`, then sets it as the microkernel start does: every unit
   automatic, the DPM on.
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
`CLKGATESTATUS` should show the DPM clock running (b16).

The fault loop may log "reset: page fault" lines when the core was left
mid-request by firmware before Linux. That is not a failure if the loop ends
and the final `BIF_INT_STAT` is clear. Record the addresses.

Stop conditions, as in the board plan: a hang on any read or write, an oops,
`BIF_INT_STAT` fault bits that come back after the loop, or a list that
doesn't read back. Stop and report. No `reboot -f`, no sysrq.

What 2a doesn't prove: the BIF has walked a directory. Every list now points
at real directories, but nothing has issued a request.

## Gate 2b: the first translation

A request through the MMU needs a requestor. Without the microkernel there are
two candidates:

| Requestor | How | Proves | Cost |
|---|---|---|---|
| The 2D, from the host | Point `BANK0`'s 2D index at a list, map one page, write a solid-fill command into the 2D slave port, read the page from the CPU; then fill an unmapped address and expect a 2D-requestor fault with that page in `BIF_FAULT` | A walk, a write through a PTE, a fault with its address and requestor, all without the USSE | The 2D command format and slave port, from mainline gma500's former Poulsbo 2D code (GPL; to check it still exists in history and what it covers), and whether the CE4100's BAR has the slave port where the Poulsbo's does (Board) |
| The EDM, at gate 3 | Map the microkernel image in the firmware heap on list 15, kick, and the USSE's first fetch walks list 15 | A walk, through the path gate 3 needs anyway | Needs the init script and event PDS values (gaps 8, 9): a failure doesn't say whether the MMU or the start is wrong |

The plan: try the 2D first if its facts turn out public and small, since it
isolates the MMU. Otherwise go straight to gate 3. Then add one deliberate
fault there: point `USE_CODE_BASE` 0 at an unmapped page in a first run, and
expect an EDM-requestor fault at that address before the real start. Either way:

- The heap layout is the SGX545's (`pvrsgx_core.c`): 32-bit, the EDM's PDS
  data reachable over the full range (Public: `EDM_VERTEX_PDSADDR_FULL_RANGE`).
  The SGX535 family gets `.heaps` pointing at the SGX545's table, and nothing
  else changes for gate 2b.
- Gap 6 (whether the PTE's EDM-protect bit is honored) is a gate 2b test:
  map a page EDM-protected in a client directory, have a non-EDM requestor
  (the 2D on a client list) write it, and expect a fault. It decides how much
  BRN_23410's option 1 protects.

## What stays the same elsewhere

The SGX545 and SGX530 never take these paths: the family table is the only
one with `PVRSGX_QUIRK_BRN_23944`, the parameter and `bif_bringup()` exist
only with the option, and the reset's errata check is dead code without it
(`IS_ENABLED()`). Nobody has compared the option-off objects byte for byte
yet. The KUnit
case `core_test_sgx535` checks the quirk is on the SGX535's family.
