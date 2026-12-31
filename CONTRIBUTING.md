# Contributing

Thank you for helping! This project builds an open driver stack for the PowerVR SGX GPUs:
the Linux kernel driver, the Mesa driver and compiler, and an open microkernel. It started
on the SGX545, and support for other SGX cores is welcome.

## Before you start

- **Open an issue first** for anything larger than a fix, so we can agree on the approach.
  For a new GPU core, use the "New SGX core" issue template.
- **Branch from `dev`** and send pull requests to `dev`. `main` holds releases.

## The rules every contribution follows

1. **Nothing proprietary in the repository.** Nothing from Imagination's or a chip vendor's
   closed drivers: no source, no binaries, no disassembly listings or decompiler output.
   Everything here must stay redistributable under its open license, and acceptable
   upstream.
2. **Hardware facts come with evidence.** When a change depends on how the hardware behaves,
   say how you know: a test on real hardware, a capture, or a documented source. The
   process is in [docs/CLEANROOM.md](docs/CLEANROOM.md). Shipping code is written from
   `docs/`, so new hardware knowledge goes into `docs/` first.
3. **Sign off your commits** (`git commit -s`). Your `Signed-off-by` line certifies the
   [Developer Certificate of Origin](https://developercertificate.org/): that you wrote the
   change, or have the right to submit it under the file's license. The kernel driver goes
   to Linux, which requires it. The `pr-gate` check fails on a commit that has no sign-off;
   `git rebase --signoff dev` adds it to commits
   already made.
4. **Keep each file's license.** Every file starts with an SPDX line; new files use MIT,
   except under `drm/`, which is GPL-2.0-only as Linux requires. See [LICENSE](LICENSE).
5. **Test on hardware** and say what you ran. Changes that touch the GPU need at least the
   checks for their area in [docs/porting/](docs/porting/).

## Working on a core

Each core's tier and state are in [docs/CORES.md](docs/CORES.md).

- **Branches:** name a topic branch for one core `core/<core>/<topic>`, for example
  `core/sgx535/first-triangle`. Work for every core keeps the usual names (`fix/`,
  `sgx/`, `docs/`, `ci/`). There are no long-lived core branches.
- **Land on `dev` as you go.** A core that isn't supported yet stays gated: the driver
  leaves it alone unless a module option asks for it, so unfinished work can merge early.
- **Shared code:** a change to code every core runs must not change any other core's
  output. Every core's microkernel golden hash stays identical unless the pull request
  explains why, and a change to shared code passes the SGX545's hardware gate.
  [docs/CORES.md](docs/CORES.md#the-shared-code-rule) has the details.
- **In the pull request, say** which cores it touches, which you tested, and on what
  hardware. The pull request template asks for it.
- **Checks report back on their own.** Labels for the cores and areas a change touches go on
  automatically, and while a check fails, one bot comment lists each failing check with the
  command that fixes it. The comment is edited in place as the checks run again.

## Board gates

A change that can alter what a core runs passes that core's hardware gate before it merges.
The `required-gates` check works out which gates a pull request needs
([`.github/gates.toml`](.github/gates.toml)) and labels it `gate: <core>`:

- kernel files the core runs (a shared kernel file counts for every core);
- a change to the core's microkernel golden in `ukernel/golden/`;
- a change to the core's compiled output, found by `driver-diff` or `shader-diff` (the pull
  request carries `driver-change` or `shader-change`).

A pull request that changes no output and no kernel file needs no gate. The board lab picks
up the label, runs the gate and posts the result as a `lab/<core>-gate` status. More lab runs
are a label away: `bench: <core>` for perf rounds (`lab/<core>-perf`), `smoke: <core>` for
module load and unload cycles (`lab/<core>-smoke`). `required-gates` passes once every
needed gate, and every run a label asks for, has passed. You don't need to ask anyone or
check back: the pull request's checks show where it stands.

A maintainer applies `lab: approve` to run board tests on a fork's pull request: the lab runs
code from a fork only then, counts the label only from a person with write access (not a bot,
and never `required-gates` or the labeler, which don't touch it), and takes it off when it
queues the jobs, so each new push needs it again. Until then the lab's status
stays pending. A maintainer can add a gate by hand
with its label, or waive the gates with `gate: waived`.

When `driver-diff` or `shader-diff` fails because the change is meant to move output, ask
for the `driver-change` or `shader-change` label in the pull request (or add it, if you
can). `required-gates` re-runs the failed diff once the label is on.

## Performance PRs

A change that makes the driver faster and breaks nothing can merge without a review. The board lab does the
measuring and the `lab/fast-lane` status says whether the pull request qualifies:

- **What the lab runs.** The core's gate (`lab/<core>-gate`) against the same boot's base build: every
  pass-to-fail is a regression. The perf run (`lab/<core>-perf`) alternates base and your build on one board in
  one boot, several rounds each, and compares medians. A pull request that carries a `gate: <core>` label gets
  the perf run without asking; `bench: <core>` asks for one on any other pull request.
- **What counts as faster.** Each metric has a band: three times the board's own run-to-run noise, measured
  from the lab's history of `dev`, and at least 1%. `faster` means at least one metric better beyond its band
  and none worse. `neutral` means every metric within its band. `slower` means any metric worse beyond its
  band. Frame times (`-ms`) are better when lower. The pull request gets one comment with the table.
- **What merges by itself.** `faster` or `neutral`, a green gate, and green `pr-gate`, `lint` and
  `required-gates`, from a maintainer or an author listed in
  [`.github/trusted.yml`](.github/trusted.yml): auto-merge turns on, tied to the head commit, so a new push
  runs the lab again. Anyone else gets the same checks and still needs a maintainer's approval.
- **What never merges by itself.** A change to `.github/`, `tools/ci/`, `tools/lint/`, a uAPI header, a
  microkernel golden or an expected-fail, flake or skip list: what decides what passes is not edited by a pull
  request that merges unattended. A `slower` verdict also waits for a person: a correctness fix that costs
  speed is fine, with a maintainer's approval and the reason in the pull request.
- **Forks.** The lab runs a fork's code on the boards only after a maintainer's `lab: approve`, or at once for
  an author in `trusted.yml`.
- **After the merge.** The lab measures every `dev` commit. A nightly run that is slower than the one before
  it beyond the bands is bisected over the commits between them; the culprit gets an issue with the numbers and
  a draft revert pull request. A revert never merges by itself.

## Merging

Pull requests merge themselves, as merge commits, once every required check passes
(`pr-gate`, `lint` and `required-gates`; the Lint and Board gates sections
explain them). The `automerge` workflow turns GitHub's auto-merge on when:

- a maintainer opened the pull request against `dev`; or
- a maintainer approved its latest commit. That approval covers that commit only:
  auto-merge is tied to it, and a later push needs a new approval. For a pull
  request from anyone else, or one whose branch is in a fork, this is the only way in; or
- a maintainer opened it against `main` or a release branch and a maintainer
  labeled it `automerge`; or
- it is a faster-or-neutral change from a maintainer or a trusted author into `dev` and the lab
  posted `lab/fast-lane` for its latest commit (Performance PRs, above).

`do-not-merge` and `design` keep auto-merge off. So does any change under `.github/`,
`tools/ci/` or `tools/lint/`, and any pull request too large for GitHub to list all its
files: a maintainer merges those by hand. When the `AUTOMERGE_TOKEN` secret holds a
maintainer's token, the workflow can't tell auto-merge that maintainer turned on by hand from
its own, and turns it off on a pull request that has no go-ahead above.

## Style

- Kernel code follows the Linux coding style and passes `checkpatch.pl --strict`.
- Mesa code follows Mesa's style (`.clang-format` in each directory).
- The [lint](#lint) check covers these and the rest of this list where a tool can.
- Commit messages: a short subject in the subsystem's style, then what changed and why.
- Comments are short; background belongs in `docs/`.
- Documentation, comments, messages and the names we choose use American English spelling
  (color, center, behavior, initialize), except names taken from vendor or upstream code.

## Running the tests

These checks run on a development machine with no SGX hardware. For tests that need
`sgx-asm` or `sgx-disasm`, build the standalone tools once (`python3-mako` required) and
point `SGX_ASM` (and `SGX_DISASM` where noted) at the output directory:

```bash
sh ukernel/sgx-asm.sh /tmp/sgx-asm
export SGX_ASM=/tmp/sgx-asm/sgx-asm
export SGX_DISASM=/tmp/sgx-asm/sgx-disasm
```

| Area | Command | Needs | CI |
| :--- | :--- | :--- | :--- |
| Core tables | `python3 tools/cores/gen.py --check` | Python 3 | Yes (`cores-data.yml`) |
| Hardware detector | `python3 tools/detect/test_detect.py` | Python 3 | Yes (`cores-data.yml`) |
| CI core filter | `python3 tools/ci/cores_touched.py --selftest` | Python 3 | Yes (`cores-touched.yml`) |
| Symbolic assembler | `python3 tools/isa/test_symbols.py` | Python 3 | No |
| `sgxregs.sh` mock | `sh tools/regs/test-sgxregs.sh` | POSIX `sh` | No |
| `.usse` format spec | `python3 -I tools/ukernel/test_usse_info.py` | Python 3 | Yes (`usse-format.yml`) |
| `.usse` packer | `python3 drm/tools/mkukfw.py --selftest` | Python 3 | Yes (`powervr-sgx.yml`, `usse-format.yml`) |
| `.usse` image check | `python3 drm/tools/mkukfw.py --check FILE.usse` | Python 3, built `.usse` | Yes (`usse-format.yml`, `mesa-debian.yml`) |
| Firmware feature pin | `python3 drm/tools/ukfw_features_pin.py` | Python 3, `SGX_ASM` | Yes (`ukfw-features-pin.yml`) |
| Microkernel golden | `python3 ukernel/golden/check.py` (or `sgx530`) | Python 3, `SGX_ASM` | Yes (`pr-gate.yml`, `ukernel-golden.yml`) |
| Microkernel emulator | `python3 ukernel/test_emu.py` | Python 3, `SGX_ASM` | No |
| SGX530 emulator | `python3 ukernel/test_sgx530.py` | Python 3, `SGX_ASM` | Yes (`ukernel-golden.yml`) |
| uAPI header and command checks | `sh docs/uapi/check.sh` | `zig`, host `cc`, Python 3 | Partly (`check_layout.c` in `powervr-sgx-upstream.yml`) |

## Lint

The `lint` check runs [`tools/lint/lint.sh`](tools/lint/lint.sh), one job per check. Each
problem shows on its line in the pull request with the command that fixes it. Only the lines
your branch adds are checked, so older code doesn't hold you up. The exception is the
forbidden-names check, which reads every file. To run the same checks before you push:

```bash
git fetch origin
tools/lint/lint.sh                  # every check, against origin/dev
tools/lint/lint.sh python shell     # some of them
LINT_ALL=1 tools/lint/lint.sh text  # every line of every file
```

A check whose tool isn't installed is skipped with a note. CI pins these versions:

| Check | What it checks | Tool |
| :--- | :--- | :--- |
| `names` | Names of private hardware and ruled-out references, listed in `.github/lint/forbidden-names.txt`, appear nowhere outside `.github/` | Python 3 |
| `text` | No em dashes in Markdown prose or in code, no trailing whitespace, a newline at the end of every file | Python 3 |
| `spelling` | Typos and British spellings (the `-our` and `-ise` forms); `tools/lint/codespell-ignore.txt` lists words to leave alone | `codespell` 2.4.3 |
| `python` | `ruff check` with `tools/lint/ruff.toml` | `ruff` 0.17.8 |
| `shell` | `shellcheck -S warning` | `shellcheck` |
| `yaml` | `yamllint` with `tools/lint/yamllint.yml` | `yamllint` 1.38.0 |
| `markdown` | `markdownlint-cli2` with `tools/lint/.markdownlint-cli2.yaml` | `markdownlint-cli2` 0.25.0 |
| `actions` | Workflow files | `actionlint` 1.7.12 |
| `kernel` | `checkpatch.pl --strict` and `kernel-doc` on `drm/` C files; set `KERNEL_SCRIPTS` to a Linux 7.3.3 tree | Perl, Python 3 |
| `mesa` | Mesa's `.clang-format` on the lines you change under `mesa/src/`, as warnings: the driver hasn't been formatted as a whole yet | `clang-format`, `git-clang-format` |
| `commits` | No forbidden names in commit messages or the pull request's title and description. Warnings, never failures, since history isn't rewritten: subjects over 100 characters (75 for kernel patches), `fixup!` or WIP commits | Git |

Sparse runs in the kernel build workflows, not here.

Maintainers carrying in a pull request can let CI make the fixes a tool can make
(spelling, trailing spaces, Python, Mesa formatting) and commit the result after
reading it: `gh workflow run lint-fix.yml -f pr=N`, then `gh run download RUN -n
lint-fix-N` and `git apply lint-fix-N.patch` (`tools/lint/fix.sh` does the same
locally).

## Docs and the website

The website at [telaak.dev/powervr_sgx](https://telaak.dev/powervr_sgx/) is built from this
repository: `site/` holds the Astro project, and it renders `README.md`, `docs/` and the
release notes in `docs/releases/` at build time. Edit the Markdown, not the site, and the site
follows. Relative links between docs become links between pages.

To preview it (Node 22 or newer):

```bash
cd site && npm ci && npm run dev
```

`npm run build && npm run check-links` is what CI runs on pull requests that touch `site/`,
`docs/` or the README. The site is published from `main` together with the apt repository,
by `.github/workflows/apt-repo.yml`.

## Adding a GPU core

Adding a core means a set of table entries and configuration, plus evidence from real
hardware, not a fork of the driver. [docs/porting/](docs/porting/README.md) has the
overview and a checklist for each part, and [docs/CORES.md](docs/CORES.md#adding-a-core)
the steps to land it.
