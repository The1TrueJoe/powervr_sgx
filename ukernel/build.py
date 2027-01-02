# SPDX-License-Identifier: MIT OR Apache-2.0
# Copyright © 2026 Joseph Telaak
"""Assemble the open microkernel (ukernel.usasm) for a core into its image, a
manifest of its entry offsets, and the .usse file powervr_sgx loads
(docs/USSE-FORMAT.md).

    python3 ukernel/build.py [core] [out.img] [manifest.json]

The defaults are ukernel/<core>.img and <core>.json; the .usse goes beside the
image, its extension replaced (ukernel/<core>.usse).

`core` is an optional leading bare token (e.g. `sgx530`) selecting
cores/<core>/core.usasm; it defaults to sgx545. Output paths carry a `.` or
`/`, so callers that pass only out.img and manifest.json are unchanged.
`SGX_CORE` does the same and, if set, wins.

The usse front end (tools/usse, docs/USSE-ASM.md) reads the sources and the
ISA's generated encoder assembles them: sgx-asm for USSE1, built from
mesa/src/sgx/isa's sgx.xml. Point `SGX_ASM` at it (`ukernel/sgx-asm.sh`
builds one). A USSE2 core (the SGX544) assembles with sgx2-asm, which
`SGX2_ASM` names or which sits beside `SGX_ASM`. The build options come from
the UK_* variables below, as -D symbols (ukernel/options.usasm). The manifest gives srvinit the entry offsets
it must point its PDS programs and host-kick table at (docs/SRVINIT.md).
"""
import json
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(REPO, "tools", "usse"))
sys.path.insert(0, os.path.join(REPO, "drm", "tools"))

from usse import asm, backend  # noqa: E402
from usse.errors import UsseError  # noqa: E402
from usse.expr import Table  # noqa: E402

SOURCE = os.path.join(HERE, "ukernel.usasm")

# UK_* switch -> -D symbol; "1" turns a flag on (ukernel/options.usasm)
FLAGS = {"UK_SENTINEL": "DEBUG_SENTINEL", "UK_XFER_BANK": "XFER_BANK_ALL",
         "UK_RTLOG": "RT_LOG", "UK_CCBTRACE": "CCB_TRACE", "UK_PWRLOG": "CR_PWRLOG",
         "UK_K2LOG": "K2_LOG", "UK_DPMLOG": "DPM_LOG", "UK_TMRLOG": "TMR_LOG",
         "UK_WAITLOG": "WAIT_LOG", "UK_FRAMEPROF": "FRAMEPROF", "UK_OVERLAP": "OVERLAP",
         "UK_HOST_TA_EVENTS": "HOST_TA_EVENTS", "UK_HOST_EVENTS": "HOST_EVENTS",
         "UK_XR_RELEASE_BY_HOST": "XR_RELEASE_BY_HOST"}
NUMBERS = {"UK_TIMERDIV": "TIMER_DIV", "UK_NO_IDLE_AP": "NO_IDLE_AP",
           "UK530_KICKVAL": "UK530_KICKVAL", "UK530_D363C": "UK530_D363C", "UK530_D3FL": "UK530_D3FL",
           "UK530_HDRLAST": "UK530_HDRLAST", "UK530_BLOCKS": "UK530_BLOCKS", "UK530_HDRNUM": "UK530_HDRNUM", "UK530_BLKRST": "UK530_BLKRST", "UK530_BLKWAITFREE": "UK530_BLKWAITFREE",
           "UK530_BLKQUICK": "UK530_BLKQUICK", "UK530_NL63C": "UK530_NL63C", "UK530_W1_REG": "UK530_W1_REG", "UK530_W1_VAL": "UK530_W1_VAL",
           "UK530_W2_REG": "UK530_W2_REG", "UK530_W2_VAL": "UK530_W2_VAL",
           "UK530_W3_REG": "UK530_W3_REG", "UK530_W3_VAL": "UK530_W3_VAL"}
UK530_VARS = ("noreset", "nofl", "nodpmload", "noinv", "otpm1", "kick2", "tabase", "nob24", "sel664", "kicklast")
# the manifest's patch names, as srvinit and the tests know them
PATCH_NAMES = {"ta3dctl": "ctlblk"}
WORKER = asm.PROGRAMS["worker"]   # the program an SGX544 event task's emit starts


def core_file(core):
    return os.path.join(HERE, "cores", core, "core.usasm")


def defines(env=None):
    """The -D symbols the UK_* variables in env (default os.environ) ask for."""
    env = os.environ if env is None else env
    d = {}
    for var, sym in FLAGS.items():
        if var in env:
            d[sym] = int(env[var] == "1")
    for var, sym in NUMBERS.items():
        if var in env:
            d[sym] = int(env[var], 0)
    for v in filter(None, env.get("UK530_VAR", "").split(",")):
        if v not in UK530_VARS:
            raise UsseError(f"UK530_VAR: unknown variant {v!r} (one of {', '.join(UK530_VARS)})")
        d["UK530_" + v.upper()] = 1
    pokes = [tuple(int(x, 0) for x in pk.split(":"))
             for pk in filter(None, env.get("UK530_POKE", "").split(","))]
    if pokes:
        d["UK530_POKE"] = Table(pokes)
    return d


