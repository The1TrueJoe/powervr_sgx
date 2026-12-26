# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""The .usasm front end (docs/USSE-ASM.md): includes, symbols, tables,
macros, conditionals and loops, the header directives, and labels.

assemble() turns a source into a Program: one line of plain USSE text per
instruction, every expression evaluated and every label resolved, plus what
goes into the .usse header. The text is the ISA back end's input
(backend.py); this module knows no encodings.
"""
import os
import re

from . import lower
from .errors import Loc, UsseError
from .expr import Table, evaluate, evaluate_int, split_args

ISAS = {"usse1": 1, "usse2": 2}
# the core whose encodings each instruction set assembles with, unless .isa names one
ENCODING = {1: "sgx545", 2: "sgx544"}
PROGRAMS = {"event": 0, "pds1": 1, "pds2": 2, "pds3": 3, "pds4": 4, "worker": 5}
PATCH_VALUES = {"ta3dctl": 1, "hostctl": 2, "ccbctl": 3, "ccb": 4, "misc": 5, "pdtable": 6,
                "emitpds": 7}
FEATURES = {"CLEANUP_V2": 1 << 0, "SECURE": 1 << 1, "DONE_SEQ": 1 << 2,
            "SINGLE_CONTEXT": 1 << 3, "VIS_RESULTS": 1 << 4, "SGX530_ZLS": 1 << 5,
            "DCU_INVAL": 1 << 6, "RENDER_3D": 1 << 7, "HOST_TA_EVENTS": 1 << 8,
            "XR_RELEASE_BY_HOST": 1 << 9, "HOST_EVENTS": 1 << 10, "XFER_BANK_ALL": 1 << 16}
PLACEHOLDER = 0xDBEEF
BRANCHES = ("ba", "br")
MAX_DEPTH = 64

_IDENT = r"[A-Za-z_][A-Za-z0-9_]*"
_LABEL = re.compile(rf"^({_IDENT}):(?=\s|$)")
_ASSIGN = re.compile(rf"^({_IDENT})\s*=(?!=)\s*(.*)$")
_PARAM = re.compile(r"\\(?:\{(" + _IDENT + r")\}|(" + _IDENT + r")|(@))")
_SUFFIX = re.compile(r"((?:\.(?:f16|c10|lo|hi|l[0-3]))+)$")
_FLAGS = re.compile(r"\s(\[[^\[\]]*\])\s*$")

# block directives and the one that closes each
_BLOCKS = {".if": ".endif", ".ifdef": ".endif", ".ifndef": ".endif",
           ".macro": ".endm", ".for": ".endfor", ".rept": ".endr",
           ".table": ".endtable"}
_CLOSERS = set(_BLOCKS.values())


class Item:
    """One instruction: text (USSE assembly) or raw (lo, hi) words."""

    __slots__ = ("text", "raw", "loc", "target")

    def __init__(self, loc, text=None, raw=None, target=None):
        self.text, self.raw, self.loc, self.target = text, raw, loc, target


class Program:
    """The assembled source, before encoding."""

    def __init__(self):
        self.items = []         # Item, one per instruction
        self.labels = {}        # name -> instruction index
        self.label_locs = {}
        self.entries = {}       # program number -> label name
        self.entry_locs = {}
        self.patches = []       # (instruction index, value name, loc)
        self.features = 0
        self.isa = None         # 1 or 2
        self.encoding = None    # the core whose encodings the back end uses
        self.core = None
        self.core_rev = 0
        self.interface = None
        self.waits = []         # (id, poll, mask, until), the bounded waits
        self.warnings = []      # (loc, message)
        self.symbols = {}
        self.sources = []       # every file read, in order

    def text(self):
        """The instructions as USSE text, labels resolved."""
        return [it.text for it in self.items]


class _Macro:
    def __init__(self, name, params, body, loc):
        self.name, self.params, self.body, self.loc = name, params, body, loc


def strip_comment(line):
    """line without a ; comment (outside quotes)."""
    quote = False
    for i, c in enumerate(line):
        if c == '"':
            quote = not quote
        elif c == ";" and not quote:
            return line[:i]
    return line


def parse_instruction(text):
    """(predicate, mnemonic, operands, flags) of an instruction line. The
    predicate keeps its parentheses; flags keep their brackets."""
    s = text.strip()
    pred = ""
    if s.startswith("("):
        end = s.find(")")
        if end < 0:
            raise UsseError(f"unclosed predicate in {text!r}")
        pred, s = s[:end + 1], s[end + 1:].strip()
    flags = ""
    m = _FLAGS.search(" " + s)
    if m:
        flags = m.group(1)
        s = (" " + s)[:m.start()].strip()
    parts = s.split(None, 1)
    if not parts:
        raise UsseError(f"no instruction in {text!r}")
    mnem = parts[0]
    ops = split_args(parts[1]) if len(parts) > 1 else []
    return pred, mnem, ops, flags


def format_instruction(pred, mnem, ops, flags):
    s = (pred + " " if pred else "") + mnem
    if ops:
        s += " " + ", ".join(ops)
    if flags:
        s += " " + flags
    return s


def canonical(text):
    """An instruction's text with spacing normalized and every numeric
    immediate in decimal, for comparing two listings."""
    pred, mnem, ops, flags = parse_instruction(text)
    out = []
    for op in ops:
        if op.startswith("#"):
            m = _SUFFIX.search(op)
            sfx = m.group(1) if m else ""
            body = op[1:len(op) - len(sfx)]
            try:
                op = f"#{int(body, 0)}{sfx}"
            except ValueError:
                pass
        out.append(op)
    flags = "[" + ", ".join(f.strip() for f in flags[1:-1].split(",")) + "]" if flags else ""
    return format_instruction(pred.replace(" ", ""), mnem, out, flags)


class Assembler:
    """Reads .usasm sources into a Program. include_dirs are searched after
    the including file's own directory; defines are -D symbols, set before the
    first line."""

    def __init__(self, include_dirs=(), defines=None):
        self.include_dirs = list(include_dirs)
        self.p = Program()
        self.symbols = self.p.symbols
        self.constants = set()
        self.macros = {}
        self.expansions = 0
        self.depth = 0
        self.lowering = None        # .lower: a lower.Lowering
        self.where = "(start)"      # the last label not starting with _, for its errors
        self.label_at = set()       # the instruction indices a label marks
        for name, value in (defines or {}).items():
            self.symbols[name] = value

    # ---- input --------------------------------------------------------------
    def read(self, path, via=None):
        try:
            with open(path, encoding="utf-8") as f:
                text = f.read()
        except OSError as e:
            raise UsseError(f"cannot read {path}: {e.strerror}", via) from None
        self.p.sources.append(path)
        return [(Loc(path, n, via), line) for n, line in enumerate(text.split("\n"), 1)]

    def find_include(self, name, loc):
        here = os.path.dirname(loc.path)
        for d in [here] + self.include_dirs:
            p = os.path.normpath(os.path.join(d, name))
            if os.path.isfile(p):
                return p
        raise UsseError(f"include file {name!r} not found (searched {here}"
                        + "".join(", " + d for d in self.include_dirs) + ")", loc)

    def assemble_file(self, path, prelude=()):
        """The program in path; prelude is a list of files read first, as if
        each were included at its top."""
        for pre in prelude:
            self.run(self.read(pre))
        self.run(self.read(path))
        return self.finish()

    # ---- symbols ------------------------------------------------------------
    def lookup(self, name):
        if name in self.symbols:
            return self.symbols[name]
        raise UsseError(f"undefined symbol {name!r}")

    def value(self, text, loc):
        try:
            return evaluate(text, self.lookup)
        except UsseError as e:
            raise e.at(loc)

    def number(self, text, loc):
        try:
            return evaluate_int(text, self.lookup)
        except UsseError as e:
            raise e.at(loc)

    def define(self, name, value, loc, const=False, default=False):
        if default and name in self.symbols:
            return
        if name in self.constants and self.symbols.get(name) != value:
            raise UsseError(f"{name} is a constant (.equ); it can't change", loc)
        if name in self.p.labels:
            raise UsseError(f"symbol {name} has the name of a label", loc)
        self.symbols[name] = value
        if const:
            self.constants.add(name)

    def interpolate(self, text, loc):
        """Replace each %{expr} with the expression's decimal value."""
        out, i = [], 0
        while True:
            j = text.find("%{", i)
            if j < 0:
                out.append(text[i:])
                return "".join(out)
            depth, k = 1, j + 2
            while k < len(text) and depth:
                depth += {"{": 1, "}": -1}.get(text[k], 0)
                k += 1
            if depth:
                raise UsseError(f"unclosed %{{ in {text.strip()!r}", loc)
            out.append(text[i:j])
            out.append(str(self.number(text[j + 2:k - 1], loc)))
            i = k

    # ---- the line loop --------------------------------------------------------
    def run(self, lines):
        self.depth += 1
        if self.depth > MAX_DEPTH:
            raise UsseError("includes, macros or loops nest deeper than "
                            f"{MAX_DEPTH}", lines[0][0] if lines else None)
        try:
            i = 0
            while i < len(lines):
                loc, raw = lines[i]
                line = strip_comment(raw).strip()
                i += 1
                if not line:
                    continue
                word = line.split(None, 1)[0].lower()
                if word in _BLOCKS:
                    body, i = self.collect(lines, i - 1)
                    self.block(word, loc, line, body)
                elif word in _CLOSERS or word in (".else", ".elif"):
                    raise UsseError(f"{word} without its opening directive", loc)
                else:
                    self.line(loc, line)
        finally:
            self.depth -= 1

    def collect(self, lines, start):
        """The lines of the block that opens at lines[start], up to its
        closing directive; returns (body, the index after the closer)."""
        loc, raw = lines[start]
        opener = strip_comment(raw).split(None, 1)[0].lower()
        closer = _BLOCKS[opener]
        depth, i = 1, start + 1
        while i < len(lines):
            word = strip_comment(lines[i][1]).strip().split(None, 1)
            word = word[0].lower() if word else ""
            if _BLOCKS.get(word) == closer:
                depth += 1
            elif word == closer:
                depth -= 1
                if not depth:
                    return lines[start + 1:i], i + 1
            i += 1
        raise UsseError(f"{opener} has no {closer}", loc)

    def block(self, word, loc, line, body):
        rest = line.split(None, 1)[1] if len(line.split(None, 1)) > 1 else ""
        if word in (".if", ".ifdef", ".ifndef"):
            self.conditional(word, rest, loc, body)
        elif word == ".macro":
            self.macro(rest, loc, body)
        elif word == ".for":
            self.loop(rest, loc, body)
        elif word == ".rept":
            n = self.number(rest, loc)
            if n < 0:
                raise UsseError(f".rept count {n} is negative", loc)
            for _ in range(n):
                self.run(body)
        elif word == ".table":
            self.table(rest, loc, body)

    def conditional(self, word, rest, loc, body):
        """.if/.ifdef/.ifndef, its .elif and .else arms, up to .endif."""
        arms, cur, depth = [], [], 0
        cond = (word, rest, loc)
        for bl in body:
            w = strip_comment(bl[1]).strip().split(None, 1)
            w0 = w[0].lower() if w else ""
            if w0 in _BLOCKS:
                depth += 1
            elif w0 in _CLOSERS:
                depth -= 1
            if depth == 0 and w0 in (".elif", ".else"):
                arms.append((cond, cur))
                cur = []
                cond = (w0, w[1] if len(w) > 1 else "", bl[0])
                continue
            cur.append(bl)
        arms.append((cond, cur))
        seen_else = False
        for (kind, text, at), lines in arms:
            if seen_else:
                raise UsseError(f"{kind} after .else", at)
            if kind == ".else":
                if text.strip():
                    raise UsseError(".else takes no expression", at)
                seen_else = True
                take = True
            elif kind in (".ifdef", ".ifndef"):
                name = text.strip()
                if not re.fullmatch(_IDENT, name):
                    raise UsseError(f"{kind} takes one name, not {text!r}", at)
                take = (name in self.symbols) == (kind == ".ifdef")
            else:
                if not text.strip():
                    raise UsseError(f"{kind} needs an expression", at)
                take = bool(self.number(text, at))
            if take:
                self.run(lines)
                return

    def macro(self, rest, loc, body):
        parts = rest.split(None, 1)
        if not parts or not re.fullmatch(_IDENT, parts[0]):
            raise UsseError(".macro needs a name", loc)
        name = parts[0]
        params = []
        for p in split_args(parts[1]) if len(parts) > 1 else []:
            pname, _, default = p.partition("=")
            pname = pname.strip()
            if not re.fullmatch(_IDENT, pname):
                raise UsseError(f"bad macro parameter {p!r}", loc)
            params.append((pname, default.strip() if _ else None))
        if name in self.macros:
            raise UsseError(f"macro {name} is already defined at {self.macros[name].loc}", loc)
        if name.startswith("."):
            raise UsseError("a macro name can't start with '.'", loc)
        self.macros[name] = _Macro(name, params, body, loc)

    def call(self, mac, args_text, loc):
        args = split_args(args_text) if args_text.strip() else []
        vals, pos = {}, 0
        for a in args:
            m = re.fullmatch(rf"({_IDENT})\s*=(?!=)\s*(.*)", a)
            if m and m.group(1) in dict(mac.params):
                vals[m.group(1)] = m.group(2)
                continue
            if pos >= len(mac.params):
                raise UsseError(f"macro {mac.name} takes {len(mac.params)} arguments, "
                                f"given {len(args)}", loc)
            vals[mac.params[pos][0]] = a
            pos += 1
        for pname, default in mac.params:
            if pname not in vals:
                if default is None:
                    raise UsseError(f"macro {mac.name}: no value for {pname}", loc)
                vals[pname] = default
        self.expansions += 1
        n = self.expansions

        def sub(m, bloc):
            if m.group(3):
                return str(n)
            pname = m.group(1) or m.group(2)
            if pname not in vals:
                raise UsseError(f"macro {mac.name} has no parameter {pname!r}", bloc)
            return vals[pname]

        lines = []
        for bloc, text in mac.body:
            here = Loc(bloc.path, bloc.line, loc)
            lines.append((here, _PARAM.sub(lambda m: sub(m, here), text)))
        self.run(lines)

    def loop(self, rest, loc, body):
        m = re.fullmatch(rf"\s*({_IDENT}(?:\s*,\s*{_IDENT})*)\s+in\s+(.+)", rest)
        if not m:
            raise UsseError(".for takes `NAME[, NAME...] in TABLE`", loc)
        names = [n.strip() for n in m.group(1).split(",")]
        rows = self.value(m.group(2), loc)
        if not isinstance(rows, tuple):
            raise UsseError(f".for: {m.group(2)!r} is not a table", loc)
        saved = {n: self.symbols[n] for n in names if n in self.symbols}
        try:
            for row in rows:
                if len(names) == 1:
                    vals = [row[0] if isinstance(row, tuple) and len(row) == 1 else row]
                elif not isinstance(row, tuple) or len(row) != len(names):
                    raise UsseError(f".for: a row of {m.group(2)} has "
                                    f"{len(row) if isinstance(row, tuple) else 1} values, "
                                    f"the loop names {len(names)}", loc)
                else:
                    vals = row
                for n, v in zip(names, vals):
                    self.symbols[n] = v
                self.run(body)
        finally:
            for n in names:
                self.symbols.pop(n, None)
            self.symbols.update(saved)

    def table(self, rest, loc, body):
        args = split_args(rest)
        if not args or not re.fullmatch(_IDENT, args[0]):
            raise UsseError(".table needs a name", loc)
        name = args[0]
        mode = args[1].lower() if len(args) > 1 else ""
        if mode not in ("", "append") or len(args) > 2:
            raise UsseError(f".table {name}: the only option is `append`", loc)
        rows = []
        for bloc, text in body:
            text = strip_comment(text).strip()
            if not text:
                continue
            text = self.interpolate(text, bloc)
            rows.append(tuple(self.number(c, bloc) for c in split_args(text)))
        if mode == "append":
            old = self.symbols.get(name)
            if not isinstance(old, tuple):
                raise UsseError(f".table {name}, append: no table {name} to append to", loc)
            rows = list(old) + rows
        self.define(name, Table(rows), loc)

    # ---- one line -----------------------------------------------------------
    def line(self, loc, line):
        m = _LABEL.match(line)
        if m:
            self.label(self.interpolate(m.group(1), loc), loc)
            line = line[m.end():].strip()
            if not line:
                return
        line = self.interpolate(line, loc)
        m = _LABEL.match(line)
        if m:                                      # a label made by %{...}
            self.label(m.group(1), loc)
            line = line[m.end():].strip()
            if not line:
                return
        m = _ASSIGN.match(line)
        if m:
            self.define(m.group(1), self.value(m.group(2), loc), loc)
            return
        parts = line.split(None, 1)
        word, rest = parts[0], parts[1] if len(parts) > 1 else ""
        if word.startswith("."):
            self.directive(word.lower(), rest, loc)
        elif word in self.macros:
            self.call(self.macros[word], rest, loc)
        else:
            self.instruction(line, loc)

    def label(self, name, loc):
        if name in self.p.labels:
            raise UsseError(f"label {name} is already defined at {self.p.label_locs[name]}", loc)
        if name in self.symbols:
            raise UsseError(f"label {name} has the name of a symbol", loc)
        self.p.labels[name] = len(self.p.items)
        self.p.label_locs[name] = loc
        self.label_at.add(len(self.p.items))
        if not name.startswith("_"):
            self.where = name

    def instruction(self, text, loc):
        try:
            pred, mnem, ops, flags = parse_instruction(text)
        except UsseError as e:
            raise e.at(loc)
        if not (mnem in BRANCHES and len(ops) == 1 and re.fullmatch(_IDENT, ops[0])):
            ops = [self.operand(op, loc) for op in ops]
        text = format_instruction(pred, mnem, ops, flags)
        if self.lowering is None:
            self.item(text, loc)
            return
        items = self.p.items
        prev_end = (bool(items) and items[-1].text == lower.END_WORD
                    and len(items) not in self.label_at)
        try:
            lines = self.lowering.lower(text, prev_end, self.where)
        except UsseError as e:
            raise e.at(loc)
        for t in lines:
            self.item(t, loc)

    def item(self, text, loc):
        """One instruction's item: a branch to a label is resolved at the end."""
        try:
            pred, mnem, ops, flags = parse_instruction(text)
        except UsseError as e:
            raise e.at(loc)
        target = None
        if mnem in BRANCHES and len(ops) == 1 and re.fullmatch(_IDENT, ops[0]):
            target = ops[0]                        # resolved once every label is known
        self.p.items.append(Item(loc, text, target=target and (pred, mnem, flags, target)))

    def operand(self, op, loc):
        """#expr becomes #value (decimal); any other operand is the ISA's."""
        if not op.startswith("#"):
            return op
        m = _SUFFIX.search(op)
        sfx = m.group(1) if m else ""
        return f"#{self.number(op[1:len(op) - len(sfx)], loc)}{sfx}"

    # ---- directives ---------------------------------------------------------
    def directive(self, word, rest, loc):
        args = split_args(rest) if rest.strip() else []

        def need(n, usage):
            if len(args) != n:
                raise UsseError(f"usage: {word} {usage}", loc)

        def name_arg(i=0):
            if not re.fullmatch(_IDENT, args[i]):
                raise UsseError(f"{word}: {args[i]!r} is not a name", loc)
            return args[i]

        if word in (".set", ".equ", ".default"):
            need(2, "NAME, EXPR")
            self.define(name_arg(), self.value(args[1], loc), loc,
                        const=word == ".equ", default=word == ".default")
        elif word == ".undef":
            need(1, "NAME")
            if name_arg() in self.constants:
                raise UsseError(f"{args[0]} is a constant (.equ); it can't change", loc)
            self.symbols.pop(args[0], None)
        elif word == ".include":
            need(1, '"FILE"')
            name = self.value(args[0], loc)
            if not isinstance(name, str):
                raise UsseError(".include takes a quoted file name", loc)
            self.run(self.read(self.find_include(name, loc), loc))
        elif word == ".isa":
            if not 1 <= len(args) <= 2 or args[0].lower() not in ISAS:
                raise UsseError("usage: .isa usse1|usse2 [, ENCODING-CORE]", loc)
            isa = ISAS[args[0].lower()]
            if self.p.isa is not None and self.p.isa != isa:
                raise UsseError(f".isa {args[0]}: the source already said usse{self.p.isa}", loc)
            self.p.isa = isa
            self.p.encoding = args[1] if len(args) > 1 else ENCODING[isa]
            self.symbols["ISA"] = isa
        elif word == ".lower":
            if not args or args[0].lower() not in lower.SOURCES:
                raise UsseError("usage: .lower usse1 [, FORM=TEXT|drop ...]", loc)
            if self.p.isa != 2:
                raise UsseError(".lower usse1: only a USSE2 program (.isa usse2, before it) "
                                "is lowered", loc)
            if self.lowering is not None:
                raise UsseError(".lower: the program is lowered already", loc)
            if self.p.items:
                raise UsseError(".lower must come before the first instruction", loc)
            self.lowering = lower.Lowering(lower.parse_gaps(args[1:], loc))
        elif word == ".core":
            need(1, "NAME")
            self.p.core = name_arg()
            self.symbols["CORE"] = self.p.core
        elif word == ".entry":
            if not 1 <= len(args) <= 2:
                raise UsseError("usage: .entry PROGRAM [, LABEL]", loc)
            prog = args[0].lower()
            if prog in PROGRAMS:
                num = PROGRAMS[prog]
            else:
                num = self.number(args[0], loc)
                if num not in PROGRAMS.values():
                    raise UsseError(f".entry: program {args[0]} is not event, pds1-pds4 or worker", loc)
            if num in self.p.entries:
                raise UsseError(f".entry: program {num} already enters at "
                                f"{self.p.entries[num]} ({self.p.entry_locs[num]})", loc)
            label = args[1] if len(args) > 1 else args[0]
            if not re.fullmatch(_IDENT, label):
                raise UsseError(f".entry: {label!r} is not a label name", loc)
            self.p.entries[num] = label
            self.p.entry_locs[num] = loc
        elif word == ".patch":
            need(2, "VALUE, rN")
            val = args[0].lower()
            if val not in PATCH_VALUES:
                raise UsseError(f".patch: {args[0]!r} is not one of "
                                + ", ".join(PATCH_VALUES), loc)
            reg = args[1]
            # a core whose working registers live in another bank (TEMP_BANK,
            # build.py: the SGX535's pa) patches them there too
            bank = self.symbols.get("TEMP_BANK", "r")
            if not (re.fullmatch(r"r\d+", reg) or
                    (isinstance(bank, str) and bank != "r" and
                     re.fullmatch(re.escape(bank) + r"\d+", reg))):
                raise UsseError(f".patch: the destination must be a temporary rN, not {reg!r}", loc)
            self.p.patches.append((len(self.p.items), val, loc))
            self.p.items.append(Item(loc, f"limm {reg}, #{PLACEHOLDER}"))
        elif word == ".feature":
            if not args:
                raise UsseError("usage: .feature NAME|EXPR [, ...]", loc)
            for a in args:
                self.p.features |= FEATURES[a] if a in FEATURES else self.number(a, loc)
        elif word == ".core_rev":
            need(1, "EXPR")
            self.p.core_rev = self.number(args[0], loc)
        elif word == ".interface":
            need(1, "EXPR")
            self.p.interface = self.number(args[0], loc)
        elif word == ".waitsite":
            need(4, 'ID, POLL, MASK, "set"|"clear"')
            until = self.value(args[3], loc)
            if until not in ("set", "clear"):
                raise UsseError('.waitsite: the last argument is "set" or "clear"', loc)
            self.p.waits.append((self.number(args[0], loc), self.number(args[1], loc),
                                 self.number(args[2], loc), until))
        elif word == ".word":
            need(2, "LO, HI")
            lo, hi = (self.number(a, loc) for a in args)
            for w in (lo, hi):
                if not 0 <= w <= 0xFFFFFFFF:
                    raise UsseError(f".word: {w:#x} is not a 32-bit word", loc)
            self.p.items.append(Item(loc, raw=(lo, hi)))
        elif word in (".error", ".warning"):
            msg = self.value(rest, loc) if rest.strip() else word[1:]
            if word == ".error":
                raise UsseError(str(msg), loc)
            self.p.warnings.append((loc, str(msg)))
        else:
            raise UsseError(f"unknown directive {word}", loc)

    # ---- the end ------------------------------------------------------------
    def finish(self):
        p = self.p
        if self.lowering is not None:
            self.lowering.check()
        for i, it in enumerate(p.items):
            if it.target:
                pred, mnem, flags, name = it.target
                if name not in p.labels:
                    raise UsseError(f"{mnem} to undefined label {name!r}", it.loc)
                tgt = p.labels[name] - (i if mnem == "br" else 0)
                it.text = format_instruction(pred, mnem, [f"#{tgt}"], flags)
        for num, label in p.entries.items():
            if label not in p.labels:
                raise UsseError(f".entry: no label {label!r}", p.entry_locs[num])
            if p.labels[label] >= len(p.items):
                raise UsseError(f".entry: label {label!r} is past the last instruction",
                                p.entry_locs[num])
        if p.isa is None:
            raise UsseError("the source has no .isa directive")
        if 0 not in p.entries:
            raise UsseError("the source has no `.entry event`: the driver needs program 0")
        if not p.items:
            raise UsseError("the source has no instructions")
        return p


def assemble(path, include_dirs=(), defines=None, prelude=()):
    """The Program in the .usasm file path."""
    return Assembler(include_dirs, defines).assemble_file(path, prelude)


def parse_define(text):
    """-D NAME[=VALUE]: the name and its value (1 when none is given)."""
    name, eq, val = text.partition("=")
    if not re.fullmatch(_IDENT, name):
        raise UsseError(f"-D {text}: {name!r} is not a name")
    if not eq:
        return name, 1
    def no_symbols(n):
        raise UsseError("a value can't name a symbol")

    try:
        return name, evaluate(val, no_symbols)
    except UsseError as e:
        raise UsseError(f"-D {text}: {e.msg}") from None
