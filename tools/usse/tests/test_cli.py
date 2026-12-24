# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""The usse command line, and the .usse reader and writer behind it.

The tests that encode or decode need the ISA tools: they run when SGX_ASM
names an sgx-asm (`sh ukernel/sgx-asm.sh DIR`) and are skipped otherwise."""
import contextlib
import io
import json
import os
import struct
import sys
import tempfile
import textwrap
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
from usse import cli, container  # noqa: E402

LIMM_HI = 0xFC200000
HAVE_TOOLS = bool(os.environ.get("SGX_ASM"))


def run(*argv):
    """(exit status, standard output, standard error) of `usse argv...`."""
    out, err = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        try:
            rc = cli.main(list(argv))
        except SystemExit as e:
            rc = e.code
    return rc, out.getvalue(), err.getvalue()


def slurp(path, mode="rb"):
    with open(path, mode) as f:
        return f.read()


def sample(features=0x2, isa=1):
    img = bytearray(0x20)
    struct.pack_into("<2I", img, 8, 0xDBEEF, LIMM_HI)
    return container.write(bytes(img), [(0, 0)], [(8, 1)], features, 1 << 16, 0, "t", isa)


class Tmp:
    def __init__(self):
        self.d = tempfile.TemporaryDirectory()

    def file(self, name, data):
        p = os.path.join(self.d.name, name)
        with open(p, "wb" if isinstance(data, bytes) else "w") as f:
            f.write(data if isinstance(data, bytes) else textwrap.dedent(data))
        return p

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.d.cleanup()


class Container(unittest.TestCase):
    def test_write_then_parse(self):
        r = container.parse(sample())
        self.assertEqual(r["errors"], [])
        h = r["header"]
        self.assertEqual((h["format"], h["isa"], h["features"], h["build_id"]),
                         (1 << 16, 1, 2, "t"))
        self.assertEqual(r["entries"], [{"program": 0, "offset": 0}])
        self.assertEqual(r["patches"], [{"offset": 8, "value": 1}])

    def test_image_of(self):
        self.assertEqual(len(container.image_of(sample())), 0x20)

    def test_isa_against_core(self):
        r = container.parse(sample(isa=2), "sgx545")
        self.assertTrue(any("USSE2" in e for e in r["errors"]))

    def test_matches_mkukfw(self):
        root = os.path.join(HERE, "..", "..", "..")
        sys.path.insert(0, os.path.join(root, "drm", "tools"))
        try:
            import mkukfw
        except ImportError:
            self.skipTest("not in a checkout")
        img = container.image_of(sample())
        self.assertEqual(mkukfw.build(img, [(0, 0)], [(8, 1)], 2, 1 << 16, 0, "t", 1), sample())


class Info(unittest.TestCase):
    def test_ok(self):
        with Tmp() as t:
            rc, out, _ = run("info", t.file("a.usse", sample()))
        self.assertEqual(rc, 0)
        self.assertIn("OK", out)
        self.assertRegex(out, r"isa\s+USSE1")

    def test_core_rule(self):
        with Tmp() as t:
            rc, out, _ = run("info", "--core", "sgx530", t.file("a.usse", sample()))
        self.assertEqual(rc, 1)
        self.assertIn("single-context", out)

    def test_json(self):
        with Tmp() as t:
            p = t.file("a.usse", sample())
            rc, out, _ = run("info", "--json", p)
        self.assertEqual(rc, 0)
        self.assertTrue(json.loads(out)[p]["ok"])

    def test_verify_header_only(self):
        with Tmp() as t:
            rc, out, _ = run("verify", "--header-only", t.file("a.usse", sample()))
        self.assertEqual(rc, 0, out)

    def test_not_a_usse(self):
        with Tmp() as t:
            rc, out, _ = run("info", t.file("a.usse", b"\0" * 0x80))
        self.assertEqual(rc, 1)
        self.assertIn("magic", out)


class Asm(unittest.TestCase):
    SRC = """\
        .isa usse1
        .entry event
        .feature SECURE
        .interface 0x10000
        event:
                .patch ta3dctl, r17
                ba done
        done:
                nop [end]
        """

    def test_syntax_only_and_text(self):
        with Tmp() as t:
            src = t.file("p.usasm", self.SRC)
            rc, out, err = run("asm", "--syntax-only", "--text", "-", src)
        self.assertEqual(rc, 0, err)
        self.assertEqual(out.splitlines(), ["limm r17, #900847", "ba #2", "nop [end]"])

    def test_error_names_the_line(self):
        with Tmp() as t:
            src = t.file("p.usasm", ".isa usse1\n.entry event\nevent:\n  limm r1, #NOPE\n")
            rc, _, err = run("asm", "--syntax-only", src)
        self.assertEqual(rc, 1)
        self.assertRegex(err, r"p\.usasm:4: error: undefined symbol 'NOPE'")

    def test_define_and_core(self):
        with Tmp() as t:
            os.makedirs(os.path.join(t.d.name, "cores", "x"))
            t.file("cores/x/core.usasm", "R = 3\n")
            src = t.file("p.usasm", ".isa usse1\n.entry event\nevent:\nlimm r\\{R}, #V\n"
                         .replace("\\{R}", "%{R}"))
            rc, out, err = run("asm", "--syntax-only", "--text", "-", "-c", "x", "-D", "V=9", src)
        self.assertEqual(rc, 0, err)
        self.assertEqual(out.strip(), "limm r3, #9")

    @unittest.skipUnless(HAVE_TOOLS, "needs SGX_ASM")
    def test_assemble_disassemble_round_trip(self):
        with Tmp() as t:
            src = t.file("p.usasm", self.SRC)
            out = os.path.join(t.d.name, "p.usse")
            rc, _, err = run("asm", "-o", out, src)
            self.assertEqual(rc, 0, err)
            r = container.parse(slurp(out), "sgx545")
            self.assertEqual(r["errors"], [])
            self.assertEqual(r["patches"], [{"offset": 0, "value": 1}])
            rc, listing, err = run("disasm", out)
            self.assertEqual(rc, 0, err)
            self.assertIn(".patch ta3dctl, r17", listing)
            self.assertIn("ba L0002", listing)
            back = t.file("back.usasm", listing)
            rc, _, err = run("asm", "-o", os.path.join(t.d.name, "back.usse"), back)
            self.assertEqual(rc, 0, err)
            self.assertEqual(slurp(os.path.join(t.d.name, "back.usse")), slurp(out))
            rc, out_v, err = run("verify", "--core", "sgx545", out)
            self.assertEqual(rc, 0, out_v + err)
            rc, _, _ = run("diff", out, os.path.join(t.d.name, "back.usse"))
            self.assertEqual(rc, 0)


class Listing(unittest.TestCase):
    """The listing builder, on texts as a disassembler would print them."""

    def test_labels_and_patches(self):
        words = [(0, 0)] * 4
        texts = ["limm r17, #900847", "(p0) br #2", "ba #0", "nop [end]"]
        info = {"header": {"interface": 0x10000, "features": 2, "core_rev": 0},
                "entries": [{"program": 0, "offset": 0}],
                "patches": [{"offset": 0, "value": 1}]}
        out = cli.listing(words, texts, 1, "sgx545", info)
        self.assertIn(".isa usse1", out)
        self.assertIn(".entry event, event", out)
        self.assertIn(".patch ta3dctl, r17", out)
        self.assertIn("(p0) br L0003", out)
        self.assertIn("ba event", out)
        self.assertIn("L0003:", out)


class Fmt(unittest.TestCase):
    def test_layout(self):
        src = "  lbl:\n\tmov   r1,r2   ; c\n\n\n\n        .if X\n            nop\n        .endif\n"
        self.assertEqual(cli.fmt_text(src),
                         "lbl:\n        mov r1, r2    ; c\n\n        .if X\n"
                         "            nop\n        .endif\n")

    def test_idempotent(self):
        src = "lbl:\n        mov r1, r2                  ; c\n; top comment\n        nop\n"
        self.assertEqual(cli.fmt_text(src), src)
        self.assertEqual(cli.fmt_text(cli.fmt_text(src)), cli.fmt_text(src))

    def test_strings_untouched(self):
        self.assertEqual(cli.fmt_line('        .error "a,  b"'), '        .error "a,  b"')

    def test_check(self):
        with Tmp() as t:
            p = t.file("a.usasm", "mov r1,r2\n")
            rc, out, _ = run("fmt", "--check", p)
            self.assertEqual(rc, 1)
            self.assertEqual(slurp(p, "r"), "mov r1,r2\n")
            rc, _, _ = run("fmt", p)
            self.assertEqual(slurp(p, "r"), "        mov r1, r2\n")


class Lint(unittest.TestCase):
    def test_findings(self):
        with Tmp() as t:
            src = t.file("p.usasm", ".isa usse1\n.entry event\nevent:\n        nop \nlost:\n"
                         "        nop\n")
            rc, out, _ = run("lint", "--strict", src)
        self.assertEqual(rc, 1)
        self.assertIn("label lost", out)
        self.assertIn("trailing whitespace", out)
        self.assertIn("no .patch", out)


class Help(unittest.TestCase):
    def test_every_command_has_help(self):
        for cmd in ("asm", "disasm", "info", "verify", "diff", "emu", "golden", "fmt", "lint"):
            rc, out, _ = run(cmd, "--help")
            self.assertEqual(rc, 0, cmd)
            self.assertIn("usage: usse " + cmd, out)
            self.assertIn("examples:", out)
            for line in out.splitlines():
                self.assertLessEqual(len(line), 80, f"{cmd}: {line!r}")

    def test_version(self):
        rc, out, _ = run("--version")
        self.assertEqual(rc, 0)
        self.assertIn("usse 0.4.0", out)



DOC = os.path.join(HERE, "..", "..", "..", "docs", "USSE-ASM.md")


class DocExample(unittest.TestCase):
    """The quick start's program in docs/USSE-ASM.md assembles as the page says."""

    def source(self):
        with open(DOC) as f:
            doc = f.read()
        start = doc.index("```usasm\n") + len("```usasm\n")
        return doc[start:doc.index("```", start)]

    def test_resolves(self):
        with Tmp() as t:
            src = t.file("hello.usasm", self.source())
            rc, out, err = run("asm", "--syntax-only", "--text", "-", src)
        self.assertEqual(rc, 0, err)
        lines = out.strip().splitlines()
        self.assertEqual(lines[0], "limm r17, #900847")
        self.assertEqual(lines[1], "ld.a.d r1, r17, #48 [moe]")
        self.assertEqual(lines[-1], "nop [end]")
        self.assertEqual(len(lines), 8)

    @unittest.skipUnless(HAVE_TOOLS, "needs SGX_ASM")
    def test_assembles_and_verifies(self):
        with Tmp() as t:
            src = t.file("hello.usasm", self.source())
            rc, _, err = run("asm", src)
            self.assertEqual(rc, 0, err)
            out = os.path.join(t.d.name, "hello.usse")
            rc, info, err = run("info", out)
            self.assertEqual(rc, 0, info + err)
            rc, res, err = run("verify", out)
            self.assertEqual(rc, 0, res + err)


if __name__ == "__main__":
    unittest.main()
