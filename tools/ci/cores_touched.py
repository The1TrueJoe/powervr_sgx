#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""Which cores a change touches, for CI path filters (.github/workflows/cores-touched.yml).

    cores_touched.py [--labeler FILE] < changed-paths

A path matching a "core: <core>" glob in .github/labeler.yml (the per-core list
docs/CORES.md names) touches that core. Any other path that isn't only docs is
shared: every core runs it. Prints key=value lines for $GITHUB_OUTPUT: one per
core, shared, and the two platform groups the build jobs follow:

    x86   sgx545, sgx535 or shared (the x86 kernel and Mesa builds)
    arm   sgx530, sgx531, sgx544 or shared (the ARM kernel and Mesa builds)
"""

import argparse
import os
import re
import sys

REPO = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
CORES = ["sgx530", "sgx531", "sgx535", "sgx544", "sgx545"]
X86 = ["sgx545", "sgx535"]
ARM = ["sgx530", "sgx531", "sgx544"]
# Paths that build nothing: neither a core's nor shared.
DOCS = ["docs/**", "site/**", "**/*.md", ".github/labeler.yml", ".github/CODEOWNERS"]
NOT_DOCS = ["docs/uapi/**", "docs/data/**"]


def glob_fragment(g):
    """A labeler (minimatch) glob as a regular expression fragment."""
    out, i = "", 0
    while i < len(g):
        if g.startswith("**/", i):
            out += "(?:.*/)?"
            i += 3
        elif g.startswith("**", i):
            out += ".*"
            i += 2
        elif g[i] == "*":
            out += "[^/]*"
            i += 1
        elif g[i] == "?":
            out += "[^/]"
            i += 1
        elif g[i] == "[":
            j = g.index("]", i)
            out += "[" + g[i + 1:j] + "]"
            i = j + 1
        elif g[i] == "{":
            j = g.index("}", i)
            out += "(?:" + "|".join(glob_fragment(p) for p in g[i + 1:j].split(",")) + ")"
            i = j + 1
        else:
            out += re.escape(g[i])
            i += 1
    return out


def compile_globs(globs):
    return [re.compile("^" + glob_fragment(g) + "$") for g in globs]


def matches(path, regs):
    return any(r.match(path) for r in regs)


def labeler_globs(path):
    """'core: <core>' -> its any-glob-to-any-file globs, from the labeler file."""
    globs, label = {}, None
    with open(path) as f:
        for line in f:
            m = re.match(r"^'core: (sgx\d+)':\s*$", line)
            if m:
                label = m.group(1)
                globs[label] = []
                continue
            if re.match(r"^\S", line):
                label = None
                continue
            m = re.match(r"^\s+- '([^']+)'\s*$", line)
            if label and m:
                globs[label].append(m.group(1))
    return globs


def classify(paths, globs):
    regs = {c: compile_globs(globs.get(c, [])) for c in CORES}
    docs, not_docs = compile_globs(DOCS), compile_globs(NOT_DOCS)
    out = {c: False for c in CORES}
    out["shared"] = False
    for p in paths:
        hit = [c for c in CORES if matches(p, regs[c])]
        for c in hit:
            out[c] = True
        if not hit and not (matches(p, docs) and not matches(p, not_docs)):
            out["shared"] = True
    out["x86"] = out["shared"] or any(out[c] for c in X86)
    out["arm"] = out["shared"] or any(out[c] for c in ARM)
    return out


SELFTEST = [
    (["drm/ci/omap3630.fragment"], {"sgx530", "arm"}),
    (["mesa/src/gallium/drivers/sgx/sgx_draw530.c", "docs/porting/cores/sgx530.md"], {"sgx530", "arm"}),
    (["drm/gma500/0001-x.patch"], {"sgx545", "x86"}),
    (["mesa/src/gallium/drivers/sgx/ci/sgx-fails.txt"], {"sgx545", "x86"}),
    (["mesa/src/sgx/isa/sgx2.xml"], {"sgx544", "arm"}),
    (["drm/powervr_sgx/pvrsgx_core.c"], {"shared", "x86", "arm"}),
    (["drm/ci/omap3630.fragment", "drm/powervr_sgx/pvrsgx_job.c"], {"sgx530", "shared", "x86", "arm"}),
    (["docs/CORES.md", "site/src/pages/index.astro", "README.md"], set()),
    (["docs/uapi/powervr_sgx_drm.h"], {"shared", "x86", "arm"}),
    ([".github/workflows/powervr-sgx-omap3630.yml"], {"sgx530", "arm"}),
    (["mesa/debian/package.sh"], {"shared", "x86", "arm"}),
]


def selftest(globs):
    bad = 0
    for paths, want in SELFTEST:
        got = {k for k, v in classify(paths, globs).items() if v}
        if got != want:
            print("cores_touched: %s gave %s, want %s" % (paths, sorted(got), sorted(want)))
            bad += 1
    print("cores_touched: selftest %d/%d" % (len(SELFTEST) - bad, len(SELFTEST)))
    return 1 if bad else 0


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--labeler", default=os.path.join(REPO, ".github", "labeler.yml"))
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args(argv)
    if a.selftest:
        return selftest(labeler_globs(a.labeler))
    paths = [line.strip() for line in sys.stdin if line.strip()]
    out = classify(paths, labeler_globs(a.labeler))
    for k in CORES + ["shared", "x86", "arm"]:
        print("%s=%s" % (k, "true" if out[k] else "false"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
