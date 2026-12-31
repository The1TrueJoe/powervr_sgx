#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""gen.py refuses arguments it doesn't know, so a mistyped --check can't rewrite the docs."""

import contextlib
import io
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gen  # noqa: E402


class Args(unittest.TestCase):
    def run_gen(self, *args):
        err = io.StringIO()
        with contextlib.redirect_stderr(err), contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaises(SystemExit) as cm:
                gen.main(list(args))
        return cm.exception.code, err.getvalue()

    def test_unknown_flag(self):
        code, err = self.run_gen("--chek")
        self.assertEqual(code, 2)
        self.assertIn("--chek", err)

    def test_stray_argument(self):
        self.assertEqual(self.run_gen("check")[0], 2)

    def test_help(self):
        self.assertEqual(self.run_gen("--help")[0], 0)

    def test_check_on_clean_tree(self):
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(gen.main(["--check"]), 0)


if __name__ == "__main__":
    unittest.main()
