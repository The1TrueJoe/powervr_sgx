# SGX530: the stock's TA command, and 0x72c

**2026-11-30, the OMAP3630 test board: RAM-only runs with a fresh boot before each, plus one
observation-only capture boot. The SD boot was restored and verified after it.** It follows
2026-11-30-0945, with the same TA recipe. Every run below still faults at address 0, with
the TA as the requestor.

## A correction to 0945

The capture kernel's TA-kick snapshot (CAP-SNAP) copies the TA command's *shared* part and
the 2 KiB of ring after it. It isn't the kernel CCB's command, as 0945 says. The
tiling-engine words sit before the shared part, so that capture didn't reach them.

## The client's TA command (O)

A new capture hook copies each TA command as the client wrote it, searching back from the
shared part for the command's own size word. Neither command matched the exact rule (a
command ending at the shared part), so both copies are the looser match, and part of each
was stale ring memory. I purged that part and kept the command words. In the first command:
- **Word 0 is 0x800**, and the command begins like ours (flags, PDS words, addresses).
- **There are two tiling-engine blocks.** The first has MTILE1/2 0x01004004, SCREEN 0x3003,
  MTILE 0x10, then 0, 0x50000, MTE_CTRL 0x1a2, region table 0x0c800640, tail pointers
  0x0c8000c0, W compare and clamp 0x358637bd, MTE_SCREEN 0x3f03f, 0, 0, the TA request
  base, and then **0x88**. The second has MTILE1/2, MTILE, region table 0x0c800c00, tail
  pointers 0x0c800a00, and VDM stream 0x47020.
- **The register trace of 0945 matches:** the second block is what the TA runs with, and the
  first is what the registers hold at the 3D. The 0x88 is MTE_MULTISAMPLECTL (0x250), which
  the trace shows at 0x88 during the TA.

Ours writes 0x88 from the same position, but the SGX545 table sent it to 0x230 (before
#119), and 0x250 is never set.

## 0x72c (C)

As the stock's TA starts, 0x72c and 0x730 show one more DPM allocation, and its free list has
one page fewer right after the load. Ours never gets that allocation. None of these gives it
to ours:
- the stock's PDS, ZLS and global thresholds (0x614 0x27, 0x624 0x200, 0x628 0x103ed),
  written before the free-list load;
- DPM_STATE_CONTEXT_ID 5 before the load;
- the EVM INIT;
- a 3D free-list load at the TA as well, which the stock's first kick does.

## Also tried (C)

MTE_MULTISAMPLECTL = 0x88, with and without TE_PSG = 0x01000000, before the kick. With 0x88,
the DPM allocates nothing, but the fault stays.

## Next

The two remaining differences are the stock's double-buffered TE structures and the extra
DPM allocation. The VDM stream base is small in the stock's command (0x47020), so check
whether the 530's VDM takes it relative to a base.
