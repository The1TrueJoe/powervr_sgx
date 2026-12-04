# SGX530: the TA's page-0 fault, by elimination

**2026-11-30, the OMAP3630 test board, RAM only, a fresh boot before each run. Released
clean.** It follows 2026-11-30-1230, with the same TA recipe. Every run below still faults
at address 0, with the TA as the requestor.

## The state's contents don't matter (C)

The state block cut down to a presence mask and ISP A (two dwords), with no draw, faults the
same way. So does the mask with ISP A, the PDS state and the MTE control. The MTE signature
reads 0x40 in each case, whatever the block holds. TE_STATE's ISP_STATE_ID reads 1: the TE
took one state.

## Not the TA's registers (C)

- **The TE table limited to registers TI's header names:** this drops the SGX545's writes
  to 0x2a8, 0x2b0, 0x2b4, 0x2d0, 0x2d4, 0x324, 0x364-0x374 and 0x74c, which the 530 doesn't
  name. No change.
- **A bit set in the state emit's first-operand field** (0x4000 or 0x100000 in word 0):
  no change, so that operand isn't an address the TA follows.

## Not a pointer in our structures (C)

The microkernel filled each zeroed TA-side buffer with a mapped address just before the kick:
- the tail pointers;
- the 0x40, 0x50 and 0x88-byte TA blocks;
- the TE region table and the 3D region headers.

The fault stays at 0 in each case. The TE still writes the region table's coordinate words,
but leaves the pointer words it would fill as they are.

## What that leaves

The stock's DPM makes one allocation at the start of its TA that ours never makes (0x72c and
0x730, 1030). A TE or MTE write through that missing page, at page 0, would fit everything
above. What makes the DPM allocate it is still unknown: the thresholds, the context ID, the
EVM INIT and a 3D list load don't (1030).
