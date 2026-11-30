# SGX530: the stock's two transfer commands, and the PDS cache status

**2026-11-30, the OMAP3630 test board: one more observation-only capture boot, RAM-booted;
the SD boot restored and verified after it.** It follows 2026-11-30-0615.

## The two commands (O)

The capture kernel's snapshot hook kept the stock client's first two transfer commands, the
two back-to-back uploads of 0615. Only the words from each command's start were kept.
- The ISP/PBE part (words 0-15) is the same in both, and the same as in our commands' first 16
  words, apart from addresses.
- What differs is sync bookkeeping only. Job 1 carries one source sync, job 2 none; the
  destination sync addresses move; and the read- and write-pending counts step from 0 to 1
  and from 1 to 2.
- The kick's words are the same.

Nothing in the command tells the hardware that this is a second transfer. Our microkernel
reads nothing past word 16 but +0x194 and never looks at source syncs, so filling them in
ours can't change the hang. I didn't test it on the board.

## PDS_CACHE_STATUS (C)

Ours ends the first transfer with 0x138 = 0x110 (the INV3 done bits of both data-store caches),
and they stay set. The stock's 0x138 never reads nonzero (0615's sampler). They come from our
transfer's 3D-side invalidate: without it, 0x138 stays 0, the first transfer still runs, and
the second still hangs. Writing 0x1ff to PDS_CACHE_HOST_CLEAR doesn't clear them. Writing the
invalidate requests (0xad4, 0xae0, 0xa08) back to 0 after the wait changes nothing. Not the
cause.

## Next

Nothing sampled so far separates our second transfer from the stock's. I'm going back to the
TA; the second transfer stays open.
