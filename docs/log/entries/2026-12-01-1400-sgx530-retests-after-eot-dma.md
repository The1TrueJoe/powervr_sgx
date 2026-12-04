# SGX530: the two parked problems, retested after the end-of-tile change

**2026-12-01, the OMAP3630 test board, RAM only, fresh boots for the TA runs. Released clean.**
2026-12-01-1000 changed how the end-of-tile task uses storage: its PBE words by DMA, no
temporaries, attribute size 128. Both parked problems were retried with that in place.

## The second transfer (C)

Modules without the driver's USE reset, 0xa64 set to the new value (`probe_xfer`), and the
blit's DMA'd end-of-tile program, the GPU kept powered: the first copy is exact, the next times
out as before. The storage the old end-of-tile temporaries took was not what the USE holds.
The USE reset before each transfer stays (2026-11-30-1700).

## The TA's page-0 fault (C)

The 11-30 recipe (direct state mode with the SGX535 state copy, the quiet microkernel image)
still faults at address 0 with the TA as requestor, now with 0xa64's new value in the render
too. With the storage remedies the end-of-tile needed:
- vertex partitions 1, 6 or 7 (`DMS_CTRL` through `probe_a74`): the same fault; 4: a timeout
  before the TA command is taken;
- the state update's info word with 0x10, 0x40 or 0xf0 in its low byte (the field the size of
  the state task's attributes is most likely in): the same fault.

So the TA's fault isn't the output overlap the end-of-tile task had. It stays parked.
