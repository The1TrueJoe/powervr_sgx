#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""Print and check a .usse file: the open microkernel powervr_sgx loads
(format 1, docs/USSE-FORMAT.md).

    usse-info.py FILE...                print the header and tables, check them
    usse-info.py --core sgx530 FILE     also the rules that depend on the core:
                                        its instruction set and context mode
    usse-info.py --hexdump FILE         the header area in hex, as the spec shows it
    usse-info.py --json FILE            the fields and findings as JSON
    usse-info.py --strict FILE          warnings fail too

Errors are what the driver refuses. Warnings are what a format 1 writer must
not do but the driver accepts. Notes are information. Exit status 0 when every
file has no errors (and, with --strict, no warnings), else 1.
"""
import argparse
import json
import struct
import sys
import zlib

MAGIC = b"SGX5UKRN"
HEADER = struct.Struct("<8s14I32s")
HEADER_MIN = 0x60
FORMAT = (1, 0)
INTERFACE_MAJOR = 1
MAX_IMAGE = 0xE000 - 0x200 - 0x10   # the code arena less the PDS programs
MAX_TABLE = 64

FIELDS = ("header_size", "interface", "features", "image_size", "image_crc32",
          "n_entries", "entries_off", "n_patches", "patches_off", "core_rev",
          "format", "isa", "reserved0", "reserved1")

# Bits 0-15: the host must know them. Bits 16-31: the microkernel's own.
FEATURES = {0: "CLEANUP_V2", 1: "SECURE", 2: "DONE_SEQ", 3: "SINGLE_CONTEXT",
            4: "VIS_RESULTS", 5: "SGX530_ZLS"}
PRIVATE = {16: "XFER_BANK_ALL"}
HOST_MASK = 0x0000FFFF
SECURE, SINGLE_CONTEXT = 1 << 1, 1 << 3

PROGRAMS = {0: "event", 1: "pds1", 2: "pds2", 3: "pds3", 4: "pds4"}
VALUES = {1: ("ta3dctl", "TA3D control block"),
          2: ("hostctl", "host control block"),
          3: ("ccbctl", "kernel CCB control"),
          4: ("ccb", "kernel CCB"),
          5: ("misc", "misc-info buffer"),
          6: ("pdtable", "page-directory table, single-context cores")}
PDTABLE = 6

# The isa word: 0 in files older than the field, read as USSE1.
ISAS = {1: "USSE1", 2: "USSE2"}

# The placeholder (docs/USSE-FORMAT.md, "The placeholder"): the immediate bits
# the driver checks, then the rest of the two-word limm, the same in both ISAs.
IMM_MASK = (0x001FFFFF, 0x0003F1F0)
PLACEHOLDER_IMM = 0xDBEEF
LIMM_MASK = {1: (0xF0000000, 0xFF30000C), 2: (0xF0000000, 0xFF30000C)}
LIMM_BITS = {1: (0x00000000, 0xFC200000), 2: (0x00000000, 0xFC200000)}

# Each core's instruction set and whether it runs single-context (None: not
# settled yet, the context rules are skipped). docs/USSE-FORMAT.md, "Core rules".
CORES = {"sgx545": (1, False), "sgx530": (1, True), "sgx544": (2, None)}


def bits(word, names):
    return [names.get(b, f"bit{b}") for b in range(32) if word >> b & 1]


def ver(word):
    return f"{word >> 16}.{word & 0xffff}"


def parse(data, core=None, image=True):
    """Check data as the driver does. Returns a dict: header, entries, patches,
    errors, warnings, notes. With image=False only the header area is checked
    (for a header without its image, as in the spec's example)."""
    r = {"header": None, "entries": [], "patches": [],
         "errors": [], "warnings": [], "notes": []}
    err, warn, note = r["errors"].append, r["warnings"].append, r["notes"].append

    if len(data) < HEADER_MIN:
        err(f"{len(data)} bytes: shorter than the {HEADER_MIN}-byte header")
        return r
    f = HEADER.unpack_from(data)
    if f[0] != MAGIC:
        err("no SGX5UKRN magic: not a .usse file")
        return r
    h = dict(zip(FIELDS, f[1:15]))
    raw_id = f[15]
    h["build_id"] = raw_id.split(b"\0", 1)[0].decode("ascii", "replace")
    r["header"] = h

    fmt = h["format"]
    if fmt == 0:
        note("format word 0: written before format 1 named it, read as 1.0")
    elif fmt >> 16 != FORMAT[0]:
        err(f"format {ver(fmt)}: this reader knows format {FORMAT[0]} only")
        return r
    elif fmt & 0xffff > FORMAT[1]:
        warn(f"format {ver(fmt)} is newer than this reader ({FORMAT[0]}.{FORMAT[1]}); "
             "what it adds is not checked")
    newer = fmt & 0xffff > FORMAT[1]
    isa = h["isa"] or 1
    if h["isa"] not in (0, *ISAS):
        err(f"isa {h['isa']}: this reader knows 1 (USSE1) and 2 (USSE2)")
        return r
    if not h["isa"] and fmt:
        warn("isa word 0: a format 1 writer sets it; read as USSE1")

    hsize, isize = h["header_size"], h["image_size"]
    size = len(data) if image else hsize
    if hsize < HEADER_MIN or hsize % 8 or hsize > len(data):
        err(f"header_size {hsize:#x}: must be at least {HEADER_MIN:#x}, a multiple of 8, "
            "inside the file")
        return r
    if not isize or isize % 8 or isize > MAX_IMAGE or (image and isize > len(data) - hsize):
        err(f"image_size {isize:#x}: must be nonzero, a multiple of 8, at most "
            f"{MAX_IMAGE:#x}, inside the file")
        return r

    if h["interface"] >> 16 != INTERFACE_MAJOR:
        err(f"interface {ver(h['interface'])}: the driver speaks {INTERFACE_MAJOR}.x")
    elif h["interface"] & 0xffff:
        note(f"interface {ver(h['interface'])}: a host that knows "
             f"{INTERFACE_MAJOR}.0 ignores the minor")
    unknown = h["features"] & HOST_MASK & ~sum(1 << b for b in FEATURES)
    if unknown:
        err(f"features {unknown:#x}: host-visible bits the driver doesn't know")
    if h["features"] & ~HOST_MASK:
        note("private feature bits (the driver ignores them): " +
             ", ".join(bits(h["features"] & ~HOST_MASK, PRIVATE)))
    if image:
        got = zlib.crc32(data[hsize:hsize + isize])
        if got != h["image_crc32"]:
            err(f"image CRC-32 {got:#010x}, the header says {h['image_crc32']:#010x}")
        if len(data) > hsize + isize:
            warn(f"{len(data) - hsize - isize} bytes after the image")

    def table(name, off, n, need):
        if not n:
            if need:
                err(f"no {name} table: n_{name} is 0")
            elif off:
                warn(f"{name}_off {off:#x} with no {name}: a writer sets 0")
            return []
        if n > MAX_TABLE or off % 4 or off > size or 8 * n > size - off:
            err(f"{name} table: {n} at {off:#x} runs past the "
                f"{'file' if image else 'header'}, is not 4-aligned or has more than "
                f"{MAX_TABLE}")
            return None
        if off % 8:
            warn(f"{name} table at {off:#x}: a writer 8-aligns it")
        if off < HEADER_MIN or off + 8 * n > hsize:
            warn(f"{name} table at {off:#x}: a writer puts it between "
                 f"{HEADER_MIN:#x} and header_size")
        return [struct.unpack_from("<2I", data, off + 8 * i) for i in range(n)]

    ents = table("entries", h["entries_off"], h["n_entries"], True)
    pats = table("patches", h["patches_off"], h["n_patches"], False)
    if ents is None or pats is None:
        return r
    if ents and pats and h["entries_off"] < h["patches_off"] + 8 * len(pats) and \
            h["patches_off"] < h["entries_off"] + 8 * len(ents):
        warn("the entry and patch tables overlap")

    seen = set()
    for prog, off in ents:
        r["entries"].append({"program": prog, "offset": off})
        if prog > 4 or off >= isize or off % 8:
            err(f"entry program {prog} at +{off:#x}: program must be 0-4, the offset "
                "8-aligned inside the image")
        elif prog in seen:
            warn(f"program {prog} listed twice: the driver takes the last")
        elif prog:
            note(f"program {prog} listed: the open microkernel enters through 0 only")
        seen.add(prog)
    if ents and 0 not in seen:
        err("no program 0 (event) entry")

    core_isa, single = CORES.get(core, (None, None))
    if core_isa and isa != core_isa:
        err(f"an image for {ISAS[isa]}; {core} runs {ISAS[core_isa]}")
    seen = set()
    for off, val in pats:
        r["patches"].append({"offset": off, "value": val})
        if off > isize - 8 or off % 8 or val not in VALUES:
            err(f"patch +{off:#x} <- {val}: the offset must be 8-aligned inside the "
                "image, the value 1-6")
            continue
        if off in seen:
            warn(f"patch site +{off:#x} listed twice")
        seen.add(off)
        if val == PDTABLE and single is False:
            err(f"patch +{off:#x} <- pdtable on a multi-context core")
        if image:
            w0, w1 = struct.unpack_from("<2I", data, hsize + off)
            if w0 & IMM_MASK[0] != PLACEHOLDER_IMM or w1 & IMM_MASK[1]:
                err(f"patch +{off:#x}: no limm placeholder there")
            elif (w0 & LIMM_MASK[isa][0], w1 & LIMM_MASK[isa][1]) != LIMM_BITS[isa]:
                warn(f"patch +{off:#x}: the placeholder is not a {ISAS[isa]} limm")

    if single is True and h["features"] & (SECURE | SINGLE_CONTEXT) != SINGLE_CONTEXT:
        err(f"{core} is single-context: the image must set SINGLE_CONTEXT, not SECURE")
    elif single is False and h["features"] & SINGLE_CONTEXT:
        err(f"{core} is multi-context: the image must not set SINGLE_CONTEXT")
    elif single is False and not h["features"] & SECURE:
        err(f"{core} is multi-context: the image must set SECURE")

    if not newer and any(h[k] for k in ("reserved0", "reserved1", "reserved2")):
        warn("reserved words at 0x38-0x3f are not 0")
    tail = raw_id.split(b"\0", 1)[1] if b"\0" in raw_id else b""
    if tail.strip(b"\0") or any(c < 0x20 or c > 0x7e for c in raw_id.split(b"\0", 1)[0]):
        warn("build_id is not printable ASCII padded with NULs")
    if h["core_rev"]:
        note(f"validated on core revision {h['core_rev']:#010x}; the driver warns on another")
    return r


def hexdump(data, length):
    """The first length bytes, 16 to a line, as hexdump -C prints them."""
    out = []
    for o in range(0, min(length, len(data)), 16):
        row = data[o:min(o + 16, length)]
        hx = " ".join(f"{b:02x}" for b in row[:8])
        if len(row) > 8:
            hx += "  " + " ".join(f"{b:02x}" for b in row[8:])
        txt = "".join(chr(b) if 0x20 <= b < 0x7f else "." for b in row)
        out.append(f"{o:08x}  {hx:<48}  |{txt}|")
    return "\n".join(out)


def show(name, r):
    h = r["header"]
    bad = len(r["errors"])
    print(f"{name}: " + ("OK" if not bad else "FAILED (%d error%s)" % (bad, "s" * (bad > 1))))
    if h:
        feats = bits(h["features"], {**FEATURES, **PRIVATE})
        print(f"  format       {ver(h['format'] or 1 << 16)}" +
              (" (word 0)" if not h["format"] else ""))
        print(f"  isa          {ISAS.get(h['isa'] or 1, h['isa'])}" +
              (" (word 0)" if not h["isa"] else ""))
        print(f"  header_size  {h['header_size']:#x}")
        print(f"  interface    {ver(h['interface'])}")
        print(f"  features     {h['features']:#010x}  {' | '.join(feats) or '-'}")
        print(f"  image        {h['image_size']:#x} bytes at {h['header_size']:#x}, "
              f"crc32 {h['image_crc32']:#010x}")
        print(f"  core_rev     {h['core_rev']:#010x}" + ("  (any)" if not h["core_rev"] else ""))
        print(f"  build_id     {h['build_id']!r}")
        print(f"  entries      {h['n_entries']} at {h['entries_off']:#x}")
        for e in r["entries"]:
            print(f"    program {e['program']} ({PROGRAMS.get(e['program'], '?')})"
                  f"  +{e['offset']:#06x}")
        print(f"  patches      {h['n_patches']} at {h['patches_off']:#x}")
        for p in r["patches"]:
            n, what = VALUES.get(p["value"], (str(p["value"]), "unknown"))
            print(f"    +{p['offset']:#06x} <- {n} ({what})")
    for k in ("errors", "warnings", "notes"):
        for m in r[k]:
            print(f"  {k[:-1]}: {m}")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="+")
    ap.add_argument("--core", choices=sorted(CORES))
    ap.add_argument("--strict", action="store_true")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--hexdump", action="store_true")
    a = ap.parse_args(argv)
    rc, out = 0, {}
    for path in a.files:
        with open(path, "rb") as fp:
            data = fp.read()
        r = parse(data, a.core)
        if r["errors"] or (a.strict and r["warnings"]):
            rc = 1
        if a.json:
            out[path] = dict(r, ok=not r["errors"])
        elif a.hexdump:
            h = r["header"]
            print(hexdump(data, h["header_size"] if h and h["header_size"] <= len(data)
                          else HEADER_MIN))
        else:
            show(path, r)
    if a.json:
        json.dump(out, sys.stdout, indent=2)
        print()
    return rc


if __name__ == "__main__":
    sys.exit(main())
