# The website

The Astro project behind <https://telaak.dev/powervr_sgx/>. It renders `README.md`,
`docs/` and `docs/releases/` at build time, and every number and status on it comes from a
file in this repository or from a published source. Nothing under `site/` holds a fact:
change the source and the next build picks it up.

## When it rebuilds

`.github/workflows/apt-repo.yml` builds and deploys the site with the apt repository:

- on every push to `main`,
- when a release is published,
- after each nightly build of `dev` (`nightly.yml` starts it),
- once a day on its own, so the lab's newest numbers and frames arrive even when nothing
  merged,
- and by hand (`gh workflow run apt-repo.yml --ref main`).

A pull request that touches `site/`, `docs/` or `README.md` builds the site and runs the
checks below, but deploys nothing.

## Where each piece of data comes from

| On the site | Source | Who updates it |
|---|---|---|
| Core tiers, the per-core diagram, the core ladder, `README.md`'s "What works" table | `docs/data/cores.json` (each core's `readme` rows for that table) | Whoever moves a core, then `python3 tools/cores/gen.py`; the cores-data check fails while a generated table is stale |
| The home page's and `README.md`'s headline ("GMA 3600 netbooks get OpenGL 3.1") | The newest row and `next` in `docs/data/releases.json`, and the Cedarview chip in `docs/data/cores.json` | Nobody: it changes with the release row. `tools/cores/gen.py` writes the README copy; its frame is a Cedarview capture when the gallery has one (a `taken` naming Cedarview, a GMA 3600 or an N2600-style model), else the best frame |
| Release list, API level per release, conformance chart | `docs/data/releases.json` | The release steps in `docs/RELEASING.md` |
| Release dates and downloads | GitHub's releases API | Publishing the release |
| Release notes, draft badges | `docs/releases/v*.md` | The release steps |
| SGX545 features | `docs/data/features.json` | The pull request that lands the feature |
| Emulator section | `docs/data/emulator.json` | The pull request that adds a core to `tools/sgxemu` |
| Speed against Intel's driver, API against Intel's | `README.md`, the "Results" table | Whoever measures again |
| Contributor credits | `README.md`, the "Thanks" section | The pull request being thanked |
| Help-wanted issues per core | `README.md`, the "Get involved" table | Whoever opens a core's tracking issue |
| Speed on `dev`, commit by commit | The lab's `perf-sgx545.json` | The board lab, on its own |
| Gallery | `docs/assets/media/media.json`, then the lab's `media.json` | The board lab, on its own; a capture by hand goes in `docs/assets/media/` |

The lab publishes on two rolling releases of
[sgx-lab](https://github.com/The1TrueJoe/sgx-lab/releases): `perf-sgx545.json` on
`lab-data` (replaced on each benched `dev` commit), and `media.json` with its captures on
`lab-data-media` (nightly on `dev` and on each release tag). `scripts/fetch-lab.mjs` runs
before every build (`prebuild`), downloads them into `public/lab/` (ignored by git), and
leaves out anything over budget, without alt text, or naming a lab board instead of its
chip. When a release is missing or unreachable the site still builds: the trend chart
shows its empty slot and the gallery keeps the repository's frames.
`SGX_LAB_PERF_URL=<url>` and `SGX_LAB_MEDIA_URL=<directory>/` point the fetch somewhere
else; `off` skips either.

### The lab's files

`perf-sgx545.json` (sgx-lab's `docs/history.md` has every field):

```json
{
  "generated": "2026-12-25T07:00:00Z",
  "core": "sgx545",
  "board": "a CE5300 board",
  "metrics": [{ "id": "micro-fill", "label": "Fill", "unit": "FPS", "better": "higher" }],
  "points": [{ "sha": "0123abcd", "date": "2026-12-24T18:02:00Z", "pr": 760, "branch": "dev",
               "values": { "micro-fill": 812 }, "spread": { "micro-fill": 4 }, "n": { "micro-fill": 5 } }]
}
```

The trend chart draws the first three metrics with at least two points; `values` holds
each metric's median.

`media.json`, with each file beside it in the release:

```json
{
  "generated": "2026-12-25T07:00:00Z",
  "frames": [
    { "file": "glmark2.webp", "slot": "glmark2", "title": "glmark2", "alt": "…",
      "caption": "…", "taken": "dev 0123abcd, a CE5300 board, 60 FPS" }
  ]
}
```

A lab frame replaces the repository's frame with the same `slot`; a new slot is added at
the end. Slots in use: `openarena`, `webgl2`, `jellyfish`, `supertuxkart`, `desktop`,
`glmark2`. A row in `docs/assets/media/media.json` with no `file` is drawn as a marked,
empty slot until a capture fills it.

## Checks

The site job runs these after `npm run build`; any failure fails the pull request.

- `npm run check-links`: every link to a page, file or anchor of the site resolves.
- `npm run check-data` (`scripts/check-data.mjs`):
  - `README.md`'s "Get involved" tiers agree with `docs/data/cores.json`, and so do the
    "What works" rows, which `tools/cores/gen.py` writes;
  - every published release note has a row in `docs/data/releases.json`, every row has a
    published note, and `next` is not published yet;
  - `README.md`'s "Conformance" table matches the row for the release its paragraph names;
  - `features.json` states are ones the site knows (`supported`, `works`, `in progress`,
    `wanted`), and every gallery file exists, has alt text, and has its own slot;
  - nothing in the build is over its size budget: 3 MB for a still, 4 MB for a clip or
    an animated image, 1 MB for the social preview;
  - the chart colors in `src/styles/global.css` keep their contrast against the plate, in
    light and in dark: series at least 2:1 in light (the legend, labels and table views
    carry the rest) and 3:1 in dark, text 4.5:1, labels on our bars 3:1, and both dark
    blocks define the same values.

## Adding a chart

1. Put the numbers in a source above, or a new JSON file in `docs/data/` with an `about`
   field saying what it holds and who updates it. Never put numbers in a component.
2. Read them in `src/lib/data.ts`, one function per source.
3. Draw the chart as a component in `src/components/charts/`: SVG built at build time,
   inside a `Plate` (`n` is the figure number, `title` and `meta` the title bar). Give
   every mark a `<title>` for its tooltip and pass the same numbers to the plate's `table`
   slot, so each chart has its table view.
4. Color series in order with `var(--c1)` to `var(--c6)`, ours against theirs with
   `var(--c-ours)` and `var(--c-them)`, tiers with `var(--tier1)` to `var(--tier4)`. Text
   uses the inks, never a series color. A new color goes in `global.css` for light and both
   dark blocks, and must pass the dataviz palette validator and `check-data`.
5. Add a check to `scripts/check-data.mjs` for any rule the new data must keep.

## Gotchas

- Astro drops the line break between text and an inline element that starts the next
  line: `an` then `<strong>open</strong>` on the next line renders as "an<strong>open".
  Keep the text and the element on one line.
- Don't build on a small machine: CI builds the site on every pull request.
- The site names boards by chip ("a CE5300 board", "an OMAP3630 board"); tested consumer
  devices are fine by name.
