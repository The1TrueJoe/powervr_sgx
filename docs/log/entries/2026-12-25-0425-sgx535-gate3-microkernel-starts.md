# SGX535: the microkernel starts (gate 3)

On a CE4100 board (SGX535 1.2.1), 2026-12-25, the open microkernel starts: init status 1,
no BIF fault, the diagnostic image's markers and heartbeat in the control block, `rmmod`
clean. Three things stood in the way, each found on the board
([sgx535.md](../../porting/cores/sgx535.md), "Gate 3"):

- **The kicker count.** A kick whose kicker word is 0 isn't taken, and a reset leaves
  the count at 0, so the init kick launched nothing. With an unmapped event program base,
  an unmapped code base or every `EVENT_PDS_ENABLE` bit set, nothing faulted until the
  word was 1. The SGX530 has the same rule (`PVRSGX_QUIRK_KICKER_SKIP_ZERO`).
- **The event program.** The SGX535 lacks the 2-dword PDS data interleave; it uses the
  SGX530's EDM launch.
- **The register bank.** The event task's `r` registers take no write in any encoding
  (`limm`, the bitwise class, `mov` with every mask form, `imae`) and read fixed values.
  Its 36 primary attributes take them all, so the SGX535 image assembles its working
  registers as `pa<n>`. `skipinv` stops a write there. A scratch page mapped at device
  address 0 (`probe_kpage=1`) caught the stores while `r17` read 0.

Next: the heartbeat on a kick with no command, then the first command through the CCB.
