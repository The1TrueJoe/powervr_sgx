# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""usse: the toolchain for USSE programs, the code that runs on a PowerVR SGX
core's shader engine, and for the .usse files powervr_sgx loads them from.

A program is written in .usasm (docs/USSE-ASM.md), assembled into a .usse file
(docs/USSE-FORMAT.md), and read back, checked, compared and run from there.

Run `usse COMMAND --help` for a command's options and examples.

Encoding and decoding use the host tools generated from the ISA descriptions
(sgx-asm and sgx-disasm for USSE1, sgx2-asm and sgx2-disasm for USSE2).
Build them once with `sh ukernel/sgx-asm.sh DIR` and set SGX_ASM=DIR/sgx-asm.
info, fmt, `asm --syntax-only` and `verify --header-only` need no tools;
emu and golden run inside a powervr_sgx checkout.
"""
import argparse
import difflib
import glob
import json
import os
import re
import subprocess
import sys
import textwrap

from . import __version__, asm, backend, container
from .errors import UsseError

PROGRAM_NAMES = {v: k for k, v in asm.PROGRAMS.items()}


# ---- helpers ----------------------------------------------------------------
def repo_root(start=None):
    """The checkout this package or the current directory is in, or None."""
    for d in (start, os.getcwd(), os.path.dirname(os.path.abspath(__file__))):
        while d:
            if os.path.isfile(os.path.join(d, "ukernel", "ukernel.usasm")):
                return d
            parent = os.path.dirname(d)
            if parent == d:
                break
            d = parent
    return None


def need_repo():
    root = repo_root()
    if not root:
        raise UsseError("this command runs inside a powervr_sgx checkout")
    return root


def read(path):
    try:
        with open(path, "rb") as f:
            return f.read()
    except OSError as e:
        raise UsseError(f"cannot read {path}: {e.strerror}") from None


def load_words(path, isa=None):
    """(words, isa, header or None) of a .usse file or a bare image."""
    data = read(path)
    if data[:8] == container.MAGIC:
        r = container.parse(data)
        if r["errors"]:
            raise UsseError(f"{path}: " + "; ".join(r["errors"]))
        h = r["header"]
        return backend.words(container.image_of(data)), isa or h["isa"] or 1, r
    return backend.words(data), isa or 1, None


def isa_arg(text):
    t = text.lower()
    if t in asm.ISAS:
        return asm.ISAS[t]
    if t in ("1", "2"):
        return int(t)
    raise argparse.ArgumentTypeError(f"{text}: usse1 or usse2")


def common_source_args(ap):
    ap.add_argument("source", help="the .usasm file to assemble")
    ap.add_argument("-c", "--core", help="read cores/CORE/core.usasm beside the source "
                    "first (the microkernel's per-core configuration)")
    ap.add_argument("-p", "--prelude", action="append", default=[], metavar="FILE",
                    help="a file read before the source, as if included at its top")
    ap.add_argument("-I", dest="include", action="append", default=[], metavar="DIR",
                    help="a directory .include searches after the including file's")
    ap.add_argument("-D", dest="define", action="append", default=[], metavar="NAME[=VALUE]",
                    help="set a symbol before the first line (VALUE defaults to 1)")


def assemble_source(a):
    prelude = list(a.prelude)
    if a.core:
        f = os.path.join(os.path.dirname(os.path.abspath(a.source)), "cores", a.core,
                         "core.usasm")
        if not os.path.isfile(f):
            raise UsseError(f"no core {a.core!r}: {f} does not exist")
        prelude.insert(0, f)
    defines = dict(asm.parse_define(d) for d in a.define)
    return asm.assemble(a.source, a.include, defines, prelude)


def warn_all(p):
    for loc, msg in p.warnings:
        print(f"{loc}: warning: {msg}", file=sys.stderr)


# ---- asm --------------------------------------------------------------------
def pack(p, words, build_id="", features=None):
    """The .usse file of an assembled program."""
    entries = [(n, p.labels[lbl] * 8) for n, lbl in sorted(p.entries.items())]
    patches = [(i * 8, container.PATCH_VALUES[v]) for i, v, _ in p.patches]
    return container.write(backend.image(words), entries, patches,
                           p.features if features is None else features,
                           p.interface if p.interface is not None else 1 << 16,
                           p.core_rev, build_id, p.isa)


def cmd_asm(a):
    p = assemble_source(a)
    warn_all(p)
    if a.text:
        out = "".join(t + "\n" if t else ".word %#x, %#x\n" % it.raw
                      for t, it in zip(p.text(), p.items))
        write_out(a.text, out.encode())
    if a.syntax_only:
        return 0
    words = backend.encode(p, a.asm_tool)
    if a.image:
        write_out(a.image, backend.image(words))
    data = pack(p, words, a.build_id, a.features)
    out = a.output or os.path.splitext(a.source)[0] + ".usse"
    write_out(out, data)
    if a.verbose:
        print(f"{out}: {len(words)} instructions, {len(data)} bytes, USSE{p.isa} "
              f"({p.encoding} encodings), features {p.features:#x}")
    return 0


def write_out(path, data):
    if path == "-":
        out = getattr(sys.stdout, "buffer", None)
        if out is None:                          # a text stream (tests, redirection)
            sys.stdout.write(data.decode("utf-8", "replace"))
        else:
            sys.stdout.flush()
            out.write(data)
            out.flush()
        return
    with open(path, "wb") as f:
        f.write(data)


# ---- disasm -----------------------------------------------------------------
def listing(words, texts, isa, encoding, info=None):
    """A .usasm listing of disassembled words that assembles back to them:
    branch targets and entries get labels, patch sites become .patch."""
    h = info["header"] if info else None
    entries = {e["offset"] // 8: e["program"] for e in info["entries"]} if info else {0: 0}
    patches = {pt["offset"] // 8: pt["value"] for pt in info["patches"]} if info else {}
    labels = {i: PROGRAM_NAMES.get(n, f"prog{n}") for i, n in entries.items()}
    parsed = []
    for i, t in enumerate(texts):
        try:
            pred, mnem, ops, flags = asm.parse_instruction(t)
        except UsseError:
            parsed.append(None)
            continue
        parsed.append((pred, mnem, ops, flags))
        if mnem in asm.BRANCHES and len(ops) == 1 and ops[0].startswith("#"):
            try:
                n = int(ops[0][1:], 0)
            except ValueError:
                continue
            tgt = n if mnem == "ba" else i + n
            if 0 <= tgt <= len(texts):
                labels.setdefault(tgt, f"L{tgt:04d}")
    names = {k: v for k, v in asm.ENCODING.items()}
    out = [f".isa usse{isa}" + (f", {encoding}" if encoding != names[isa] else "")]
    if h:
        out.append(f".interface {h['interface']:#x}")
        if h["features"]:
            out.append(f".feature {h['features']:#x}")
        if h["core_rev"]:
            out.append(f".core_rev {h['core_rev']:#x}")
    # a patch site in another bank than r: that bank holds the working
    # registers (TEMP_BANK), so .patch takes it
    for i in sorted(patches):
        pi = parsed[i] if i < len(parsed) else None
        m = pi and pi[1] == "limm" and pi[2] and re.fullmatch(r"([a-z]+)\d+", pi[2][0])
        if m and m.group(1) != "r":
            out.append(f'TEMP_BANK = "{m.group(1)}"')
            break
    for i, n in sorted(entries.items()):
        out.append(f".entry {PROGRAM_NAMES.get(n, n)}, {labels[i]}")
    out.append("")
    for i, (w, t) in enumerate(zip(words, texts)):
        if i in labels:
            out.append(f"{labels[i]}:")
        pi = parsed[i]
        if i in patches and pi and pi[1] == "limm" and pi[2]:
            name = container.VALUES.get(patches[i], (str(patches[i]),))[0]
            out.append(f"        .patch {name}, {pi[2][0]}")
            continue
        if pi and pi[1] in asm.BRANCHES and len(pi[2]) == 1 and pi[2][0].startswith("#"):
            try:
                n = int(pi[2][0][1:], 0)
                tgt = n if pi[1] == "ba" else i + n
                if tgt in labels:
                    t = asm.format_instruction(pi[0], pi[1], [labels[tgt]], pi[3])
            except ValueError:
                pass
        if not t.strip() or pi is None:
            out.append(f"        .word {w[0]:#010x}, {w[1]:#010x}   ; {t.strip()}")
        else:
            out.append(f"        {t.strip():<44} ; +{i * 8:#06x}")
    if len(texts) in labels:
        out.append(f"{labels[len(texts)]}:")
    return "\n".join(out) + "\n"


def cmd_disasm(a):
    words, isa, info = load_words(a.file, a.isa)
    enc = a.encoding or asm.ENCODING[isa]
    texts = backend.disassemble(words, isa, enc, a.disasm_tool)
    if a.raw:
        out = "".join(f"{i * 8:06x}: {w[0]:08x} {w[1]:08x}  {t}\n"
                      for i, (w, t) in enumerate(zip(words, texts)))
    else:
        out = listing(words, texts, isa, enc, info)
    write_out(a.output or "-", out.encode())
    return 0


# ---- info / verify ----------------------------------------------------------
def cmd_info(a):
    rc, out = 0, {}
    for path in a.files:
        data = read(path)
        r = container.parse(data, a.core)
        if r["errors"] or (a.strict and r["warnings"]):
            rc = 1
        if a.json:
            out[path] = dict(r, ok=not r["errors"])
        elif a.hexdump:
            h = r["header"]
            print(container.hexdump(data, h["header_size"] if h and h["header_size"] <= len(data)
                                    else container.HEADER_MIN))
        else:
            container.show(path, r)
    if a.json:
        json.dump(out, sys.stdout, indent=2)
        print()
    return rc


def cmd_verify(a):
    """Strict header checks, then (with the ISA tools) every word decodes and
    the listing assembles back to the same bytes."""
    rc = 0
    for path in a.files:
        data = read(path)
        r = container.parse(data, a.core)
        problems = [f"error: {m}" for m in r["errors"]] + [f"warning: {m}" for m in r["warnings"]]
        if not r["errors"] and not a.header_only:
            words, isa, info = load_words(path)
            enc = a.encoding or asm.ENCODING[isa]
            texts = backend.disassemble(words, isa, enc)
            bad = [i for i, t in enumerate(texts) if not t.strip() or "unknown" in t.lower()]
            problems += [f"error: +{i * 8:#06x} does not decode" for i in bad[:8]]
            if not bad:
                back = roundtrip(listing(words, texts, isa, enc, info), path)
                if back != container.image_of(data):
                    problems.append("error: the disassembly does not assemble back to the image")
        print(f"{path}: " + ("OK" if not problems else "FAILED"))
        for m in problems:
            print(f"  {m}")
        rc |= bool(problems)
    return rc


def roundtrip(text, name):
    import tempfile
    with tempfile.TemporaryDirectory() as d:
        src = os.path.join(d, os.path.basename(name) + ".usasm")
        with open(src, "w") as f:
            f.write(text)
        p = asm.assemble(src)
        return backend.image(backend.encode(p))


# ---- diff -------------------------------------------------------------------
def cmd_diff(a):
    sides = []
    for path in (a.a, a.b):
        words, isa, info = load_words(path, a.isa)
        enc = a.encoding or asm.ENCODING[isa]
        texts = backend.disassemble(words, isa, enc)
        sides.append([f"{t.strip()}" if not a.words else f"{w[0]:08x} {w[1]:08x}  {t.strip()}"
                      for w, t in zip(words, texts)])
    d = list(difflib.unified_diff(sides[0], sides[1], a.a, a.b, lineterm="", n=a.context))
    for line in d:
        print(line)
    return 1 if d else 0


# ---- emu --------------------------------------------------------------------
def cmd_emu(a):
    root = need_repo()
    if a.check:
        rc = 0
        for t in [os.path.join(root, "ukernel", "test_emu.py"),
                  *sorted(glob.glob(os.path.join(glob.escape(root), "ukernel", "test_sgx*.py")))]:
            rc |= subprocess.run([sys.executable, t]).returncode
        return rc
    if not a.file:
        raise UsseError("usse emu: give a .usse file, or --check")
    sys.path.insert(0, os.path.join(root, "tools", "ukernel"))
    import emu  # noqa: E402  (tools/ukernel/emu.py)
    data = read(a.file)
    r = container.parse(data)
    if r["errors"]:
        raise UsseError(f"{a.file}: " + "; ".join(r["errors"]))
    code = bytearray(container.image_of(data))
    bases = {}
    for pt in r["patches"]:                   # each buffer at its own made-up address
        base = 0x32000000 + 0x1000 * pt["value"]
        bases[container.VALUES[pt["value"]][0]] = base
        patch_limm(code, pt["offset"], base)
    entry = {e["program"]: e["offset"] for e in r["entries"]}[asm.PROGRAMS[a.program]]
    mem, regs = emu.Mem(), emu.Regs()
    for reg, val in (s.split("=") for s in a.reg):
        regs.v[int(reg, 0)] = int(val, 0)
    u = emu.USSE(bytes(code), base=0x30000000, mem=mem, regs=regs)
    try:
        u.task(entry // 8, max_steps=a.steps)
    except emu.EmuError as e:
        print(f"stopped: {e}", file=sys.stderr)
        rc = 1
    else:
        rc = 0
    for name, base in bases.items():
        print(f"; {name} at {base:#x}")
    for op, addr, val, pc in regs.log:
        print(f"{op:<3} {addr:#06x} {val:#010x}  pc {pc:#x}")
    return rc


def patch_limm(code, off, v):
    """Fill the placeholder limm at byte offset off with v, as the driver does."""
    import struct
    lo, hi = struct.unpack_from("<II", code, off)
    lo = (lo & 0xFFE00000) | (v & 0x1FFFFF)
    hi = (hi & 0xFFFC0E0F) | ((v >> 17) & 0x1F0) | ((v >> 26) << 12)
    struct.pack_into("<II", code, off, lo, hi)


# ---- golden -----------------------------------------------------------------
def cmd_golden(a):
    root = need_repo()
    check = os.path.join(root, "ukernel", "golden", "check.py")
    rc = 0
    for core in a.cores or ["sgx545", "sgx530", "sgx544"]:
        cmd = [sys.executable, check, core] + (["--write"] if a.write else [])
        if a.ref:
            cmd += ["--ref", a.ref]
        rc |= subprocess.run(cmd).returncode
    return rc


# ---- fmt --------------------------------------------------------------------
INDENT = 8


def _squeeze(code):
    """Runs of blanks outside quotes become one space, and a comma is
    followed by exactly one."""
    out, quote, i = [], False, 0
    while i < len(code):
        c = code[i]
        if c == '"':
            quote = not quote
        if not quote and c in " \t":
            while i + 1 < len(code) and code[i + 1] in " \t":
                i += 1
            if out and out[-1] not in " ,":
                out.append(" ")
        elif not quote and c == ",":
            while out and out[-1] == " ":
                out.pop()
            out.append(", ")
            while i + 1 < len(code) and code[i + 1] in " \t":
                i += 1
        else:
            out.append(c)
        i += 1
    return "".join(out).rstrip()


def fmt_line(line):
    """One source line laid out: labels at column 0, code indented at least
    eight columns in steps of four, spacing squeezed, a trailing comment
    kept at its column while the code fits before it."""
    raw = line.expandtabs(8).rstrip()
    code = asm.strip_comment(raw)
    comment = raw[len(code):]
    if not code.strip():
        return raw                               # blank, or a comment line: as written
    lead = len(code) - len(code.lstrip())
    body = _squeeze(code.strip())
    m = re.match(r"^([A-Za-z_%\\][A-Za-z0-9_%{}\\@]*:)(?:\s+(.*))?$", body)
    if m and not body.startswith("."):
        out = m.group(1)
        if m.group(2):
            out += " " + m.group(2)
    else:
        out = " " * max(INDENT, lead // 4 * 4) + body
    if comment:
        out += " " * max(len(code) - len(out), 1) + comment
    return out


def fmt_text(text):
    lines = [fmt_line(ln) for ln in text.split("\n")]
    while lines and not lines[-1]:
        lines.pop()
    out, blank = [], 0
    for ln in lines:                             # at most one blank line in a row
        blank = blank + 1 if not ln else 0
        if blank < 2:
            out.append(ln)
    return "\n".join(out) + "\n"


def cmd_fmt(a):
    rc = 0
    for path in a.files:
        old = read(path).decode("utf-8")
        new = fmt_text(old)
        if new == old:
            continue
        if a.check or a.diff:
            rc = 1
            if a.diff:
                sys.stdout.writelines(difflib.unified_diff(
                    old.splitlines(True), new.splitlines(True), path, path + " (formatted)"))
            else:
                print(f"{path}: would reformat")
        else:
            with open(path, "w", encoding="utf-8") as f:
                f.write(new)
            print(f"{path}: formatted")
    return rc


# ---- lint -------------------------------------------------------------------
def cmd_lint(a):
    p = assemble_source(a)
    found = [(str(loc), msg) for loc, msg in p.warnings]
    used = set()
    for it in p.items:
        if it.target:
            used.add(it.target[3])
    used |= set(p.entries.values())
    for name, idx in p.labels.items():
        if name not in used and not name.startswith("_"):
            found.append((str(p.label_locs[name]), f"label {name} is not a branch target "
                          "or an entry (only the manifest names it)"))
    if p.isa is not None and not p.patches:
        found.append((p.sources[-1] + ":1", "no .patch: the program has no buffer the driver fills"))
    for path in p.sources:
        for n, line in enumerate(read(path).decode("utf-8").split("\n"), 1):
            if line != line.rstrip():
                found.append((f"{path}:{n}", "trailing whitespace"))
            if "\t" in line:
                found.append((f"{path}:{n}", "a tab: indent with spaces"))
    for loc, msg in found:
        print(f"{loc}: lint: {msg}")
    if a.strict and found:
        return 1
    return 0


# ---- the command line -------------------------------------------------------
MAIN_EX = """\
examples:
  usse asm hello.usasm && usse info hello.usse
                                             assemble a program, read its header
  usse asm ukernel/ukernel.usasm -c sgx545 -o sgx545.usse
                                             build the SGX545 microkernel
  usse verify --core sgx545 sgx545.usse      check it and round-trip it