def program(core="sgx545", env=None):
    """The assembled Program (before encoding) for core."""
    if not os.path.isfile(core_file(core)):
        raise UsseError(f"unknown core {core!r} (no cores/{core}/core.usasm)")
    p = asm.assemble(SOURCE, defines=defines(env), prelude=[core_file(core)])
    bank = p.symbols.get("TEMP_BANK", "r")
    if bank != "r":                             # the working registers r<n> in another bank
        for it in p.items:
            if it.text:
                it.text = re.sub(r"\br(\d+)\b", lambda m: bank + m.group(1), it.text)
    return p


def temps(p):
    """the temporaries the image needs: its highest rN, plus 1 (i0-i3 are r124+)"""
    n = [int(m.group(1)) for it in p.items if it.text
         for m in re.finditer(r"\br(\d+)\b", it.text)]
    return max((r for r in n if r < 124), default=-1) + 1


def write_usse(out, data, manifest, p):
    """The image in its .usse file, packed by drm/tools/mkukfw.py as CI packs it."""
    import mkukfw
    blob = mkukfw.build(data, [(n, p.labels[lbl] * 8) for n, lbl in sorted(p.entries.items())],
                        [(i * 8, mkukfw.PACK_VALUES[v]) for i, v, _ in p.patches],
                        manifest["features"], p.interface, p.core_rev,
                        manifest["build_id"], p.isa)
    path = os.path.splitext(out)[0] + ".usse"
    with open(path, "wb") as f:
        f.write(blob)
    return path


def select_core(argv):
    """The core: SGX_CORE, else a leading bare token (no `/` or `.`), else sgx545."""
    if len(argv) > 1 and "/" not in argv[1] and "." not in argv[1]:
        tok = argv.pop(1)
        if os.environ.get("SGX_CORE") is None:
            return tok
    return os.environ.get("SGX_CORE") or "sgx545"


def main():
    argv = list(sys.argv)
    core = select_core(argv)
    try:
        p = program(core)
        words = backend.encode(p)
    except UsseError as e:
        sys.exit(str(e))
    for loc, msg in p.warnings:
        print(f"{loc}: warning: {msg}", file=sys.stderr)
    out = argv[1] if len(argv) > 1 else os.path.join(HERE, f"{p.core}.img")
    man = argv[2] if len(argv) > 2 else out.rsplit(".", 1)[0] + ".json"
    data = backend.image(words)
    with open(out, "wb") as f:
        f.write(data)
    # features: the image's capability bits (PVRSGX_UKFW_*, .feature in the
    # sources); UK_FEATURES overrides them. Bits 16-31 are the microkernel's own
    # build variants, which the driver accepts and ignores.
    features = p.features
    if "UK_FEATURES" in os.environ:
        features = int(os.environ["UK_FEATURES"], 0) | (p.features & 0xFFFF0000)
    build_id = os.environ.get("UK_BUILD_ID", "dev")
    patches = {PATCH_NAMES.get(v, v): i for i, v, _ in p.patches}
    manifest = {
        "core": p.core,                     # the SGX core this image targets
        "version": "%d.%d" % (p.interface >> 16, p.interface & 0xffff),
        "bytes": len(data),
        "instructions": len(words),
        "features": features,
        "usse": p.isa,                      # the instruction set: 1 USSE1, 2 USSE2
        "build_id": build_id,
        "assembler": os.path.basename(backend.find_tool(p.isa, "asm")),
        "entries": {k: v * 8 for k, v in p.labels.items()},    # byte offsets
        "patches": {k: v * 8 for k, v in patches.items()},     # limm sites the loader fills
        "temps": temps(p),                  # what an entry DOUTU's temporary count must cover
    }
    if p.encoding != p.core:                # assembled with another core's encodings
        manifest["isa"] = p.encoding
    if p.waits:                             # a core built with bounded waits: id -> what it polls
        manifest["waits"] = {str(i): {"poll": "0x%x" % pl, "mask": "0x%x" % m, "until": u}
                             for i, pl, m, u in p.waits}
    with open(man, "w") as f:
        json.dump(manifest, f, indent=2)
    # a flat sidecar srvinit -o reads (plain text, fscanf-friendly): the entry
    # the event program starts, and the limm patch sites the loader fills
    with open(out + ".pat", "w") as f:
        f.write(f"entry event {p.labels[p.entries[0]] * 8}\n")
        if WORKER in p.entries:                 # the SGX544: the emitted PDS starts this
            f.write(f"entry worker {p.labels[p.entries[WORKER]] * 8}\n")
        for name, i in patches.items():
            f.write(f"patch {name} {i * 8}\n")
    usse = write_usse(out, data, manifest, p)
    print(f"{out}: {len(data)} bytes, {len(words)} instructions, assembled with "
          f"{manifest['assembler']}")
    print(f"{usse}: the image in a .usse file (format 1)")
    print(f"{man}: entries " + ", ".join(f"{k}=0x{v:x}" for k, v in manifest["entries"].items()))
    print(f"{man}: patches " + ", ".join(f"{k}=0x{v:x}" for k, v in manifest["patches"].items()))


if __name__ == "__main__":
    main()
