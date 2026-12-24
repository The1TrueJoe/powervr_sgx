# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
"""Lowering: a program written in USSE1's assembly, assembled for a USSE2
core (docs/USSE-ASM.md, "Lowering").

The open microkernel's handlers are one source for every core, and they are
written in USSE1's spelling. `.lower usse1` in a USSE2 build has the front end
rewrite, line by line and before the labels are resolved, the forms USSE2
spells otherwise or lacks. The rewrite is text to text: like the rest of the
front end it knows no encodings, and what it writes is plain USSE2 assembly
for the back end (sgx2-asm). Its sources are docs/porting/cores/usse2-isa.md
("Settled on the hardware") and the words the SGX544 image ran with.

  ba LABEL [flags]     br LABEL [flags]: a relative branch, which ran on the
                       hardware; a ba to a number has no lowering.
  ldr rD, #i           ldr rP, #i; wdf; or rD, rP, #0: ldr's destination
                       counts register pairs and whether it writes the odd
                       half is unknown, so every load goes to the pair P/P+1
                       (LDR_PAIR), is waited for, then copied. The program
                       must not name either register of the pair.
  nop [end]            fa440700; nop [end]: without that word before a task's
                       end the core starts no further event task until a
                       reset. Not doubled where the word comes just before.
  mov rD, rS [mask=1]  or rD, rS, #0, the compiler's own move.
  phas ...             dropped: the event tasks that ran on the SGX544 had no
                       phase word.

idf, setl and savl have no known USSE2 form. A program that uses one names
what to write instead, `.lower usse1, idf=TEXT` (TEXT an instruction, or
`drop` for none); without that, the build stops with every use listed.
"""
import re

from .errors import UsseError

# The pair every lowered ldr loads into.
LDR_PAIR = 14
# The word a task's end needs before it (usse2-isa.md "Settled on the hardware").
END_WORD = "fa440700"
# The forms with no known USSE2 form, and what the SGX545 word is.
GAPS = {
    "idf": "the data fence (SGX545: other group op 0, the word f8200000)",
    "setl": "set the link register from a register (SGX545: flow op 3)",
    "savl": "save the link register to a register (SGX545: flow op 4)",
}
DROP = "drop"
SOURCES = ("usse1",)

_PRED = re.compile(r"^(\(!?p\d\)\s*)")
_PAIR = re.compile(rf"\br({LDR_PAIR}|{LDR_PAIR + 1})\b")


def mnemonic(body):
    """The mnemonic of an instruction body (no predicate), without modifiers."""
    return body.split(None, 1)[0].split(".", 1)[0] if body.strip() else ""


class Lowering:
    """USSE1 spellings to USSE2. gaps: form -> the text to write instead, or
    DROP."""

    def __init__(self, gaps=None):
        self.gaps = dict(gaps or {})
        self.missing = {}          # form -> {label: count}

    def lower(self, text, prev_end_word, where):
        """The USSE2 lines for one resolved USSE1 instruction line.
        prev_end_word: the line just before is END_WORD with no label between,
        so a task end needn't add it. where: the last label, for errors."""
        text = text.strip()
        if _PAIR.search(text):
            raise UsseError(f"r{LDR_PAIR} and r{LDR_PAIR + 1} are the lowered ldr's pair: "
                            f"a program lowered from USSE1 must not name them ({text!r})")
        m = _PRED.match(text)
        pred = m.group(1) if m else ""
        body = text[len(pred):]
        op = mnemonic(body)
        if op == "phas":
            return []
        if op == "ldr":
            mm = re.fullmatch(r"ldr\s+r(\d+),\s*#(\d+)", body)
            if pred or not mm:
                raise UsseError(f"no USSE2 lowering for this ldr: {text!r}")
            out = [f"ldr r{LDR_PAIR}, #{mm.group(2)}", "wdf"]
            if int(mm.group(1)) != LDR_PAIR:
                out.append(f"or r{mm.group(1)}, r{LDR_PAIR}, #0")
            return out
        if op == "nop" and re.search(r"\[[^\]]*\bend\b[^\]]*\]", body):
            return ([] if prev_end_word else [END_WORD]) + [text]
        if op == "ba":
            if not re.fullmatch(r"ba\s+[A-Za-z_]\w*(\s+\[.*\])?", body):
                raise UsseError(f"a ba to a number has no USSE2 lowering: {text!r}")
            return [pred + "br" + body[2:]]
        if op == "mov":
            mm = re.fullmatch(r"mov\s+(\w+),\s*(\w+)(\s+\[mask=1\])?", body)
            if not mm:
                raise UsseError(f"no USSE2 lowering for this mov: {text!r}")
            return [f"{pred}or {mm.group(1)}, {mm.group(2)}, #0"]
        if op in GAPS:
            how = self.gaps.get(op)
            if how is None:
                uses = self.missing.setdefault(op, {})
                uses[where] = uses.get(where, 0) + 1
                return []
            if how == DROP:
                return []
            return [pred + how]
        return [text]

    def check(self):
        """Raise for the gaps the program used without saying what to write."""
        if not self.missing:
            return
        lines = ["no USSE2 form is known for these USSE1 forms (docs/USSE-ASM.md, \"Lowering\"):"]
        for form, where in self.missing.items():
            lines.append(f"  {form}: {sum(where.values())} use(s), {GAPS[form]}")
            lines.append("    in " + ", ".join(f"{k} ({v})" for k, v in where.items()))
        lines.append("say what to write instead: .lower usse1, "
                     + ", ".join(f"{f}=TEXT|{DROP}" for f in self.missing))
        raise UsseError("\n".join(lines))


def parse_gaps(args, number_loc=None):
    """`.lower`'s FORM=TEXT arguments: {form: text or DROP}."""
    gaps = {}
    for a in args:
        form, eq, how = (x.strip() for x in a.partition("="))
        if not eq or form not in GAPS or not how:
            raise UsseError(f".lower: {a!r} is not FORM=TEXT or FORM={DROP} "
                            f"(FORM one of {', '.join(GAPS)})", number_loc)
        gaps[form] = how
    return gaps
