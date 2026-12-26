# SGX535: gate 3, the first microkernel start, doesn't complete

**2026-12-24 23:14 UTC. A CE4100 box on Linux 7.3.3 with powervr_sgx e26e2ac1, at
`bringup_gate=4` with every clock forced on.**

The SGX535
firmware loaded, the event PDS base read back at 0x0a68, and the init kick went out,
but `INIT_COMPLETE` never came: init status 0, `EVENT_STATUS` 0x24000000, no BIF fault,
one read left in flight in `BIF_MEM_REQ_STAT`. The driver stopped the core, the module
unloaded, and the board stayed up.

First suspect: the event PDS registers. The vendor stack's state puts an address at
0x0a5c and leaves 0x0a68 to 0x0a70 at 0. The driver now logs 0x0a58 to 0x0a70 on a failed
SGX535 start, for a run that tries 0x0a5c ([sgx535.md](../../porting/cores/sgx535.md)).
