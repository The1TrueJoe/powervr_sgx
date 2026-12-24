# driver-diff

The gallium driver's output, compared before and after a change. CI runs it
on every pull request that touches Mesa (`.github/workflows/driver-diff.yml`),
with the pull request's tree and with its base on `dev`, and fails on any
difference ([docs/MESA-LAYOUT.md](../../../docs/MESA-LAYOUT.md), "Proving a
move changes nothing").

`driver_diff.sh CHECKOUT WORK OUT` builds the checkout's Mesa with the
[drm-shim](../../src/sgx/drm-shim/README.md), then runs each program in
`programs.txt` as the SGX545 and as the SGX530, under EGL surfaceless. For
each it keeps:

- `exit`: the exit status;
- `code/`: every compiled program (`SGX_DUMP_CODE`);
- `jobs`: every submitted job (`SGX_DUMP_JOBS`);
- `log`: the program's output, which is not compared (it can hold timings).

`compare.py BASE HEAD` compares two such outputs and exits 1 on a difference.
Both must come from the same machine: libm and other code that picks its path
by the CPU write different bytes on another, so CI builds and runs both sides
in one job.
A pull request that changes the driver's output on purpose carries the
`driver-change` label and says what changed.

`unstable.txt` lists the mappings whose contents differ between two runs of
the same driver: buffers the CPU fills with bytes it never set. They are
compared without their contents, the commands and code still in full. A
program listed `*` has its jobs compared without their mappings at all, since
which buffers it maps can change too. Each line is a driver bug to fix, and
goes once it is, except `sgx_xfbidle`'s (the winsys's buffer cache timing).

CI runs the head twice (`SGX_DIFF_RUNS=2`, into `OUT/again`), and
`compare.py` checks the two runs against each other first. Anything they
disagree on that `unstable.txt` doesn't list fails the check, even with
`driver-change`. A listed mapping both runs agree on is reported, so the list
only ever names what still moves.

The shim, the programs and their list come from the pull request's tree on
both sides, so a change to them is compared against itself. A program belongs
in the list if it uses EGL and GLES only and draws a fixed scene with no timed
loop: two runs must submit the same jobs.
