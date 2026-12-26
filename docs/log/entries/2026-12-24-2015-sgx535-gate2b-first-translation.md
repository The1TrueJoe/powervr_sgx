# SGX535: gate 2b, the first translation, on the CE4100

**2026-12-24 20:15 UTC. A CE4100 box on Linux 7.3.3 with powervr_sgx 32acf773. The 2D core,
fed from the host, as the first requestor through the SGX535's MMU.**

## The run

```text
modprobe powervr_sgx enable_sgx535=1 bringup_gate=3
```

After gate 2a's reset and lists, three 32×32 ARGB8888 fills, each one page:

```text
2D unmapped fill: ret 1 BIF_INT_STAT 0x00004004 BIF_FAULT 0x30000000 2D_SOCIF 0x00000080 2D_BLIT_STATUS 0x01000000 EVENT_STATUS 0x20000000
2D after the unmapped fill's reset: ret 0 BIF_INT_STAT 0x00000000 BIF_FAULT 0x00000000 2D_SOCIF 0x00000080 2D_BLIT_STATUS 0x00000000 EVENT_STATUS 0x20000000
2D mapped fill: ret 0 BIF_INT_STAT 0x00000000 BIF_FAULT 0x00000000 2D_SOCIF 0x00000080 2D_BLIT_STATUS 0x00000001 EVENT_STATUS 0x28000000
2D mapped fill: 1024 of 1024 words hold 0x12345678, word 0 0x12345678
2D EDM-protected fill: ret 1 BIF_INT_STAT 0x00000004 BIF_FAULT 0x50000000 2D_SOCIF 0x00000080 2D_BLIT_STATUS 0x01000001 EVENT_STATUS 0x20000000
2D EDM-protected fill: faulted, 1024 of 1024 words unchanged
2D after the EDM-protected fill's reset: ret 0 BIF_INT_STAT 0x00000000 BIF_FAULT 0x00000000 2D_SOCIF 0x00000080 2D_BLIT_STATUS 0x00000000 EVENT_STATUS 0x20000000
```

## What it settles

- The SGX535's MMU translates with our directory and PTE format: the fill through list 15
  wrote all 1024 words, and the CPU read them back.
- A fault names the exact address and the requestor: 0x30000000, TA (b2) with b14 for the
  unmapped write. The 2D's writes do go through `BANK0`'s TA index.
- EDM-protect is honored on the TA route (gap 6): the protected page faulted and was left
  as it was. BRN_23410's option 1 can rely on it.
- BRN_23944's clear-fault branch works after a real fault: every reset left `BIF_INT_STAT`
  0 and the 2D idle.
- The 2D needs no `2D_ALPHA` write for a plain fill.

The driver's teardown warned once, about freeing the client directory with the page still
mapped (after the core was back in reset). Fixed in 168911d1.

## Next

Gate 3: the microkernel. The image (`build.py sgx535`) loads, and the init kick on
`EVENT_KICK` should bring up `INIT_STATUS` b0. It needs the init script's part 2 values,
the event PDS registers, and fw.c's `BIF_MEM_REQ_STAT` mask made per-core.
