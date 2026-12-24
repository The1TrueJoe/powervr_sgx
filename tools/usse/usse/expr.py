# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""Expressions in .usasm sources (docs/USSE-ASM.md, "Expressions").

Integers only, with C's operators and precedence. `/` and `%` round toward
negative infinity, as Python's `//` and `%` do. A name is a symbol, a table
or a table row; `len`, `min`, `max`, `defined` and `range` are built in.
"""
import re

from .errors import UsseError

_TOKEN = re.compile(r"""
    (?P<ws>\s+)
  | (?P<num>0[xX][0-9a-fA-F_]+|0[bB][01_]+|[0-9][0-9_]*)
  | (?P<str>"(?:[^"\\]|\\.)*")
  | (?P<name>[A-Za-z_][A-Za-z0-9_]*)
  | (?P<op><<|>>|<=|>=|==|!=|&&|\|\||[-+*/%&|^~!<>?:()\[\],])
""", re.X)

# binary operators, lowest precedence first
_LEVELS = [("||",), ("&&",), ("|",), ("^",), ("&",), ("==", "!="),
           ("<", "<=", ">", ">="), ("<<", ">>"), ("+", "-"), ("*", "/", "%")]


class Table(tuple):
    """A .table: a tuple of rows, each a tuple of integers."""


def tokenize(text):
    out, pos = [], 0
    while pos < len(text):
        m = _TOKEN.match(text, pos)
        if not m:
            raise UsseError(f"unexpected {text[pos]!r} in expression {text!r}")
        pos = m.end()
        kind = m.lastgroup
        if kind == "ws":
            continue
        val = m.group(kind)
        if kind == "num":
            val = int(val.replace("_", ""), 0)
        elif kind == "str":
            val = bytes(val[1:-1], "utf-8").decode("unicode_escape")
        out.append((kind, val))
    return out


class _Parser:
    def __init__(self, text, lookup):
        self.text = text
        self.toks = tokenize(text)
        self.i = 0
        self.lookup = lookup
        self.skipping = 0

    def peek(self):
        return self.toks[self.i] if self.i < len(self.toks) else (None, None)

    def take(self, op=None):
        kind, val = self.peek()
        if op is not None and not (kind == "op" and val == op):
            got = val if kind else "the end"
            raise UsseError(f"expected {op!r}, found {got!r} in {self.text!r}")
        self.i += 1
        return kind, val

    def parse(self):
        v = self.ternary()
        if self.i != len(self.toks):
            raise UsseError(f"unexpected {self.peek()[1]!r} in {self.text!r}")
        return v

    def ternary(self):
        c = self.binary(0)
        if self.peek() == ("op", "?"):
            self.take()
            if self.skipping or _int(c, self.text):
                v = self.ternary()
                self.take(":")
                self._skip(self.ternary)
            else:
                self._skip(self.ternary)
                self.take(":")
                v = self.ternary()
            return v
        return c

    def binary(self, level):
        if level == len(_LEVELS):
            return self.unary()
        v = self.binary(level + 1)
        while self.peek()[0] == "op" and self.peek()[1] in _LEVELS[level]:
            op = self.take()[1]
            if op == "&&" and not self.skipping and not _int(v, self.text):
                self._skip(lambda: self.binary(level + 1))
                v = 0
                continue
            if op == "||" and not self.skipping and _int(v, self.text):
                self._skip(lambda: self.binary(level + 1))
                v = 1
                continue
            w = self.binary(level + 1)
            v = 0 if self.skipping else _binop(op, v, w, self.text)
        return v

    def _skip(self, parse):
        """Parse an operand for its syntax only, as &&, || and ?: short-circuit:
        `defined(X) && X > 1` must not look X up when X is undefined."""
        self.skipping += 1
        try:
            parse()
        finally:
            self.skipping -= 1

    def unary(self):
        kind, val = self.peek()
        if kind == "op" and val in ("-", "+", "~", "!"):
            self.take()
            v = self.unary()
            if self.skipping:
                return 0
            v = _int(v, self.text)
            return {"-": -v, "+": v, "~": ~v, "!": int(not v)}[val]
        return self.postfix()

    def postfix(self):
        v = self.primary()
        while self.peek() == ("op", "["):
            self.take()
            idx = self.ternary()
            self.take("]")
            if self.skipping:
                v = 0
                continue
            idx = _int(idx, self.text)
            if not isinstance(v, tuple):
                raise UsseError(f"{self.text!r}: only a table or a row takes [index]")
            if not -len(v) <= idx < len(v):
                raise UsseError(f"{self.text!r}: index {idx} outside 0..{len(v) - 1}")
            v = v[idx]
        return v

    def primary(self):
        kind, val = self.take()
        if kind == "num" or kind == "str":
            return val
        if kind == "op" and val == "(":
            v = self.ternary()
            self.take(")")
            return v
        if kind == "name":
            if self.peek() == ("op", "("):
                return self.call(val)
            return 0 if self.skipping else self.lookup(val)
        raise UsseError(f"unexpected {val!r} in {self.text!r}" if kind else
                        f"{self.text!r} ends too soon")

    def call(self, fn):
        self.take("(")
        if fn == "defined":
            kind, name = self.take()
            if kind != "name":
                raise UsseError(f"defined() takes a name, in {self.text!r}")
            self.take(")")
            try:
                self.lookup(name)
                return 1
            except UsseError:
                return 0
        args = []
        if self.peek() != ("op", ")"):
            args.append(self.ternary())
            while self.peek() == ("op", ","):
                self.take()
                args.append(self.ternary())
        self.take(")")
        return 0 if self.skipping else _call(fn, args, self.text)


def _int(v, text):
    if isinstance(v, bool):
        return int(v)
    if not isinstance(v, int):
        raise UsseError(f"{text!r}: a table or string where a number belongs")
    return v


def _binop(op, a, b, text):
    if op in ("==", "!=") and isinstance(a, str) and isinstance(b, str):
        return int((a == b) == (op == "=="))
    a, b = _int(a, text), _int(b, text)
    if op in ("/", "%") and b == 0:
        raise UsseError(f"division by zero in {text!r}")
    return {
        "||": lambda: int(bool(a or b)), "&&": lambda: int(bool(a and b)),
        "|": lambda: a | b, "^": lambda: a ^ b, "&": lambda: a & b,
        "==": lambda: int(a == b), "!=": lambda: int(a != b),
        "<": lambda: int(a < b), "<=": lambda: int(a <= b),
        ">": lambda: int(a > b), ">=": lambda: int(a >= b),
        "<<": lambda: a << b, ">>": lambda: a >> b,
        "+": lambda: a + b, "-": lambda: a - b, "*": lambda: a * b,
        "/": lambda: a // b, "%": lambda: a % b,
    }[op]()


def _call(fn, args, text):
    if fn == "len":
        if len(args) != 1 or not isinstance(args[0], tuple):
            raise UsseError(f"len() takes one table or row, in {text!r}")
        return len(args[0])
    if fn in ("min", "max"):
        f = min if fn == "min" else max
        if len(args) == 2 and isinstance(args[0], tuple):
            col = _int(args[1], text)
            rows = args[0]
            if not rows:
                raise UsseError(f"{fn}() of an empty table, in {text!r}")
            return f(_int(r[col], text) for r in rows)
        if args and not any(isinstance(a, tuple) for a in args):
            return f(_int(a, text) for a in args)
        raise UsseError(f"{fn}() takes numbers or (table, column), in {text!r}")
    if fn == "range":
        ints = [_int(a, text) for a in args]
        if not 1 <= len(ints) <= 3 or (len(ints) == 3 and ints[2] == 0):
            raise UsseError(f"range() takes 1 to 3 numbers and a nonzero step, in {text!r}")
        return Table((i,) for i in range(*ints))
    if fn == "abs" and len(args) == 1:
        return abs(_int(args[0], text))
    raise UsseError(f"unknown function {fn}() in {text!r}")


def evaluate(text, lookup):
    """The value of expression text; lookup(name) gives a symbol's value or
    raises UsseError."""
    return _Parser(text, lookup).parse()


def evaluate_int(text, lookup):
    return _int(evaluate(text, lookup), text)


def split_args(text):
    """Split a directive's or an instruction's operands at the commas outside
    brackets and quotes."""
    out, depth, cur, quote = [], 0, [], False
    i = 0
    while i < len(text):
        c = text[i]
        if quote:
            cur.append(c)
            if c == "\\" and i + 1 < len(text):
                cur.append(text[i + 1])
                i += 1
            elif c == '"':
                quote = False
        elif c == '"':
            quote = True
            cur.append(c)
        elif c in "([{":
            depth += 1
            cur.append(c)
        elif c in ")]}":
            depth -= 1
            cur.append(c)
        elif c == "," and depth == 0:
            out.append("".join(cur).strip())
            cur = []
        else:
            cur.append(c)
        i += 1
    tail = "".join(cur).strip()
    if tail or out:
        out.append(tail)
    return out
