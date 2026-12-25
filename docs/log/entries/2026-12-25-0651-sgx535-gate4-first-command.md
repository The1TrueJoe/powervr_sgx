# SGX535: every kick runs, and the first command is taken (gate 4)

On a CE4100 board (SGX535 1.2.1), 2026-12-25, after gate 3's start, no kick launched a
microkernel task again, whatever the kicker count, though the init task ended.

**The cause: the core reads the kicker word through its data cache.** The init script's
0x804 write sets b28, a data cache invalidate (`EVENT_STATUS` b26 when done, the SGX545's
`MADD_CACHE_INVALCOMPLETE`), so the init kick read a fresh word. Every later kick read the
cached first count. With the invalidate between the count and the kick, each kick launches
a task; without it, none ([sgx535.md](../../porting/cores/sgx535.md), "Gate 4").

The driver now invalidates before each SGX535 kick (`PVRSGX_QUIRK_KICKER_DC_INVAL`,
`pvrsgx_fw_kick()`): the wait takes about 2 us, no timeouts. With it the heartbeat follows
every kick, and gate 4's `PROCESS_QUEUES` goes through the CCB and is counted.

Ruled out on the way: the kicker count's value, a task that doesn't end (markers before and
after init's end), the event program's data size and DOUTU words, the event enable bits,
and the timer (it runs, with a period near 0.6 s on this board).

Next: the 3D clear by the transfer path.
