# SGX530: the stock TA's state program, data segment only (inconclusive)

**2026-11-30, two observation-only capture boots on the OMAP3630 test board. The SD image and
the normal boot were restored and verified after each.** It follows 2026-11-30-0330, which
read the stock TA's VDM control stream, and the TA fault work since (parked).

The aim was the stock's state block: the words its state-update PDS program DMAs to the
MTE, to compare word for word with ours against the TA's fault at page 0. The rule for it
was data only. The program's code, the PDS code heap and USE code were never read, and code
addresses were never followed.

## What was read (O)

- The VDM state-update entry's program address is an offset from `PDS_EXEC_BASE`, not an
  absolute address: read as absolute it isn't mapped in the client's page directory.
- That program's data segment: three 16-byte rows (twelve words), as the entry's info word
  gives. Nothing past the twelfth word.
- Both of the frame's TAs were read. Their first four data words are the same; the rest
  differ. The first two have the shape of a USE task launch, so this program doesn't keep a
  DMA source and control at the start, as the DDK state program we model does.

## Why it's inconclusive

The check for a DMA was a mapped address outside the program's own region, then a word with
the shape of a DMA control. No pair passes it at the same place in both TAs. One TA has one
candidate, and the other's only candidate reads back text. So which data words the DMA uses
can't be told from the data alone, and the block wasn't identified. Nothing from it is used
here.

## Where the TA stands

Parked, as on 2026-11-30-1330: the fault at page 0 stays unexplained, and this lead is closed
without widening the read.
