# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
"""Lowering (usse/lower.py, docs/USSE-ASM.md "Lowering"): a USSE1-spelled
source assembled for a USSE2 core. No ISA tools: these check the text the
front end hands the back end."""
import os
import sys
import tempfile
import textwrap
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from usse import asm, lower  # noqa: E402
from usse.errors import UsseError  # noqa: E402

HEAD = ".isa usse2, sgx544\n.lower usse1{gaps}\n.entry event\nevent:\n"


def build(body, gaps=", idf=f8200000", head=HEAD):
    with tempfile.TemporaryDirectory() as d:
        path = os.path.join(d, "main.usasm")
        with open(path, "w") as f:
            f.write(head.format(gaps=gaps) + textwrap.dedent(body))
        return asm.assemble(path)


def text(body, **kw):
    return build(body, **kw).text()


class Rewrites(unittest.TestCase):
    def test_ba_becomes_br(self):
        self.assertEqual(text("a:\n(p0) ba a\nba a [link]\n"),
                         ["(p0) br #0", "br #-1 [link]"])

    def test_ba_forward_target(self):
        self.assertEqual(text("ba b\nmov r1, r2\nb:\nnop\n"),
                         ["br #2", "or r1, r2, #0", "nop"])

    def test_ldr_goes_through_the_pair(self):
        self.assertEqual(text("ldr r5, #0x138/4\n"),
                         [f"ldr r{lower.LDR_PAIR}, #78", "wdf", f"or r5, r{lower.LDR_PAIR}, #0"])

    def test_task_end_gets_the_word(self):
        self.assertEqual(text("nop [end]\n"), [lower.END_WORD, "nop [end]"])

    def test_task_end_word_not_doubled(self):
        self.assertEqual(text("fa440700\nnop [end]\n"), [lower.END_WORD, "nop [end]"])

    def test_word_before_a_label_is_not_the_ends(self):
        # a branch to the end skips the word before the label, so the end gets its own
        self.assertEqual(text("fa440700\nx:\nnop [end]\n"),
                         [lower.END_WORD, lower.END_WORD, "nop [end]"])

    def test_mov_is_or(self):
        self.assertEqual(text("mov r16, r8 [mask=1]\n(p1) mov r1, r2\n"),
                         ["or r16, r8, #0", "(p1) or r1, r2, #0"])

    def test_phas_dropped(self):
        self.assertEqual(text("phas\nnop\n"), ["nop"])

    def test_other_instructions_pass(self):
        self.assertEqual(text("limm r1, #2*3\nstr #4, r1\n"), ["limm r1, #6", "str #4, r1"])

    def test_isa_symbol(self):
        self.assertEqual(text(".if ISA == 2\nnop\n.endif\n"), ["nop"])


class Gaps(unittest.TestCase):
    def test_idf_written_as_named(self):
        self.assertEqual(text("idf\n(p0) idf\n"), ["f8200000", "(p0) f8200000"])

    def test_idf_dropped(self):
        self.assertEqual(text("idf\nwdf\n", gaps=", idf=drop"), ["wdf"])

    def test_settled_forms_pass_through(self):
        # idf, setl and savl have settled USSE2 words (usse2-isa.md "Round 2")
        self.assertEqual(text("idf\nx:\nidf\nsavl r23\nsetl r5\n", gaps=""),
                         ["idf", "idf", "savl r23", "setl r5"])

    def test_register_index_ldr_kept(self):
        self.assertEqual(text("ldr r7, r5\nldr r7, pa5 [drc=1]\n", gaps=""),
                         ["ldr r7, r5", "ldr r7, pa5 [drc=1]"])

    def test_emit_t2_counts_pairs(self):
        self.assertEqual(text("emit.t2 r0, r2, r4 [f12 f13 imm=2115]\n", gaps=""),
                         ["emit.t2 r0, r2, r4 [f12 f13 imm=2115]"])
        with self.assertRaises(UsseError):
            build("emit.t2 r0, r1, r2 [f12 f13 imm=2115]\n", gaps="")

    def test_bad_gap_argument(self):
        with self.assertRaises(UsseError):
            build("nop\n", gaps=", ldr=drop")


class Refusals(unittest.TestCase):
    def test_pair_registers_are_reserved(self):
        for r in (lower.LDR_PAIR, lower.LDR_PAIR + 1):
            with self.assertRaises(UsseError):
                build(f"limm r{r}, #1\n")

    def test_ba_to_a_number(self):
        with self.assertRaises(UsseError):
            build("ba #4\n")

    def test_predicated_ldr(self):
        with self.assertRaises(UsseError):
            build("(p0) ldr r1, #2\n")

    def test_only_usse2_is_lowered(self):
        with self.assertRaises(UsseError):
            build("nop\n", head=".isa usse1\n.lower usse1{gaps}\n.entry event\nevent:\n")

    def test_lower_before_the_first_instruction(self):
        with self.assertRaises(UsseError):
            build("nop\n", head=".isa usse2\n.entry event\nevent:\nnop\n.lower usse1{gaps}\n")

    def test_lower_once(self):
        with self.assertRaises(UsseError):
            build("nop\n", head=HEAD + ".lower usse1\n")


class Worker(unittest.TestCase):
    def test_worker_entry_and_emitpds_patch(self):
        p = build(".patch emitpds, r2\nnop [end]\n.entry worker\nworker:\n"
                  ".patch ta3dctl, r17\nnop [end]\n")
        self.assertEqual(p.entries[asm.PROGRAMS["worker"]], "worker")
        self.assertEqual([v for _, v, _ in p.patches], ["emitpds", "ta3dctl"])


if __name__ == "__main__":
    unittest.main()
