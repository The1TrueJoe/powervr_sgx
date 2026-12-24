# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""usse-info.py against docs/USSE-FORMAT.md: it accepts a good file that
drm/tools/mkukfw.py packs, refuses each thing the driver refuses, only warns
on what the driver accepts, and the spec's worked example is exactly what
`usse-info.py --hexdump` prints.

    python3 tools/ukernel/test_usse_info.py
"""
import importlib.util
import os
import re
import struct
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "drm", "tools"))
import mkukfw  # noqa: E402

spec = importlib.util.spec_from_file_location("usse_info", os.path.join(HERE, "usse-info.py"))
ui = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ui)

SECURE, SINGLE = 0x2, 0x8
LIMM_HI = 0xFC200000    # the high word of limm r0, #imm with the immediate's high bits clear
TA3DCTL, HOSTCTL, PDTABLE = 1, 2, 6


def image():
    img = bytearray(0x40)
    for off in (8, 16):
        struct.pack_into("<2I", img, off, 0xDBEEF, LIMM_HI)    # limm r0, #0xdbeef
    return bytes(img)


def good(features=SECURE, patches=((8, TA3DCTL), (16, HOSTCTL)), entries=((0, 0),), isa=1):
    return bytearray(mkukfw.build(image(), list(entries), list(patches), features,
                                  1 << 16, 0, "test", isa))


def not_limm(data):
    """Turn the placeholder at image offset 8 into a word that isn't limm, the
    immediate bits the driver checks left as they are."""
    hs = struct.unpack_from("<I", data, 8)[0]
    struct.pack_into("<I", data, hs + 12, 0)
    return put(data, "format", 1 << 16)


def put(data, field, value):
    """Set a header word by its name, then fix the CRC unless it is the field."""
    struct.pack_into("<I", data, 8 + 4 * ui.FIELDS.index(field), value)
    if field != "image_crc32":
        hs, n = struct.unpack_from("<I", data, 8)[0], struct.unpack_from("<I", data, 20)[0]
        struct.pack_into("<I", data, 24, zlib.crc32(bytes(data[hs:hs + n])))
    return data


def entry(data, i, prog, off):
    eoff = struct.unpack_from("<I", data, 32)[0]
    struct.pack_into("<2I", data, eoff + 8 * i, prog, off)
    return data


def patch(data, i, off, val):
    poff = struct.unpack_from("<I", data, 40)[0]
    struct.pack_into("<2I", data, poff + 8 * i, off, val)
    return data


def flip_image(data):
    data[struct.unpack_from("<I", data, 8)[0] + 4] ^= 1
    return data


# (name, file, core, a substring of the expected error)
BAD = [
    ("short", lambda: good()[:0x5f], None, "shorter than"),
    ("magic", lambda: good().replace(b"UKRN", b"UKRX", 1), None, "no SGX5UKRN magic"),
    ("format 2.0", lambda: put(good(), "format", 2 << 16), None, "format 2.0"),
    ("format 0.3", lambda: put(good(), "format", 3), None, "format 0.3"),
    ("isa 3", lambda: put(good(), "isa", 3), None, "isa 3"),
    ("USSE2 image, USSE1 core", lambda: good(isa=2), "sgx545", "an image for USSE2; sgx545 runs USSE1"),
    ("USSE1 image, USSE2 core", lambda: good(), "sgx544", "an image for USSE1; sgx544 runs USSE2"),
    ("isa word 0, USSE2 core", lambda: put(good(), "isa", 0), "sgx544", "an image for USSE1"),
    ("header_size small", lambda: put(good(), "header_size", 0x58), None, "header_size"),
    ("header_size odd", lambda: put(good(), "header_size", 0x74), None, "header_size"),
    ("image_size 0", lambda: put(good(), "image_size", 0), None, "image_size"),
    ("image_size odd", lambda: put(good(), "image_size", 0x3c), None, "image_size"),
    ("image_size past end", lambda: put(good(), "image_size", 0x48), None, "image_size"),
    ("crc", lambda: flip_image(good()), None, "CRC-32"),
    ("interface 2.0", lambda: put(good(), "interface", 2 << 16), None, "interface 2.0"),
    ("unknown feature", lambda: put(good(), "features", SECURE | 1 << 11), None, "features 0x800"),
    ("no entries", lambda: put(good(), "n_entries", 0), None, "no entries table"),
    ("65 entries", lambda: put(good(), "n_entries", 65), None, "entries table"),
    ("entries misaligned", lambda: put(good(), "entries_off", 0x62), None, "entries table"),
    ("program 6", lambda: entry(good(), 0, 6, 0), None, "entry program 6"),
    ("entry misaligned", lambda: entry(good(), 0, 0, 4), None, "entry program 0"),
    ("entry past image", lambda: entry(good(), 0, 0, 0x40), None, "entry program 0"),
    ("no program 0", lambda: entry(good(), 0, 2, 0), None, "no program 0"),
    ("patch value 0", lambda: patch(good(), 0, 8, 0), None, "patch +0x8 <- 0"),
    ("patch value 8", lambda: patch(good(), 0, 8, 8), None, "patch +0x8 <- 8"),
    ("patch past image", lambda: patch(good(), 0, 0x3c, TA3DCTL), None, "patch +0x3c"),
    ("no placeholder", lambda: patch(good(), 0, 24, TA3DCTL), None, "no limm placeholder"),
    ("pdtable, multi-context", lambda: good(patches=((8, TA3DCTL), (16, PDTABLE))),
     "sgx545", "pdtable on a multi-context core"),
    ("not secure, multi-context", lambda: good(features=0), "sgx545", "must set SECURE"),
    ("single-context image, multi-context core",
     lambda: good(features=SECURE | SINGLE), "sgx545", "must not set SINGLE_CONTEXT"),
    ("secure image, single-context core",
     lambda: good(features=SECURE | SINGLE, patches=((8, TA3DCTL), (16, PDTABLE))),
     "sgx530", "must set SINGLE_CONTEXT, not SECURE"),
]

# (name, file, core, a substring of the expected warning or note, or None)
ACCEPTED = [
    ("good, sgx545", lambda: good(), "sgx545", None),
    ("good, sgx530", lambda: good(features=SINGLE | 0x20, patches=((8, TA3DCTL), (16, PDTABLE))),
     "sgx530", None),
    ("format word 0", lambda: put(good(), "format", 0), None, "format word 0"),
    ("format word 0, isa word 0", lambda: put(put(good(), "format", 0), "isa", 0), "sgx545",
     "format word 0"),
    ("good, sgx544", lambda: good(isa=2), "sgx544", None),
    ("isa word 0, format 1", lambda: put(good(), "isa", 0), "sgx545", "isa word 0"),
    ("placeholder not limm", lambda: not_limm(good()), None, "not a USSE1 limm"),
    ("format 1.3", lambda: put(good(), "format", 1 << 16 | 3), None, "newer than this reader"),
    ("private bit 16", lambda: put(good(), "features", SECURE | 1 << 16), None, "XFER_BANK_ALL"),
    ("interface 1.2", lambda: put(good(), "interface", 1 << 16 | 2), None, "ignores the minor"),
    ("reserved word", lambda: put(good(), "reserved1", 5), None, "reserved words"),
    ("reserved word 0x38", lambda: put(good(), "reserved0", 5), None, "reserved words"),
    ("trailing bytes", lambda: good() + b"\0" * 8, None, "after the image"),
    ("program 0 twice", lambda: good(entries=((0, 0), (0, 8))), None, "listed twice"),
    ("program 2", lambda: good(entries=((0, 0), (2, 8))), None, "enters through 0 only"),
    ("core_rev", lambda: put(good(), "core_rev", 0x1000e), None, "core revision"),
]


def example():
    """The hex block after <!-- usse-example --> in the spec."""
    doc = open(os.path.join(REPO, "docs", "USSE-FORMAT.md")).read()
    m = re.search(r"<!-- usse-example -->\s*```text\n(.*?)```", doc, re.S)
    assert m, "docs/USSE-FORMAT.md: no <!-- usse-example --> hex block"
    text = m.group(1).rstrip("\n")
    data = bytearray()
    for line in text.splitlines():
        data += bytes.fromhex(line[10:59].replace("  ", " "))
    return text, bytes(data)


def main():
    bad = 0
    for name, mk, core, want in BAD:
        r = ui.parse(bytes(mk()), core)
        if not any(want in e for e in r["errors"]):
            print(f"FAIL {name}: wanted an error with {want!r}, got {r['errors']}")
            bad += 1
    for name, mk, core, want in ACCEPTED:
        data = bytes(mk())
        r = ui.parse(data, core)
        found = r["warnings"] + r["notes"]
        if r["errors"] or (want and not any(want in m for m in found)) or \
                (not want and r["warnings"]):
            print(f"FAIL {name}: errors {r['errors']}, warnings/notes {found}")
            bad += 1
        if not r["errors"] and mkukfw.check(data):
            print(f"FAIL {name}: mkukfw --check disagrees")
            bad += 1
    # The mkukfw header carries format 1.0, the isa and the image unchanged.
    data = bytes(good())
    h = ui.parse(data)["header"]
    if h["format"] != 1 << 16 or h["isa"] != 1 or data[h["header_size"]:] != image():
        print("FAIL mkukfw: not format 1.0 and USSE1, or the image moved")
        bad += 1
    text, hdr = example()
    r = ui.parse(hdr, "sgx545", image=False)
    if r["errors"] or r["warnings"] or r["header"]["format"] != 1 << 16 or \
            r["header"]["header_size"] != len(hdr):
        print(f"FAIL spec example: {r['errors'] + r['warnings']}")
        bad += 1
    if ui.hexdump(hdr, len(hdr)) != text:
        print("FAIL spec example: not as usse-info.py --hexdump prints it")
        bad += 1
    n = len(BAD) + len(ACCEPTED) + 2
    print(f"usse-info: {n - bad}/{n} OK" if not bad else f"usse-info: {bad} FAILED")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
