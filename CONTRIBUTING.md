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

## Merging

Pull requests merge themselves, as merge commits, once every required check passes
(`pr-gate`, `lint` and `required-gates`; the Lint and Board gates sections
explain them). The `automerge` workflow turns GitHub's auto-merge on when:

- a maintainer opened the pull request against `dev`; or
- a maintainer approved its latest commit. That approval covers that commit only:
  auto-merge is tied to it, and a later push needs a new approval. For a pull
  request from anyone else, or one whose branch is in a fork, this is the only way in; or
- a maintainer opened it against `main` or a release branch and a maintainer
  labeled it `automerge`.

`do-not-merge` and `design` keep auto-merge off. So does any change under `.github/`,
`tools/ci/` or `tools/lint/`, and any pull request too large for GitHub to list all its
files: a maintainer merges those by hand. When the `AUTOMERGE_TOKEN` secret holds a
maintainer's token, the workflow can't tell auto-merge that maintainer turned on by hand from
its own, and turns it off on a pull request that has no go-ahead above.

## Style

- Kernel code follows the Linux coding style and passes `checkpatch.pl --strict`.
- Mesa code follows Mesa's style (`.clang-format` in each directory).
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
| `sgxregs.sh` mock | `sh tools/ddk/test-sgxregs.sh` | POSIX `sh` | No |
| `.usse` format spec | `python3 -I tools/ukernel/test_usse_info.py` | Python 3 | Yes (`usse-format.yml`) |
| `.usse` packer | `python3 drm/tools/mkukfw.py --selftest` | Python 3 | Yes (`powervr-sgx.yml`, `usse-format.yml`) |
| `.usse` image check | `python3 drm/tools/mkukfw.py --check FILE.usse` | Python 3, built `.usse` | Yes (`usse-format.yml`, `mesa-debian.yml`) |
| Firmware feature pin | `python3 drm/tools/ukfw_features_pin.py` | Python 3, `SGX_ASM` | Yes (`ukfw-features-pin.yml`) |
| Microkernel golden | `python3 ukernel/golden/check.py` (or `sgx530`) | Python 3, `SGX_ASM` | Yes (`pr-gate.yml`, `ukernel-golden.yml`) |
| Microkernel emulator | `python3 ukernel/test_emu.py` | Python 3, `SGX_ASM` | No |
| SGX530 emulator | `python3 ukernel/test_sgx530.py` | Python 3, `SGX_ASM` | Yes (`ukernel-golden.yml`) |
| uAPI header and command checks | `sh docs/uapi/check.sh` | `zig`, host `cc`, Python 3 | Partly (`check_layout.c` in `powervr-sgx-upstream.yml`) |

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
