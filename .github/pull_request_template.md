<!-- Thanks! Pull requests go to `dev`. CONTRIBUTING.md and docs/CORES.md have the rules. -->

## What and why



## Cores

- **Touched:** <!-- SGX530 / SGX535 / SGX544 / SGX545 / shared code -->
- **Tested:** <!-- each core, the board or machine, and what you ran (dEQP, piglit, a test program, a frame). "Not tested" is a fine answer; say why. -->

## Shared code

<!-- Delete the lines that don't apply. -->
- [ ] This changes no shared code (only one core's own files and table entries).
- [ ] This changes shared code, and every core's microkernel golden hash (`ukernel/golden/`) stays identical.
- [ ] This changes a golden on purpose. Which, and why:
- [ ] SGX545 hardware gate: run on <!-- board -->, or not run (the maintainer runs it).

## Checklist

- [ ] Every commit is signed off (`git commit -s`), certifying the [Developer Certificate of Origin](https://developercertificate.org/).
- [ ] Nothing here comes from a vendor's closed driver: no source, binaries, disassembly or decompiler output, and no addresses into closed binaries. New hardware facts are in `docs/` with how they were established.
- [ ] Any code for an unfinished core is gated: off unless a module option asks for it.
