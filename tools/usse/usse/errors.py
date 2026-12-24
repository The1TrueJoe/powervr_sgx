# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""Errors that name the source line they come from."""


class Loc:
    """A source position: a file and line, and the macro call or loop that
    produced it, if any."""

    __slots__ = ("path", "line", "via")

    def __init__(self, path, line, via=None):
        self.path, self.line, self.via = path, line, via

    def __str__(self):
        return f"{self.path}:{self.line}"

    def trace(self):
        """This position, then each macro call that led to it."""
        out, loc = [], self
        while loc is not None:
            out.append(loc)
            loc = loc.via
        return out


class UsseError(Exception):
    """An error in a source, a file or an option. str() gives
    `file:line: message`, then `file:line: from here` for each macro call."""

    def __init__(self, msg, loc=None):
        super().__init__(msg)
        self.msg, self.loc = msg, loc

    def at(self, loc):
        """This error, placed at loc unless it has a place already."""
        if self.loc is None:
            self.loc = loc
        return self

    def __str__(self):
        if self.loc is None:
            return self.msg
        trace = self.loc.trace()
        lines = [f"{trace[0]}: error: {self.msg}"]
        lines += [f"{loc}: note: expanded from here" for loc in trace[1:]]
        return "\n".join(lines)
