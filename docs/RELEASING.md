# Making a release

A release is a tag. Pushing a tag `v<version>` (for example `v0.1.0`) runs
`.github/workflows/release.yml`. It builds, from that tag:
- the Cedarview kernel package in its release flavor, which has no test-kit patches,
  for amd64 and i386 (`powervr-sgx-deb.yml`);
- `mesa-sgx` for amd64 and i386, `powervr-sgx-firmware` with every core's firmware and
  `powervr-sgx-detect`, the empty transitional `sgx545-firmware` that moves 0.3.x to it,
  and the `powervr-sgx` metapackage for amd64 and i386 (`mesa-debian.yml`);
- `powervr-sgx-dkms`, the driver's source for DKMS on other kernels (`powervr-sgx-dkms.yml`);
- `powervr-sgx-video` for amd64 and i386, Cedarview's optional VA-API H.264 decoding, which
  the metapackage only suggests (`powervr-sgx-video-deb.yml`);
- `SHA256SUMS` over all of them.

It then attaches them to a **draft pre-release**, with `docs/releases/<tag>.md` as its notes
when that file exists (generic notes otherwise). Nothing is public until a person
publishes the draft on GitHub. Publishing runs `.github/workflows/apt-repo.yml`, which
rebuilds the signed apt repository on GitHub Pages from every published release.

Between releases, `.github/workflows/nightly.yml` builds the same thirteen packages from
`dev` once a day when `dev` has moved, as `<release>+git<date>.<time>.<commit>`, and runs
`apt-repo` again, which serves the newest of them as the `trixie-nightly` suite. Its
schedule runs on `main` and only dispatches the build on `dev`, so the workflow file has
to be on both branches.

The packages take their versions from the tag:

| package | version for `v0.1.0` |
|---|---|
| `linux-image-7.3.3-sgx`, `linux-headers-7.3.3-sgx` (amd64, i386) | `7.3.3-sgx0.1.0` |
| `mesa-sgx` | `<Mesa version>+sgx0.1.0` |
| `powervr-sgx-firmware`, `sgx545-firmware`, `powervr-sgx` (amd64, i386) | `0.1.0` |
| `powervr-sgx-video` (amd64, i386) | `0.1.0` |
| `powervr-sgx-dkms` | `0.1.0` (its DKMS module version has `.` for `~`: `powervr_sgx/0.2.0.rc1`) |

A CI build that isn't a release numbers its packages `0~git<date>.<commit>` (the
kernel `7.3.3-sgx0~git…`, Mesa `<Mesa version>+sgx0~git…`), which sorts below every
release, so apt moves from a test build to the next release by itself.

The kernel and Mesa must come from the same release once the uAPI changes. A release's
`mesa-sgx` and `powervr-sgx-firmware` carry `Breaks:` on the kernels before their uAPI
(`mesa/debian/BREAKS`), so apt upgrades the kernel with them. Raise it when the uAPI's
major version changes.

`powervr-sgx` depends on `mesa-sgx`, `powervr-sgx-firmware`, and
`linux-image-7.3.3-sgx | powervr-sgx-dkms`. apt takes the first alternative, our kernel,
unless the second is already installed or named on the same command line, so
`apt install powervr-sgx` is the Cedarview install and
`apt install powervr-sgx-dkms powervr-sgx` the DKMS one. `sgx545-firmware` is an empty
package that depends on `powervr-sgx-firmware`, which `Breaks` and `Replaces` the older
`sgx545-firmware`, so `apt upgrade` (which installs new dependencies) moves a 0.3.x
system across. `tools/release/repo-test.sh` checks all three.

A tag is `v` and a version that starts with a digit: digits, letters, dots, `+` and
`-`. A `-` becomes `~` in the package versions, so a pre-release sorts before its release
(`v0.2.0-rc1` gives `0.2.0~rc1`, which apt treats as older than `0.2.0`).
GitHub doesn't keep a `~` in a file name, so the release files carry a `.`
there (`powervr-sgx-firmware_0.2.0.rc1_all.deb`). `SHA256SUMS` lists those names,
and the package inside still says `0.2.0~rc1`.

## What each version means

- **Minor versions (0.4.0, 0.5.0)** mark big milestones or architectural changes.
  0.4.0 is OpenGL 3.2 on the SGX545 and the `.usse` toolchain. A new minor version
  needs a change of that size: a new firmware or uAPI architecture, or a milestone such
  as a new GL version on a supported core.
