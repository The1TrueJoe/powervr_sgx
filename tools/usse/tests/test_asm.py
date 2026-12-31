# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""The .usasm front end (docs/USSE-ASM.md). No ISA tools: these check the
resolved text and the header the front end produces."""
import os
import sys
import tempfile
import textwrap
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from usse import asm  # noqa: E402
from usse.errors import UsseError  # noqa: E402

HEAD = ".isa usse1\n.entry event\n"


class Source:
    """Files in a temporary directory; assemble() reads main.usasm."""

    def __init__(self, files):
        self.dir = tempfile.TemporaryDirectory()
        for name, text in files.items():
            path = os.path.join(self.dir.name, name)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w") as f:
                f.write(textwrap.dedent(text))

    def path(self, name):
        return os.path.join(self.dir.name, name)

    def assemble(self, defines=None, prelude=(), include=()):
        try:
            return asm.assemble(self.path("main.usasm"), [self.path(d) for d in include],
                                defines, [self.path(p) for p in prelude])
        finally:
            self.dir.cleanup()


def build(body, **kw):
    return Source({"main.usasm": HEAD + "event:\n" + textwrap.dedent(body)}).assemble(**kw)


def text(body, **kw):
    return build(body, **kw).text()


class Basics(unittest.TestCase):
    def test_instructions_pass_through(self):
        self.assertEqual(text("mov r1, r2\nnop [end]\n"), ["mov r1, r2", "nop [end]"])

    def test_immediates_are_evaluated(self):
        self.assertEqual(text("X = 0x1c0\nlimm r1, #X / 4\nstr #X/4 + 1, r1\n"),
                         ["limm r1, #112", "str #113, r1"])

    def test_suffix_kept(self):
        self.assertEqual(text("H = 2\nmov r1, #H*2.lo\n"), ["mov r1, #4.lo"])

    def test_predicate_and_flags(self):
        self.assertEqual(text("(p0) ld.a.d r1, r17, #2*2 [moe]\n"),
                         ["(p0) ld.a.d r1, r17, #4 [moe]"])

    def test_comments(self):
        self.assertEqual(text("mov r1, r2 ; a comment\n; a line\n"), ["mov r1, r2"])

    def test_header(self):
        p = build(".feature SECURE, VIS_RESULTS\n.interface 0x10000\n.core_rev 5\nnop\n")
        self.assertEqual((p.isa, p.encoding, p.features, p.interface, p.core_rev),
                         (1, "sgx545", 0x12, 0x10000, 5))
        self.assertEqual(p.entries, {0: "event"})

    def test_isa_encoding(self):
        p = Source({"main.usasm": ".isa usse2, sgx554\n.entry event\nevent:\nnop\n"}).assemble()
        self.assertEqual((p.isa, p.encoding), (2, "sgx554"))


class Labels(unittest.TestCase):
    def test_ba_absolute_br_relative(self):
        t = text("""\
            nop
            ba there
            br there
            nop
            there:
            (p0) br back [sync]
            back:
            nop
            """)
        self.assertEqual(t, ["nop", "ba #4", "br #2", "nop", "(p0) br #1 [sync]", "nop"])

    def test_undefined_label(self):
        with self.assertRaisesRegex(UsseError, "undefined label 'nowhere'"):
            build("ba nowhere\n")

    def test_duplicate_label(self):
        with self.assertRaisesRegex(UsseError, "already defined"):
            build("a:\nnop\na:\nnop\n")

    def test_entry_label(self):
        p = Source({"main.usasm": """\
            .isa usse1
            .entry event
            .entry pds1, start1
            event:
                nop
            start1:
                nop
            """}).assemble()
        self.assertEqual(p.entries, {0: "event", 1: "start1"})
        self.assertEqual(p.labels["start1"], 1)

    def test_no_event_entry(self):
        with self.assertRaisesRegex(UsseError, "entry event"):
            Source({"main.usasm": ".isa usse1\nevent:\nnop\n"}).assemble()

    def test_no_isa(self):
        with self.assertRaisesRegex(UsseError, ".isa"):
            Source({"main.usasm": ".entry event\nevent:\nnop\n"}).assemble()


class Symbols(unittest.TestCase):
    def test_default_and_define(self):
        src = ".default OPT, 0\n.if OPT\nmov r1, r2\n.endif\nnop\n"
        self.assertEqual(text(src), ["nop"])
        self.assertEqual(text(src, defines={"OPT": 1}), ["mov r1, r2", "nop"])

    def test_equ_is_constant(self):
        with self.assertRaisesRegex(UsseError, "constant"):
            build(".equ K, 1\nK = 2\nnop\n")

    def test_undef(self):
        with self.assertRaisesRegex(UsseError, "undefined symbol 'R'"):
            build("R = 4\n.undef R\nlimm r1, #R\n")

    def test_parse_define(self):
        self.assertEqual(asm.parse_define("X"), ("X", 1))
        self.assertEqual(asm.parse_define("X=0x10"), ("X", 16))
        with self.assertRaises(UsseError):
            asm.parse_define("1X=2")

    def test_core_symbol(self):
        self.assertEqual(text('.core sgx530\n.if CORE == "sgx530"\nnop\n.endif\n'), ["nop"])


class Blocks(unittest.TestCase):
    def test_if_elif_else(self):
        src = """\
            .if N == 1
                mov r1, r1
            .elif N == 2
                mov r2, r2
            .else
                mov r3, r3
            .endif
            """
        for n, want in ((1, "r1"), (2, "r2"), (7, "r3")):
            self.assertEqual(text(src, defines={"N": n}), [f"mov {want}, {want}"])

    def test_untaken_arm_is_not_read(self):
        self.assertEqual(text(".if 0\nnosuchmacro r1, #UNDEFINED\n.endif\nnop\n"), ["nop"])

    def test_ifdef(self):
        src = ".ifdef X\nmov r1, r1\n.endif\n.ifndef X\nmov r2, r2\n.endif\n"
        self.assertEqual(text(src), ["mov r2, r2"])
        self.assertEqual(text(src, defines={"X": 0}), ["mov r1, r1"])

    def test_unclosed(self):
        with self.assertRaisesRegex(UsseError, "has no .endif"):
            build(".if 1\nnop\n")

    def test_stray_closer(self):
        with self.assertRaisesRegex(UsseError, "without its opening"):
            build("nop\n.endif\n")

    def test_rept(self):
        self.assertEqual(text(".rept 3\nnop\n.endr\n"), ["nop"] * 3)

    def test_table_and_for(self):
        t = text("""\
            .table REGS
            0x10, 1
            0x20, 2
            .endtable
            .for reg, word in REGS
                ld.a.d r5, r9, #word [moe]
                str #reg / 4, r5
            .endfor
            """)
        self.assertEqual(t, ["ld.a.d r5, r9, #1 [moe]", "str #4, r5",
                             "ld.a.d r5, r9, #2 [moe]", "str #8, r5"])

    def test_table_append(self):
        p = build(".table T\n1\n.endtable\n.table T, append\n2\n3\n.endtable\nnop\n")
        self.assertEqual(p.symbols["T"], ((1,), (2,), (3,)))

    def test_for_one_name_binds_the_value(self):
        self.assertEqual(text(".for i in range(2)\nlimm r1, #i\n.endfor\n"),
                         ["limm r1, #0", "limm r1, #1"])

    def test_for_restores_names(self):
        p = build("i = 9\n.for i in range(2)\nnop\n.endfor\n")
        self.assertEqual(p.symbols["i"], 9)

    def test_for_row_width(self):
        with self.assertRaisesRegex(UsseError, "has 1 values"):
            build(".table T\n1\n.endtable\n.for a, b in T\nnop\n.endfor\n")


class Macros(unittest.TestCase):
    def test_parameters(self):
        t = text("""\
            .macro ld dst, off=4
                ld.a.d r\\dst, r17, #\\off [moe]
            .endm
            ld 3
            ld 5, off=8
            ld off=1, dst=2
            """)
        self.assertEqual(t, ["ld.a.d r3, r17, #4 [moe]", "ld.a.d r5, r17, #8 [moe]",
                             "ld.a.d r2, r17, #1 [moe]"])

    def test_unique_labels(self):
        t = text("""\
            .macro spin
            top\\@:
                ba top\\@
            .endm
            spin
            spin
            """)
        self.assertEqual(t, ["ba #0", "ba #1"])

    def test_braced_parameter(self):
        t = text("""\
            .macro settle tag
            \\{tag}_spin:
                br \\{tag}_spin
            .endm
            settle ta
            """)
        self.assertEqual(t, ["br #0"])

    def test_interpolation(self):
        p = build("N = 3\nwait%{N}:\nmov r%{N + 1}, r2\n")
        self.assertEqual(p.text(), ["mov r4, r2"])
        self.assertIn("wait3", p.labels)

    def test_missing_argument(self):
        with self.assertRaisesRegex(UsseError, "no value for b"):
            build(".macro m a, b\nnop\n.endm\nm 1\n")

    def test_error_trace(self):
        src = Source({"main.usasm": HEAD + """\
            .macro inner
                limm r1, #NOPE
            .endm
            .macro outer
                inner
            .endm
            event:
                outer
            """})
        with self.assertRaises(UsseError) as cm:
            src.assemble()
        lines = str(cm.exception).splitlines()
        self.assertRegex(lines[0], r"main\.usasm:4: error: undefined symbol 'NOPE'")
        self.assertRegex(lines[1], r"main\.usasm:7: note: expanded from here")
        self.assertRegex(lines[2], r"main\.usasm:10: note: expanded from here")


class Includes(unittest.TestCase):
    def test_relative_then_search_path(self):
        p = Source({
            "main.usasm": HEAD + '.include "sub/a.usasm"\n.include "lib.usasm"\nevent:\nnop\n',
            "sub/a.usasm": '.include "b.usasm"\n',
            "sub/b.usasm": "B = 2\n",
            "inc/lib.usasm": "L = B + 1\n",
        }).assemble(include=["inc"])
        self.assertEqual(p.symbols["L"], 3)

    def test_prelude(self):
        p = Source({"core.usasm": "R = 7\n",
                    "main.usasm": HEAD + "event:\nlimm r1, #R\n"}).assemble(prelude=["core.usasm"])
        self.assertEqual(p.text(), ["limm r1, #7"])

    def test_missing(self):
        with self.assertRaisesRegex(UsseError, "not found"):
            build('.include "nope.usasm"\n')


class Directives(unittest.TestCase):
    def test_patch(self):
        p = build("nop\n.patch ta3dctl, r17\n.patch pdtable, r14\n")
        self.assertEqual(p.text()[1:], ["limm r17, #900847", "limm r14, #900847"])
        self.assertEqual([(i, v) for i, v, _ in p.patches], [(1, "ta3dctl"), (2, "pdtable")])

    def test_patch_temp_bank(self):
        # a working register in the core's TEMP_BANK (the SGX535's pa) takes
        # a patch; without TEMP_BANK it is refused
        p = build('TEMP_BANK = "pa"\n.patch ta3dctl, pa17\n')
        self.assertEqual(p.text(), ["limm pa17, #900847"])
        with self.assertRaisesRegex(UsseError, "must be a temporary"):
            build(".patch ta3dctl, pa17\n")

    def test_patch_bad_value(self):
        with self.assertRaisesRegex(UsseError, "not one of"):
            build(".patch nothing, r1\n")

    def test_word(self):
        p = build(".word 0x1, 0xfc200000\n")
        self.assertEqual(p.items[0].raw, (1, 0xFC200000))

    def test_waitsite(self):
        p = build('.waitsite 1, 0xa2c, 0x4, "set"\nnop\n')
        self.assertEqual(p.waits, [(1, 0xA2C, 4, "set")])

    def test_error_and_warning(self):
        p = build('.warning "careful"\nnop\n')
        self.assertEqual(p.warnings[0][1], "careful")
        with self.assertRaisesRegex(UsseError, "stop here"):
            build('.error "stop here"\n')

    def test_unknown_directive(self):
        with self.assertRaisesRegex(UsseError, "unknown directive .bogus"):
            build(".bogus 1\n")


class Canonical(unittest.TestCase):
    def test_spacing_and_hex(self):
        self.assertEqual(asm.canonical("(p0)  ld.a.d r1,r17, #0x10 [moe,  wait=7]"),
                         "(p0) ld.a.d r1, r17, #16 [moe, wait=7]")


if __name__ == "__main__":
    unittest.main()
