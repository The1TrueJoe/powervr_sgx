# SGX530: the stock's transfers raise no end of render

**2026-12-01, the OMAP3630 test board: RAM only, plus one observation-only capture boot. The SD
boot was restored and verified after it.** It follows 2026-11-30-2300 (the USE's clock), still
looking for what a transfer leaves behind where we pulse a USE reset. All of our runs here keep
the GPU powered between jobs (runtime PM `on`): when it suspends, the power-up re-init acts
like a reset and hides the hang.

## The stock (O)

A capture boot ran two uploads back to back, with no render between, under the capture
kernel's tight poll of `EVENT_STATUS` and `EVENT_STATUS2` (one read every ~1.7 µs for 20 ms
after each transfer is queued). For both transfers, the only event bit ever set is the timer:
no `PIXELBE_END_RENDER`, no `ISP_END_TILE`, and `EVENT_STATUS2` stays 0. The stock's transfers
end without an end-of-render event.

Two other things from the stock's traces:
- its transfer's pixel-event program sits at `PDS_EXEC_BASE` + 0 (the register reads 0 for a
  transfer);
- its `EVENT_PDS_ENABLE` also enables the SW event (0x2204f00f; ours 0x2204b00f).

## Ours (C)

Ours end on an end of render we raise: the end-of-tile tile word's b27, from the pixel event's
in1 b2.
- **A register poll during two of our jobs** (wip debugfs `regpoll`): job 1's 16 tiles render
  in under 0.5 ms (0x120 pixel tasks per pipe, three microkernel events). At job 2's kick the
  ISP and TSP clocks come on, `EVENT_STATUS2` b3 (TRIG_3D) sets and stays set, and no pixel
  task is issued until the timeout. Job 1 never shows TRIG_3D.
- **Without b27,** job 1 renders all its tiles at once, and TRIG_3D sets about 0.4 ms after
  the render. So TRIG_3D marks the end of one of our renders, not a deferred kick. Clearing
  it (`EVENT_HOST_CLEAR2` = 0x1f) at the transfer's end or start: job 2 still hangs.
- **A transfer finished by a host kick instead of the end-of-render event** (wip debugfs
  `hostkick`, which has to bump the kicker count as a CCB send does, or the PDS starts no
  event; scratch microkernel that completes an in-flight transfer on a kick): job 1
  completes, right. After it, no microkernel event starts at all, from job 2's own kick or
  later host kicks. That doesn't answer whether b27 is the cause; it may be the hack.

## Ruled out (C)

With the GPU kept powered, each leaves job 2 hanging (or failing the other way: its pixel tasks
run and the microkernel faults reading the clear colour as an address, the overlap of its
registers with output partition 0):
- the pixel-event program at `PDS_EXEC_BASE` + 0, as the stock's;
- the stock's `EVENT_PDS_ENABLE` (SW event on);
- pixel partitions 1, 2, 4 or 6 in `DMS_CTRL` (1 and 2 break job 1);
- `DMS_CTRL` set once at init, or written only when it changes, or set back to idle at the
  end;
- 9-tile jobs (a multiple of the 3 partitions);
- the stock's ISP words written at the transfer's end (0x404, 0x410, 0x414, 0x4bc, 0x4c4,
  0x4e4, 0x630, 0x63c: they turned out to be the stock's next render's setup);
- the microkernel launched with temporaries (12 to 32, with or without DOUTU b21): job 1 runs
  clean, job 2 hangs;
- the in1 & 8 task launched with DOUTU b21, as the SGX535's (L);
- an end-of-tile program padded with a `nop.end`.

And two that rule out a microkernel leak: every microkernel task reaches its end (an exit
counter matches the heartbeat), and eight NULL jobs before the first transfer leave it working.

## Where it stands

The driver's USE reset before a transfer stays. The open question is what our 3D leaves in
the USE after an end of render raised from the tile word, which the stock never raises for a
transfer. The next test needs a transfer that completes without that event and without the
microkernel running during the render (on this core its registers overlap pixel output while
pixel tasks run).
