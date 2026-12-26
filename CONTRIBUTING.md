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
   to Linux, which requires it. The `pr-gate` check flags a commit that has no sign-off (a
   warning until v0.3.0, a failure after); `git rebase --signoff dev` adds it to commits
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

## Style

- Kernel code follows the Linux coding style and passes `checkpatch.pl --strict`.
- Mesa code follows Mesa's style (`.clang-format` in each directory).
- Commit messages: a short subject in the subsystem's style, then what changed and why.
- Comments are short; background belongs in `docs/`.
- Documentation, comments, messages and the names we choose use American English spelling
  (color, center, behavior, initialize), except names taken from vendor or upstream code.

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