- **Patch versions (0.4.1, 0.4.2)** carry fixes, speedups, and cores that reach
  supported ([CORES.md](CORES.md#experimental-to-supported)): such a core is the
  headline of the next patch release. Experimental and bring-up work ships in every
  release, off by default, and the notes list how far each core has come.
- **1.0.0** comes once the `.usse` format and the uAPI are settled.

## One command

Once the notes are on the branch (step 0 below), `cut-release` does steps 1 and 2 and, for a patch
release, publishes:

```bash
gh workflow run cut-release.yml -f version=0.3.2 -f branch=release/v0.3
```

It checks `docs/releases/v<version>.md` (no TODO) and the `docs/data/releases.json` row, rehearses
with `release.yml` as `<version>~rc0`, tags the rehearsed commit, waits for the `release` run and for
`release-status` to confirm the draft against `SHA256SUMS`, then publishes a patch release (x.y.Z),
which starts `apt-repo`. A minor or major release (x.y.0) stays a draft: step 3 is a person's. The tag
and the publish use the `AUTOMERGE_TOKEN` secret, because a tag or release made with Actions' own token
starts no workflows. If it stops, the run's summary says where; a rehearsal that fails tags nothing.

## Steps

0. Put the notes in `docs/releases/v<version>.md` on `dev`; the tag's draft takes them.
   A draft of the notes carries a "Draft" note and **TODO** lines while work is still
   landing: none may be left when you tag.
   Add the release's row to `docs/data/releases.json` (its API level and, after a whole
   sweep, the tests each suite passed), and move `next` on; the site's checks fail while a
   published note has no row. The website's charts read it; a feature that lands changes
   its row in `docs/data/features.json`, the board lab's captures fill the gallery on their
   own, and nothing under `site/` needs editing ([site/README.md](../site/README.md)).
   Then merge `dev` into `main` with a merge commit, so `main`'s tree is `dev`'s. Releases
   are cut on `main`. Open the pull request from a branch cut from `dev`, such as
   `release-merge/v<version>`, never from `dev` itself: the repository deletes a pull
   request's head branch when it merges, and an admin's merge gets past the rule that keeps
   `dev`. Deleting `dev` moves every open pull request on it to `main`. Merge it with
   "Create a merge commit".

   Rehearse the release on `main`: run `release` by hand with a version such as
   `0.2.4~rc0`:

   ```bash
   gh workflow run release.yml --ref main -f version=0.2.4~rc0
   ```

   It builds the packages under that version, signs a throwaway apt repository and runs
   `tools/release/repo-test.sh` in Debian 13: the upgrade from the last published release,
   `mesa-sgx:i386` alone, a fresh install, and the way off CI-built packages; then, in an
   i386 Debian 13 with no amd64, a fresh install of the i386 kernel, the firmware and
   `mesa-sgx`. It also builds the driver with DKMS against the release kernel's headers.
   Nothing is tagged or published. `kernel_run` reuses a finished release-flavor
   `powervr-sgx-deb` run (both architectures) with the same version instead of building
   the kernels again.

1. Once the rehearsal passes, tag the commit it ran on and push the tag:

   ```bash
   git fetch origin && git tag -a v0.2.4 -m "powervr_sgx 0.2.4" origin/main && git push origin v0.2.4
   ```

   0.2.1 to 0.2.3 were cut on a `release/v0.2` branch, before `main` took `dev`'s tree. A
   fix for an older series can still go that way: start `release/vX.Y` from the series'
   last tag, merge or cherry-pick the fix, rehearse and tag there.

2. The `release` run takes several hours (the kernel build). Don't watch it: when it
   finishes, `release-status` downloads the draft as a user would, checks every file against
   `SHA256SUMS`, and posts the result as the `release/draft` status on the tag's commit.
   Read the statuses once:

   ```bash
   gh api repos/The1TrueJoe/powervr_sgx/commits/v0.1.0/status --jq '.statuses[] | select(.context | startswith("release/")) | "\(.context) \(.state): \(.description)"'
   ```

3. With `release/draft` green, check on the Releases page that the draft has its fourteen
   files (the kernel image and headers for amd64 and i386, `powervr-sgx-firmware` and the
   transitional `sgx545-firmware`, Mesa and the `powervr-sgx` metapackage for amd64 and i386,
   `powervr-sgx-dkms`, `powervr-sgx-video` for amd64 and i386, and `SHA256SUMS`).

   The workflow writes short generic notes. Replace them with the release's own notes
   (what changed, what was tested, the known issues), then publish it. Name contributors by
   their GitHub login with an `@` (`@andrewd207`), so the release links and credits them.
4. Publishing starts `apt-repo`. When it finishes, the repository is live, and
   `sudo apt update` on a machine set up as in `docs/INSTALL.md` sees the new versions.
   `apt-smoke` then runs on its own: it installs the release from the live repository on
   amd64 and i386, checks every `SHA256SUMS` entry against the served files, and posts
   `release/apt-smoke` on the tag's commit (the same command as above reads it). To check
   the served index by hand:

   ```bash
   curl -fsS https://telaak.dev/powervr_sgx/dists/trixie/main/binary-amd64/Packages | grep ^Version:
   ```

   For v0.3.0 the run the release started deployed, but Pages kept serving the deploy from
   the push to `main`. If the new versions are missing, run `apt-repo` by hand on `main`
   (`gh workflow run apt-repo.yml --ref main`) and check again.
   Check the published key once:

   ```bash
   curl -fsSL https://telaak.dev/powervr_sgx/powervr-sgx.gpg | gpg --show-keys
   ```

   Its fingerprint must be the one `docs/INSTALL.md` gives,
   `5C26DC64CAEC63910424E220E0DD2B7AD794C167`.

To throw a test tag away, delete its draft release and the tag on GitHub, then the
local tag:

```bash
gh release delete v0.0.0-test --yes --cleanup-tag --repo The1TrueJoe/powervr_sgx
```

```bash
git tag -d v0.0.0-test
```

## Fixes for 0.3.x

`release/v0.3` starts at the `v0.3.0` tag, and 0.3.x releases are tagged there. Every fix
lands on `dev` first, so the next minor release has it. A fix that also belongs in 0.3.x gets
the `backport v0.3` label, before or after it merges. Features and 0.4.0 work stay on `dev`.

When a labeled pull request merges, a maintainer cherry-picks its merge commit
(`git cherry-pick -x -m 1`) onto a `backport/v0.3/<number>` branch cut from `release/v0.3`,
drops anything that only exists on `dev` (such as `driver-diff` lists), and opens a pull
request titled `[v0.3] …` that merges once its checks pass.

To release 0.3.x, rehearse and tag on `release/v0.3` as in the steps above, with
`--ref release/v0.3`.

**Backports end when 0.4.0 ships.** Once v0.4.0 is published:

1. Merge or close the open `[v0.3]` pull requests. If one of them should still reach 0.3.x
   users, tag that last 0.3.x release first.
2. Delete the `backport v0.3` label, so nothing new is marked for it.
3. Leave `release/v0.3` and its tags where they are, for reference. Nothing more is
   cherry-picked onto it.

From then on, fixes reach users in the releases after 0.4.0.

## One-time setup for the apt repository

The repository is signed with a key that exists only for it. The workflow reads the
key from the repository secret **`APT_SIGNING_KEY`**: an ASCII-armored private key,
with no passphrase. Create it once, on your own machine, with these commands. The key
never appears in the repository or in CI output.

1. Make the key. It signs only and expires in three years.

   ```bash
   gpg --batch --passphrase '' --quick-gen-key "powervr_sgx apt repository <joseph@telaak.dev>" ed25519 sign 3y
   ```

2. Find its fingerprint (the long hex line under `sec`):

   ```bash
   gpg --list-secret-keys --keyid-format long "powervr_sgx apt repository"
   ```

3. Store the private key as the secret. Replace `FPR` with the fingerprint:

   ```bash
   gpg --armor --export-secret-keys FPR | gh secret set APT_SIGNING_KEY --repo The1TrueJoe/powervr_sgx
   ```

4. Keep an offline backup of the key, and a revocation certificate, then remove the
   key from this machine's keyring if you like:

   ```bash
   gpg --armor --export-secret-keys FPR > powervr-sgx-apt-key.asc
   ```

   ```bash
   gpg --output powervr-sgx-apt-revoke.asc --gen-revoke FPR
   ```

5. Set GitHub Pages to deploy from Actions:

   ```bash
   gh api -X POST repos/The1TrueJoe/powervr_sgx/pages -f build_type=workflow
   ```

   If Pages is already on, switch its source to "GitHub Actions" under Settings → Pages.

6. Let tags deploy to Pages. A published release runs `apt-repo` on its tag, and the
   `github-pages` environment allows only `main` by default, so the deploy job would be
   refused:

   ```bash
   gh api -X POST repos/The1TrueJoe/powervr_sgx/environments/github-pages/deployment-branch-policies -f name='v*' -f type=tag
   ```

The same workflow builds the website from `site/` and publishes it in the same Pages
artifact, so a deploy never drops the apt repository or the site. It also runs on pushes
to `main` that touch `site/`, `docs/` or the README; those rebuild the repository from the
releases as a release does. It checks that every apt file reaches Pages unchanged.

The workflow publishes the public key itself, at
`https://telaak.dev/powervr_sgx/powervr-sgx.gpg` (binary, for
`/usr/share/keyrings`) and `powervr-sgx.asc` (armored). It checks the repository's
signatures against that file before it deploys.

To rotate the key, make a new one, replace the secret, change the fingerprint in
`docs/INSTALL.md`, and run `apt-repo` again from the Actions tab. Users then fetch the
new `powervr-sgx.gpg` once.
