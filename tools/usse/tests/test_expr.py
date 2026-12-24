# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""Expressions (docs/USSE-ASM.md, "Expressions")."""
import os
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from usse.errors import UsseError  # noqa: E402
from usse.expr import Table, evaluate, split_args  # noqa: E402

SYMS = {"A": 5, "B": 3, "T": Table([(1, 10), (2, 20), (3, 30)]), "S": "sgx530"}


def ev(text, syms=SYMS):
    def look(n):
        if n in syms:
            return syms[n]
        raise UsseError(f"undefined symbol {n!r}")
    return evaluate(text, look)


class Numbers(unittest.TestCase):
    def test_literals(self):
        self.assertEqual(ev("0x1f"), 31)
        self.assertEqual(ev("0b101"), 5)
        self.assertEqual(ev("1_000"), 1000)
        self.assertEqual(ev("0xdb_eef"), 0xdbeef)

    def test_precedence(self):
        self.assertEqual(ev("1 + 2 * 3"), 7)
        self.assertEqual(ev("(1 + 2) * 3"), 9)
        self.assertEqual(ev("1 << 2 + 1"), 8)
        self.assertEqual(ev("6 & 3 | 8"), 10)
        self.assertEqual(ev("1 | 2 ^ 3 & 1"), 1 | (2 ^ (3 & 1)))
        self.assertEqual(ev("A > B == 1"), 1)

    def test_floor_division(self):
        self.assertEqual(ev("-7 / 2"), -4)
        self.assertEqual(ev("-7 % 2"), 1)
        self.assertEqual(ev("0x1c0 / 4"), 0x70)

    def test_unary(self):
        self.assertEqual(ev("-A"), -5)
        self.assertEqual(ev("~0 & 0xff"), 0xff)
        self.assertEqual(ev("!A"), 0)
        self.assertEqual(ev("!!A"), 1)

    def test_division_by_zero(self):
        with self.assertRaises(UsseError):
            ev("A / 0")


class ShortCircuit(unittest.TestCase):
    def test_ternary_skips_the_other_arm(self):
        self.assertEqual(ev("A ? B : UNDEFINED"), 3)
        self.assertEqual(ev("0 ? UNDEFINED : B"), 3)

    def test_logical_operators_skip(self):
        self.assertEqual(ev("defined(X) && X > 2"), 0)
        self.assertEqual(ev("1 || X"), 1)
        self.assertEqual(ev("0 && X"), 0)

    def test_nested_ternary(self):
        self.assertEqual(ev("A > 9 ? 1 : A > 4 ? 2 : 3"), 2)

    def test_undefined_is_an_error_when_used(self):
        with self.assertRaises(UsseError):
            ev("1 ? X : 0")


class Tables(unittest.TestCase):
    def test_len_and_index(self):
        self.assertEqual(ev("len(T)"), 3)
        self.assertEqual(ev("T[1][1]"), 20)
        self.assertEqual(ev("len(T[0])"), 2)

    def test_min_max(self):
        self.assertEqual(ev("max(T, 1)"), 30)
        self.assertEqual(ev("min(T, 0)"), 1)
        self.assertEqual(ev("max(A, B, 9)"), 9)

    def test_range(self):
        self.assertEqual(ev("range(3)"), ((0,), (1,), (2,)))
        self.assertEqual(ev("len(range(2, 10, 4))"), 2)

    def test_index_out_of_range(self):
        with self.assertRaises(UsseError):
            ev("T[3]")

    def test_table_where_a_number_belongs(self):
        with self.assertRaises(UsseError):
            ev("T + 1")


class Strings(unittest.TestCase):
    def test_compare(self):
        self.assertEqual(ev('S == "sgx530"'), 1)
        self.assertEqual(ev('S != "sgx545"'), 1)

    def test_defined(self):
        self.assertEqual(ev("defined(A)"), 1)
        self.assertEqual(ev("defined(NOPE)"), 0)


class SplitArgs(unittest.TestCase):
    def test_commas(self):
        self.assertEqual(split_args("a, b,c"), ["a", "b", "c"])

    def test_brackets_and_quotes(self):
        self.assertEqual(split_args('min(a, b), "x, y", [moe, wait=7]'),
                         ["min(a, b)", '"x, y"', "[moe, wait=7]"])


if __name__ == "__main__":
    unittest.main()
