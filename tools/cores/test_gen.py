# SPDX-License-Identifier: MIT
# Copyright © 2026 SLIME
"""gen.py: escaping, chip IDs, marker handling, and the command line.

    python3 tools/cores/test_gen.py
"""

import io
import os
import shutil
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gen  # noqa: E402


class Cell(unittest.TestCase):
    def test_escapes_pipe_and_newline(self):
        self.assertEqual(gen.cell("a|b\nc"), "a\\|b c")

    def test_none_is_empty(self):
        self.assertEqual(gen.cell(None), "")


class ChipId(unittest.TestCase):
    def test_pci_range_becomes_from_to(self):
        self.assertEqual(gen.chip_id({"pci": ["8086:0be0-0bef"]}),
                         "PCI `8086:0be0` to `8086:0bef`")

    def test_single_pci_id_and_dt(self):
        self.assertEqual(gen.chip_id({"pci": ["8086:089b"], "dt": ["ti,sgx"]}),
                         "PCI `8086:089b`, `ti,sgx`")

    def test_no_ids(self):
        self.assertEqual(gen.chip_id({}), "None in mainline")


class Render(unittest.TestCase):
    def test_replaces_only_between_markers(self):
        text = "a\n<!-- cores.json:m -->\nold\n<!-- /cores.json:m -->\nb\n"
        out = gen.render(text, "m", "new")
        self.assertEqual(out, "a\n<!-- cores.json:m -->\nnew\n<!-- /cores.json:m -->\nb\n")

    def test_missing_markers_raise(self):
        with self.assertRaises(SystemExit):
            gen.render("no markers here", "m", "new")


class CommandLine(unittest.TestCase):
    """main() on a scratch copy of the repo, so no real doc is touched."""

    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        repo_docs = os.path.join(HERE, "..", "..", "docs")
        shutil.copytree(repo_docs, os.path.join(self.tmp, "docs"))
        self.old_repo, self.old_data = gen.REPO, gen.DATA
        gen.REPO = self.tmp
        gen.DATA = os.path.join(self.tmp, "docs", "data", "cores.json")

    def tearDown(self):
        gen.REPO, gen.DATA = self.old_repo, self.old_data
        shutil.rmtree(self.tmp)

    def _stale_matrix(self):
        path = os.path.join(self.tmp, "docs", "CORES.md")
        with open(path) as f:
            text = f.read()
        import re
        text = re.sub(r"(<!-- cores\.json:matrix -->\n).*?(<!-- /cores\.json:matrix -->)",
                      lambda m: m.group(1) + "STALE\n" + m.group(2), text, flags=re.S)
        with open(path, "w") as f:
            f.write(text)
        return path, text

    def test_check_reports_stale_and_does_not_write(self):
        path, stale = self._stale_matrix()
        with redirect_stdout(io.StringIO()):
            self.assertEqual(gen.main(["--check"]), 1)
        with open(path) as f:
            self.assertEqual(f.read(), stale)

    def test_unknown_flag_exits_2_and_writes_nothing(self):
        path, stale = self._stale_matrix()
        with redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit) as cm:
                gen.main(["--chek"])
        self.assertEqual(cm.exception.code, 2)
        with open(path) as f:
            self.assertEqual(f.read(), stale)

    def test_help_exits_0_and_writes_nothing(self):
        path, stale = self._stale_matrix()
        with redirect_stdout(io.StringIO()) as out:
            with self.assertRaises(SystemExit) as cm:
                gen.main(["--help"])
        self.assertEqual(cm.exception.code, 0)
        self.assertIn("usage:", out.getvalue())
        with open(path) as f:
            self.assertEqual(f.read(), stale)

    def test_default_rewrites_stale_table(self):
        path, _ = self._stale_matrix()
        with redirect_stdout(io.StringIO()):
            self.assertEqual(gen.main([]), 0)
        with open(path) as f:
            self.assertNotIn("STALE", f.read())


if __name__ == "__main__":
    unittest.main()
