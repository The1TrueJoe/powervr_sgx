# tools/usse2/usse2dis: a research disassembler for USSE2

`usse2dis` decodes USSE2 machine code, the shader instruction set of the
SGX544, into readable text. It is a research tool for working out and checking
the instruction encoding. The driver doesn't use it.

The driver's own assembler, encoder and disassembler (`sgx2-asm`,
`sgx2-disasm`) are generated from one table, `mesa/src/sgx/isa/sgx2.xml`. That
table must be exact, because the compiler encodes from it. `usse2dis` keeps a
second, independent table, `usse2.def`, for the questions that table isn't
meant to answer:

- **How sure are we?** Every field in `usse2.def` carries a status: `c`
  confirmed on hardware, `p` probable, `g` guessed, or `m` taken from the Mesa
  table. The status follows the evidence in
  `docs/porting/cores/usse2-isa.md`.
- **What don't we know yet?** `--stats` and `--by-mnemonic` run over a large
  set of words and report the words no form matched, and the raw bit groups
  that vary under each instruction class. That list is the set of encoding
  questions still open.
- **Do the two tables agree?** `--scan-mesa` compares `usse2.def` with
  `sgx2.xml` in both directions (see below).

## Layout

| Path | What it is |
|---|---|
| `usse2.def` | The instruction table: forms, fixed bits, fields, bank and predicate tables, and a status per field. The format is described at the top of the file. |
| `usse2dis/` | The Rust crate (`cargo build --release`). |
| `tests/known.txt` | Words with their expected disassembly. The words come from our own assembler (`sgx2-asm`), or are built from the field definitions. |

## Running it

```sh
cd usse2dis
cargo build --release
target/release/usse2dis [--stats] [--by-mnemonic] [--defs FILE] [FILE...]
```

The input is lines of `IDX LOW HIGH`, with the 64-bit word as two 32-bit hex
halves, low word first. Other text on a line is ignored. With no FILE it reads
standard input. It prints one line per word: the mnemonic and its operands.
A probable value is followed by `~` and a guessed one by `?`, for example
`nop end=1, nosched=0~`. Bits no field covers are listed after the
operands.

## Keeping the two tables in step

```text
target/release/usse2dis --scan-mesa ../../../../mesa/src/sgx/isa/sgx2.xml \
    --disasm PATH/TO/sgx2-disasm [--scan-mesa-json]
```

The scan builds sample words for every form in each table: fixed bits, each
field at zero and at its maximum, and the named values. It decodes them with
the other side and reports:

- forms one side doesn't know at all;
- forms the two sides name differently;
- fields or values one side is missing.

A field only `usse2dis` knows may be a hardware finding the Mesa table hasn't
taken up yet. Its status shows whether it is confirmed.

`tools/usse2/check-usse2dis.py` runs both disassemblers over the golden test
words and fails on any mnemonic disagreement.

## Tests

```sh
cd usse2dis && cargo test
```