"""
ASM_EX = """\
examples:
  usse asm hello.usasm                       writes hello.usse
  usse asm ukernel/ukernel.usasm -c sgx530   the SGX530 microkernel
  usse asm ukernel/ukernel.usasm -c sgx544   the SGX544 one (USSE2, lowered)
  usse asm --syntax-only --text - hello.usasm
                                             check a source and print its
                                             instructions, without the ISA tools
"""
DISASM_EX = """\
examples:
  usse disasm sgx545.usse                    a listing on standard output
  usse disasm sgx545.usse -o back.usasm && usse asm back.usasm
                                             builds the same words again
"""
INFO_EX = """\
examples:
  usse info sgx545.usse
  usse info --core sgx530 --strict sgx530.usse
"""
VERIFY_EX = """\
examples:
  usse verify --core sgx545 sgx545.usse
"""
DIFF_EX = """\
examples:
  usse diff old.usse new.usse                exit status 1 when they differ
"""
EMU_EX = """\
examples:
  usse emu sgx545.usse --reg 0x12c=0x20000000
                                             run the event task with a timer
                                             event pending
  usse emu --check                           the microkernel's emulator tests
"""
GOLDEN_EX = """\
examples:
  usse golden                                every core
  usse golden sgx530 --write                 accept an intended change
