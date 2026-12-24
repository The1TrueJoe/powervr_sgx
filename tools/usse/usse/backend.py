# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""The ISA back ends: the encoders and decoders generated from the ISA
descriptions, as host tools. USSE1 is sgx-asm and sgx-disasm, from
mesa/src/sgx/isa/sgx.xml; USSE2 is sgx2-asm and sgx2-disasm, from sgx2.xml.
`sh ukernel/sgx-asm.sh DIR` builds all four without a Mesa build.

A tool is found by its own variable (SGX_ASM, SGX_DISASM, SGX2_ASM,
SGX2_DISASM), then beside any tool another of those variables names, then
on PATH.
"""
import os
import re
import shutil
import struct
import subprocess

from .errors import UsseError

TOOLS = {
    (1, "asm"): ("sgx-asm", "SGX_ASM"),
    (1, "disasm"): ("sgx-disasm", "SGX_DISASM"),
    (2, "asm"): ("sgx2-asm", "SGX2_ASM"),
    (2, "disasm"): ("sgx2-disasm", "SGX2_DISASM"),
}
HINT = "build the tools with `sh ukernel/sgx-asm.sh DIR`, then set SGX_ASM=DIR/sgx-asm"


def find_tool(isa, kind, path=None):
    """The path of the back end's assembler (kind "asm") or disassembler."""
    if path:
        return path
    name, var = TOOLS[(isa, kind)]
    if os.environ.get(var):
        return os.environ[var]
    for _, other in TOOLS.values():
        d = os.environ.get(other)
        if d:
            sib = os.path.join(os.path.dirname(d), name)
            if os.path.exists(sib):
                return sib
    found = shutil.which(name)
    if found:
        return found
    raise UsseError(f"{name} not found: {HINT}")


def _run(cmd, data):
    try:
        return subprocess.run(cmd, input=data, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, check=False)
    except OSError as e:
        raise UsseError(f"cannot run {cmd[0]}: {e.strerror}") from None


def encode(program, tool=None):
    """The program's instructions as (lo, hi) words. An error from the
    encoder names the .usasm line the instruction came from."""
    tool = find_tool(program.isa, "asm", tool)
    texts = [(i, it) for i, it in enumerate(program.items) if it.raw is None]
    src = "".join(it.text + "\n" for _, it in texts)
    proc = _run([tool, "-b", "-c", program.encoding], src.encode())
    if proc.returncode != 0:
        msgs = []
        for line in proc.stderr.decode(errors="replace").splitlines():
            m = re.match(r"<stdin>:(\d+): (.*)$", line)
            if m and 0 < int(m.group(1)) <= len(texts):
                it = texts[int(m.group(1)) - 1][1]
                msgs.append(str(UsseError(m.group(2), it.loc)))
            else:
                msgs.append(line)
        raise UsseError("\n".join(msgs) or f"{tool} failed ({proc.returncode})")
    blob = proc.stdout
    if len(blob) != 8 * len(texts):
        raise UsseError(f"{tool} wrote {len(blob)} bytes for {len(texts)} instructions")
    enc = iter(struct.unpack_from("<II", blob, 8 * k) for k in range(len(texts)))
    return [it.raw if it.raw is not None else next(enc) for it in program.items]


def disassemble(words, isa, encoding, tool=None):
    """The text of each (lo, hi) word, as the ISA's disassembler prints it."""
    tool = find_tool(isa, "disasm", tool)
    blob = b"".join(struct.pack("<II", lo, hi) for lo, hi in words)
    proc = _run([tool, "-c", encoding], blob)
    out = proc.stdout.decode(errors="replace").splitlines()
    if len(out) != len(words):
        raise UsseError(f"{tool} printed {len(out)} lines for {len(words)} words: "
                        + proc.stderr.decode(errors="replace").strip())
    return out


def image(words):
    """Little-endian bytes, the low word of each instruction first."""
    return b"".join(struct.pack("<II", lo, hi) for lo, hi in words)


def words(data):
    if len(data) % 8:
        raise UsseError(f"{len(data)} bytes is not a whole number of instructions")
    return [struct.unpack_from("<II", data, o) for o in range(0, len(data), 8)]
