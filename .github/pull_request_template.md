<!-- Thanks! Pull requests go to `dev`. CONTRIBUTING.md and docs/CORES.md have the rules.
     The checks do most of the bookkeeping: a bot comment lists any failing check with
     the command that fixes it. -->

## What and why



## Cores

- **Touched:** <!-- SGX530 / SGX531 / SGX535 / SGX544 / SGX545 / shared code. The "core:" labels follow from the paths. -->
- **Tested:** <!-- each core, the board or machine, and what you ran (dEQP, piglit, a test program, a frame). "Not tested" is a fine answer; say why. -->

## Output and gates

<!-- Delete the lines that don't apply. -->
- [ ] No compiled output changes: `driver-diff` and `shader-diff` stay identical.
- [ ] Output changes on purpose. Ask for (or add) the `driver-change` or `shader-change`
      label and paste the counts the diff prints:
- [ ] A microkernel golden (`ukernel/golden/`) changes on purpose. Which, and why:
- [ ] Performance: real-application numbers before and after (FPS, frame time); the
      `bench: <core>` label asks the board lab for perf rounds. A change that trades speed
      for correctness keeps a fast path or makes the slow one opt-in.

Board gates are automatic: `required-gates` labels the pull request `gate: <core>` when
the change can affect that core, and the board lab runs it and posts the result
(CONTRIBUTING.md, "Board gates"). On a pull request from a fork, the lab waits until a
maintainer applies `lab: approve` to run board tests on it.

## Checklist

- [ ] Every commit is signed off (`git commit -s`), certifying the [Developer Certificate of Origin](https://developercertificate.org/).
- [ ] `tools/lint/lint.sh` passes, or the `lint` check does.
- [ ] Nothing here comes from a vendor's closed driver: no source, binaries, disassembly or decompiler output, and no addresses into closed binaries. New hardware facts are in `docs/` with how they were established.
- [ ] Any code for an unfinished core is gated: off unless a module option asks for it.