"""
FMT_EX = """\
examples:
  usse fmt --check ukernel/src/*.usasm       exit 1 if a file would change
  usse fmt hello.usasm                       rewrite in place
"""
LINT_EX = """\
examples:
  usse lint ukernel/ukernel.usasm -c sgx545
"""


def parser():
    ap = argparse.ArgumentParser(prog="usse", description=__doc__, epilog=MAIN_EX,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--version", action="version", version=f"usse {__version__}")
    sub = ap.add_subparsers(dest="cmd", metavar="COMMAND", title="commands")
    sub.required = True

    s = sub.add_parser("asm", epilog=ASM_EX, formatter_class=argparse.RawDescriptionHelpFormatter, help="assemble a .usasm source into a .usse file",
                       description="Assemble a .usasm source (docs/USSE-ASM.md) into a .usse "
                       "file (docs/USSE-FORMAT.md).")
    common_source_args(s)
    s.add_argument("-o", "--output", metavar="OUT.usse",
                   help="the .usse file (default: the source's name, .usse)")
    s.add_argument("--image", metavar="FILE", help="also write the bare image")
    s.add_argument("--text", metavar="FILE", help="also write the resolved instruction text "
                   "('-' for standard output)")
    s.add_argument("--syntax-only", action="store_true",
                   help="read the source but do not encode it (no ISA tools needed)")
    s.add_argument("--build-id", default="", metavar="TEXT", help="the header's build_id (up to 32 characters)")
    s.add_argument("--features", type=lambda x: int(x, 0), metavar="N",
                   help="the header's features word, in place of the source's .feature")
    s.add_argument("--asm-tool", metavar="PATH", help="the ISA assembler (default: SGX_ASM)")
    s.add_argument("-v", "--verbose", action="store_true",
                   help="print the instruction count, size, ISA and features")
    s.set_defaults(fn=cmd_asm)

    s = sub.add_parser("disasm", epilog=DISASM_EX, formatter_class=argparse.RawDescriptionHelpFormatter, help="disassemble into a listing that asm reads back",
                       description="Disassemble a .usse file or a bare image into a .usasm "
                       "listing that `usse asm` assembles back to the same words.")
    s.add_argument("file", help="a .usse file, or a bare image")
    s.add_argument("--isa", type=isa_arg, help="usse1 or usse2 (default: the header's; "
                   "a bare image is usse1)")
    s.add_argument("--encoding", metavar="CORE",
                   help="the core whose encodings to decode with (default: the ISA's)")
    s.add_argument("--raw", action="store_true",
                   help="offsets, words and text, not a listing")
    s.add_argument("-o", "--output", help="write the listing here (default: standard output)")
    s.add_argument("--disasm-tool", metavar="PATH",
                   help="the ISA disassembler (default: beside SGX_ASM)")
    s.set_defaults(fn=cmd_disasm)

    s = sub.add_parser("info", epilog=INFO_EX, formatter_class=argparse.RawDescriptionHelpFormatter, help="print a .usse header and check it as the driver does",
                       description="Print a .usse file's header and tables and check them as "
                       "the driver does. Exit status 1 when a file has errors.")
    s.add_argument("files", nargs="+", help=".usse files")
    s.add_argument("--core", choices=sorted(container.CORES),
                   help="also the rules that depend on the core")
    s.add_argument("--strict", action="store_true", help="warnings fail too")
    s.add_argument("--json", action="store_true", help="print JSON")
    s.add_argument("--hexdump", action="store_true", help="the header area in hex")
    s.set_defaults(fn=cmd_info)

    s = sub.add_parser("verify", epilog=VERIFY_EX, formatter_class=argparse.RawDescriptionHelpFormatter, help="check strictly, decode every word, assemble back",
                       description="Check each .usse file strictly, then that every "
                       "instruction decodes and the disassembly assembles back to the image.")
    s.add_argument("files", nargs="+", help=".usse files")
    s.add_argument("--core", choices=sorted(container.CORES),
                   help="also the rules that depend on the core")
    s.add_argument("--encoding", metavar="CORE",
                   help="the core whose encodings to use (default: the ISA's)")
    s.add_argument("--header-only", action="store_true",
                   help="the header checks only (no ISA tools needed)")
    s.set_defaults(fn=cmd_verify)

    s = sub.add_parser("diff", epilog=DIFF_EX, formatter_class=argparse.RawDescriptionHelpFormatter, help="show the instructions two images differ in",
                       description="Disassemble two .usse files or images and print a unified "
                       "diff of their instructions. Exit status 1 when they differ.")
    s.add_argument("a", help="a .usse file or bare image")
    s.add_argument("b", help="another")
    s.add_argument("--isa", type=isa_arg, help="usse1 or usse2 (default: the headers')")
    s.add_argument("--encoding", metavar="CORE",
                   help="the core whose encodings to decode with (default: the ISA's)")
    s.add_argument("--words", action="store_true", help="show the words too")
    s.add_argument("-U", "--context", type=int, default=3, metavar="N",
                   help="lines of context around each change (default 3)")
    s.set_defaults(fn=cmd_diff)

    s = sub.add_parser("emu", epilog=EMU_EX, formatter_class=argparse.RawDescriptionHelpFormatter, help="run one task in the emulator",
                       description="Run one task of a .usse file in the USSE emulator "
                       "(tools/ukernel/emu.py) and print its register traffic, or with "
                       "--check run the microkernel's emulator tests.")
    s.add_argument("file", nargs="?", help="the .usse file (not with --check)")
    s.add_argument("--program", choices=sorted(asm.PROGRAMS), default="event",
                   help="the task to run (default: event)")
    s.add_argument("--reg", action="append", default=[], metavar="OFF=VALUE",
                   help="a register's value before the task (byte offset)")
    s.add_argument("--steps", type=int, default=200000, metavar="N",
                   help="fail if the task has not ended after N instructions (default 200000)")
    s.add_argument("--check", action="store_true",
                   help="run ukernel/test_emu.py and every ukernel/test_sgx*.py")
    s.set_defaults(fn=cmd_emu)

    s = sub.add_parser("golden", epilog=GOLDEN_EX, formatter_class=argparse.RawDescriptionHelpFormatter, help="rebuild the microkernel and check its golden hash",
                       description="Rebuild each core's microkernel and check it against "
                       "ukernel/golden/<core>.sha256.")
    s.add_argument("cores", nargs="*", help="default: sgx545 sgx530 sgx544")
    s.add_argument("--write", action="store_true", help="rewrite the golden hash")
    s.add_argument("--ref", metavar="BIN", help="on a mismatch, name the first word that "
                   "differs from this image")
    s.set_defaults(fn=cmd_golden)

    s = sub.add_parser("fmt", epilog=FMT_EX, formatter_class=argparse.RawDescriptionHelpFormatter, help="lay out .usasm sources",
                       description="Lay out .usasm sources: labels at column 0, code indented "
                       "at least eight columns in steps of four, spacing squeezed, "
                       "trailing comments kept at their columns, trailing whitespace "
                       "and repeated blank lines dropped.")
    s.add_argument("files", nargs="+", help=".usasm sources, rewritten in place")
    s.add_argument("--check", action="store_true", help="change nothing; exit 1 if a file "
                   "would change")
    s.add_argument("--diff", action="store_true", help="print the changes instead")
    s.set_defaults(fn=cmd_fmt)

    s = sub.add_parser("lint", epilog=LINT_EX, formatter_class=argparse.RawDescriptionHelpFormatter, help="assemble a source and report likely mistakes",
                       description="Assemble a source and report its warnings, labels "
                       "nothing branches to, tabs and trailing whitespace.")
    common_source_args(s)
    s.add_argument("--strict", action="store_true", help="exit 1 on any finding")
    s.set_defaults(fn=cmd_lint)
    for s in sub.choices.values():
        s.description = textwrap.fill(s.description, 79)
    return ap


def main(argv=None):
    a = parser().parse_args(argv)
    try:
        return a.fn(a) or 0
    except UsseError as e:
        print(f"usse {a.cmd}: {e}" if e.loc is None else str(e), file=sys.stderr)
        return 1
    except BrokenPipeError:
        return 0


if __name__ == "__main__":
    sys.exit(main())
