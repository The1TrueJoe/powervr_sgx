# USSE assembly sources (`.usasm`)

USSE is the programmable shader engine in PowerVR SGX cores. Besides shaders,
it runs the microkernel: the firmware that takes the driver's commands and
drives the rest of the core. A `.usasm` file is the source of such a program:
today the open microkernel (`ukernel/ukernel.usasm`), later any program that
ships as a `.usse` file (`docs/USSE-FORMAT.md`). The `usse` command in
`tools/usse` assembles it, with a core's configuration, into the `.usse` file
the driver loads.

New here? Start with the [quick start](#quick-start).

The language has two layers:

- **The instructions** are the ISA's own assembly, exactly as `sgx-asm`
  (USSE1) and `sgx2-asm` (USSE2) read it (`docs/ISA.md`). The front end does
  not parse mnemonics or operands. It evaluates `#expr` immediates, resolves
  branch labels, and hands each line to the back end, which encodes it with
  the encoder generated from the ISA description. There is no hand-written
  encoder.
- **The assembler language** around them: includes, symbols, expressions,
  tables, macros, conditionals and loops, labels, and the directives that fill
  the `.usse` header.

## Quick start

Install the command. It is pure Python with no dependencies:

```
pip install ./tools/usse
```

Build the encoder tools once. They are generated from the ISA descriptions
and need python3 with mako and a C compiler, but no Mesa build:

```
sh ukernel/sgx-asm.sh ~/sgx-tools
export SGX_ASM=~/sgx-tools/sgx-asm
```

A whole program: each time the event task runs, it adds 1 to a word of the
control block the driver hands it, then ends.

```usasm
; hello.usasm
        .isa usse1                       ; the instruction set: USSE1
        .entry event                     ; program 0 (the event task) starts at `event`

        COUNT = 0x30                     ; the word, in dwords from the block's start

event:
        .patch ta3dctl, r17              ; r17 = the control block, filled in at load
        ld.a.d r1, r17, #COUNT [moe]     ; load the word
        wdf                              ; wait for the load
        imae r1, r1, #1, #1 [t2=u32]     ; r1 = r1 * 1 + 1
        st.a.d r17, #COUNT, r1 [moe]     ; store it back
        idf                              ; flush the store to memory
        wdf                              ; and wait for it
        nop [end]                        ; end the task
```

Assemble it, then read it back:

```
usse asm hello.usasm             # writes hello.usse
usse info hello.usse             # the header, checked as the driver checks it
usse disasm hello.usse           # a listing that `usse asm` reads back
usse verify hello.usse           # decode every word and round-trip the image
```

`usse asm --syntax-only --text - hello.usasm` checks a source and prints the
instructions it resolves to without the encoder tools. The open microkernel
builds the same way, with a core's configuration read first:

```
usse asm ukernel/ukernel.usasm -c sgx545 -o sgx545.usse
usse golden                      # rebuild every core, check the golden hashes
```

The rest of this page is the reference. The instructions themselves are in
`docs/ISA.md`.

## How it assembles

```
cores/<core>/core.usasm  ─┐
ukernel.usasm (includes)  ├─> front end ─> one line of USSE text per instruction
-D NAME=VALUE             ┘       │                     │
                                  │                     v
                                  │        back end: sgx-asm / sgx2-asm -b
                                  v                     │
                            .usse header  <─────────────┘ instruction words
```

1. The core configuration is read first, as if included at the top of the
   program, so every symbol it sets is visible to the program.
2. Then the program file, with its includes, top to bottom. Macros expand and
   loops unroll as they are met. Each instruction line becomes one item.
3. At the end every `ba`/`br` label is resolved and the header directives are
   checked. A lowered program (`.lower`, below) is rewritten line by line in
   step 2, before this, so its branches resolve to the lines it emits.
4. The back end assembles the text with the encoder of the core named by
   `.isa` and returns the words. An encoder error points back at the `.usasm`
   line, through every macro expansion that produced it.

## The `usse` command

`tools/usse` is a pure-Python package (`pip install ./tools/usse`, or
`PYTHONPATH=tools/usse python3 -m usse`). `usse COMMAND --help` lists every
option.

```
usse asm SRC [-c CORE] [-p FILE]... [-I DIR]... [-D NAME[=VALUE]]...
         [-o OUT.usse] [--image OUT.img] [--text FILE|-] [--syntax-only]
         [--build-id TEXT] [--features N]
usse disasm FILE [--isa usse1|usse2] [--encoding CORE] [--raw] [-o OUT]
usse info FILE... [--core CORE] [--strict] [--json] [--hexdump]
usse verify FILE... [--core CORE] [--header-only]
usse diff A B [--words] [-U N]
usse emu FILE [--program PROG] [--reg OFF=VALUE]... | usse emu --check
usse golden [CORE...] [--write] [--ref BIN]
usse fmt SRC... [--check | --diff]
usse lint SRC [-c CORE] [-D ...] [--strict]
```

- `asm -c CORE` reads `cores/CORE/core.usasm` beside the source first, so
  `usse asm ukernel/ukernel.usasm -c sgx530` builds the SGX530's image.
  `-p FILE` reads any other file first. `--syntax-only` reads and checks the
  source without the ISA tools, and `--text -` prints the resolved
  instructions.
- `disasm` prints a listing that `asm` assembles back to the same words:
  entries and branch targets get labels, and patch sites become `.patch`.
- `info` checks a header as the driver does. `verify` adds the strict
  checks, then decodes every word and assembles the listing back, comparing
  the bytes.
- `emu` runs one task in the emulator (`tools/ukernel/emu.py`) and prints
  its register traffic. `emu --check` runs the microkernel's emulator tests.
  `golden` rebuilds each core and checks its hash. Both run inside a checkout.
- `fmt` lays out sources: labels at column 0, code indented at least eight
  columns, spacing squeezed, comments left at their columns.
  `lint` assembles a source and reports labels nothing branches to, tabs and
  trailing whitespace.

The exit status is 0 on success and 1 on any error or failed check. CI runs
the unit tests, `usse golden` and `usse verify` on every pull request.

## Lines

```
label:  mnemonic operands [flags]   ; comment
```

- `;` starts a comment, outside a quoted string. There are no block comments.
- A line holds at most one label, one instruction, one directive, one macro
  call or one assignment. A label may share the line with any of them.
- Case matters for names and mnemonics. Directives are case-insensitive.
- Leading whitespace does not matter. By convention instructions and
  directives are indented eight columns and labels are not.
- A predicate in parentheses comes before the mnemonic: `(p0) ba done`.
- Instruction flags in square brackets come last, after whitespace:
  `ld.a.d r1, r17, #4 [moe]`.

## Names

A name matches `[A-Za-z_][A-Za-z0-9_]*`. Symbols, labels and macros share one
namespace for symbols and labels (a symbol may not take a label's name, nor a
label a symbol's). Macros have their own. Names starting with `_` are the
sources' private names by convention.

## Symbols

```
NAME = expr                 ; set (or change) a symbol
        .set NAME, expr     ; the same
        .equ NAME, expr     ; a constant: setting it again to another value is an error
        .default NAME, expr ; set only if NAME has no value yet
        .undef NAME         ; forget NAME; using it afterwards is an error
```

A symbol's value is an integer, a string or a table. `-D NAME[=VALUE]` on the
command line sets a symbol before the first line (VALUE defaults to 1), so a
`.default` in the source is the value when the build does not choose one. The
microkernel's build options work this way (`ukernel/options.usasm`).

`.undef` is how a core says it lacks a register: a source that names an
undefined symbol fails to assemble with the line that names it.

`.core NAME` sets the symbol `CORE` to the name, as a string, so a source can
test `.if CORE == "sgx530"`. Prefer testing a property the core sets (such as
`MULTI_MEM_CONTEXTS`) over testing the core's name.

`.isa` sets the symbol `ISA` to the instruction set's number, 1 or 2, so a
source can keep a sequence to one set (`.if ISA == 2`), and a core file that
includes another core's can say its own set first (`.if !defined(ISA)` around
the included file's `.isa`).

## Lowering

A USSE2 core can run a program written in USSE1's assembly: `.lower usse1`
after `.isa usse2` and before the first instruction has the front end rewrite
each instruction line, after its immediates are evaluated and before the labels
are resolved, into the USSE2 lines below (`tools/usse/usse/lower.py`). The
microkernel's handlers are one source for every core, written in USSE1's
spelling; the SGX544's core file lowers them. Like the rest of the front end,
the rewrite is text to text and knows no encodings. The rules come from what
ran on the SGX544MP2 ([usse2-isa.md](porting/cores/usse2-isa.md), "Settled on
the hardware").

| USSE1 | USSE2 | why |
|---|---|---|
| `ba LABEL [flags]` | `br LABEL [flags]` | the relative branch is the one that ran. A `ba` to a number has no lowering and is an error. |
| `ldr rD, #i` | `ldr r14, #i`, `wdf`, `or rD, r14, #0` | `ldr`'s destination counts register pairs, and whether it writes the odd half is unknown, so every load goes to the pair r14/r15, is waited for and copied. A lowered program must not name r14 or r15. A predicated `ldr` is an error. |
| `nop [end]` | `fa440700`, `nop [end]` | without that word before it, a task's end leaves the core starting no further event task until a reset. Not doubled when the word is the line just before, with no label between. |
| `mov rD, rS [mask=1]` | `or rD, rS, #0` | the compiler's own move. |
| `phas ...` | (dropped) | the SGX544's event tasks ran without a phase word. |
| `idf`, `setl`, `savl` | what `.lower` names | no USSE2 form is known. |

The forms with no known USSE2 form are written as the program says:
`.lower usse1, idf=TEXT` writes TEXT (one instruction, with no comma in it) for
every `idf`, and `idf=drop` writes nothing. A program that uses one without
saying stops the build, which lists every use by the label it follows:

```
error: no USSE2 form is known for these USSE1 forms (docs/USSE-ASM.md, "Lowering"):
  idf: 89 use(s), the data fence (SGX545: other group op 0, the word f8200000)
    in worker (1), init (2), init_set (1), ...
say what to write instead: .lower usse1, idf=TEXT|drop
```

The SGX544 writes `idf` as `f8200000`, the SGX545's own word, which
`sgx2.xml` decodes as a one-word instruction of that name; the hardware runs
it ([usse2-isa.md](porting/cores/usse2-isa.md)). Its handlers use no `setl`
or `savl` (`SAVE_LINK`).

## Expressions

Integers of any size, strings in double quotes, and tables. Numbers are
decimal, `0x` hexadecimal or `0b` binary, with `_` allowed between digits.

| Precedence (high to low) | Operators |
|---|---|
| unary | `-` `+` `~` `!` |
| multiplicative | `*` `/` `%` |
| additive | `+` `-` |
| shift | `<<` `>>` |
| relational | `<` `<=` `>` `>=` |
| equality | `==` `!=` |
| bitwise | `&`, then `^`, then `\|` |
| logical | `&&`, then `\|\|` |
| conditional | `a ? b : c` |

C's operators and precedence, with two differences: `/` and `%` round toward
negative infinity (as Python's `//` and `%` do), and the comparisons and
logical operators give 0 or 1. `&&`, `||` and `?:` evaluate only the operand
they need, so `defined(X) && X > 2` and `MULTI ? BASE1 : BASE0` work when the
unneeded name is undefined. `==` and `!=` also compare two strings.

Built-in functions:

| Function | Value |
|---|---|
| `defined(NAME)` | 1 if NAME has a value, else 0 |
| `len(t)` | the rows of table `t`, or the values of a row |
| `min(a, b, ...)`, `max(a, b, ...)` | the smallest or largest number |
| `min(t, col)`, `max(t, col)` | the smallest or largest value in column `col` of `t` |
| `range(n)`, `range(a, b[, step])` | a table of one-value rows, as Python's `range` |
| `abs(n)` | the absolute value |

`t[i]` is row `i` of a table and `row[j]` is a value of a row; both count from
0 and an index outside the table is an error.

### Immediates

An operand that starts with `#` is an expression: `#WAIT_BOUND ? WAIT_BOUND : 0xffff`
or `#(CR_EVENT_STATUS)/4`. The front end replaces it with its decimal value.
A trailing ISA suffix (`.f16`, `.c10`, `.lo`, `.hi`, `.l0` to `.l3`) stays on
the value. Every other operand (registers, predicates, special operands) goes
to the back end unchanged.

### Interpolation

`%{expr}` anywhere in a line is replaced by the expression's decimal value
before the line is read. It is how a macro builds unique labels and register
names:

```
_wait%{_wl}:            ; _wait3: when _wl is 3
        mov r%{BASE + 1}, r2
```

## Labels and branches

`name:` at the start of a line marks the next instruction. A `ba` or `br`
whose only operand is a name branches to that label: the front end turns `ba`
into the label's absolute instruction index and `br` into the distance from
the branch, both in instructions, once every label is known. A label may be
used before it is defined. A `ba`/`br` with a `#` operand is left as written.

Labels go into the build manifest, so the host tools and the emulator can
name addresses.

## Includes

```
        .include "file.usasm"
```

The named file is read in place of the line. A relative name is looked up
next to the including file first, then in each `-I` directory, in order.
Includes nest up to 64 deep, counting macro expansions and loop bodies.

## Conditionals

```
        .if expr
        .elif expr
        .else
        .endif

        .ifdef NAME
        .ifndef NAME
```

Only the arm taken is read: lines in the others may name undefined symbols or
macros. `.elif` and `.else` belong to the innermost open `.if`, `.ifdef` or
`.ifndef`.

## Tables

```
        .table NAME [, append]
        reg, word[, flag]
        ...
        .endtable
```

Each nonblank line is a row of comma-separated expressions. `append` adds the
rows to the end of an existing table, which is how a core extends its base's
table. A table is a symbol: `.set`, `.undef` and `defined()` work on it.

The microkernel's register tables (`T3_CMD`, `TA_RT` and so on) are tables:
each row is a register's byte offset, the structure word it loads from and,
for some, a flag.

## Loops

```
        .for NAME in TABLE              ; NAME is each row's single value,
        ...                             ;   or the whole row when it has several
        .endfor

        .for A, B[, C...] in TABLE      ; each row must have that many values
        ...
        .endfor

        .rept COUNT
        ...
        .endr
```

The loop names are set for the body only. A name that was defined before the
loop gets its old value back afterwards. `range()` makes a table to count
with: `.for i in range(4)`.

## Macros

```
        .macro NAME [PARAM[=DEFAULT], ...]
        ...
        .endm

        NAME arg, arg, PARAM=arg
```

In the body, `\PARAM` and `\{PARAM}` are replaced by the argument's text, and
`\@` by a number unique to this expansion. Use `\{PARAM}` when a name
character follows: `\{tag}_spin:`. Arguments are text, split at commas that
are not inside brackets or quotes; a parameter used in an expression is
evaluated where it lands, so wrap it in parentheses when it may be an
expression: `#(\poll)/4`.

Arguments are positional, then `PARAM=value` by name. A parameter with a
default may be left out. A macro is defined once; redefining one is an error.
A macro call is a line whose first word is the macro's name, so a macro may
not have an instruction's name.

Errors inside an expansion print the body line, then a "expanded from here"
note for each call, innermost first.

## Header directives

These fill the `.usse` header and tables (`docs/USSE-FORMAT.md`). Each may
appear anywhere in the sources: in a core file, the program, or a macro.

| Directive | Meaning |
|---|---|
| `.isa usse1\|usse2 [, CORE]` | The instruction set (header `isa`). The optional core names the encoder to use; the default is `sgx545` for USSE1 and `sgx544` for USSE2. Saying a different set twice is an error. Required. |
| `.core NAME` | The core this build is for. Sets `CORE`. |
| `.lower usse1 [, FORM=TEXT\|drop ...]` | Lowers a USSE1-spelled program for a USSE2 core (Lowering, above). After `.isa usse2`, before the first instruction, once. |
| `.entry PROGRAM [, LABEL]` | The program (`event`, `pds1` to `pds4`, `worker`, or 0 to 5) starts at LABEL, by default the label of the program's own name. `.entry event` is required. `worker` (5) is the task the SGX544's event task emits. |
| `.patch VALUE, rN` | Emits `limm rN, #0xdbeef`, the placeholder the driver patches with VALUE at load: `ta3dctl`, `hostctl`, `ccbctl`, `ccb`, `misc`, `pdtable` or `emitpds` (the SGX544's emitted PDS program's address >> 4). |
| `.feature NAME\|expr [, ...]` | ORs bits into the header's features word: `CLEANUP_V2`, `SECURE`, `DONE_SEQ`, `SINGLE_CONTEXT`, `VIS_RESULTS`, `SGX530_ZLS`, `DCU_INVAL`, `RENDER_3D`, `HOST_TA_EVENTS`, `XR_RELEASE_BY_HOST`, `HOST_EVENTS`, `XFER_BANK_ALL`, or a number. |
| `.interface expr` | The host interface version (header `interface`). |
| `.core_rev expr` | The core revision the image needs, or 0 for any (header `core_rev`). |
| `.waitsite ID, POLL, MASK, "set"\|"clear"` | Records a bounded wait for the manifest: the register it polls, the bits, and whether it waits for them to set or clear. |
| `.word LO, HI` | One instruction given as its two 32-bit words, for an encoding the ISA description lacks. Avoid it. |
| `.error "text"`, `.warning "text"` | Stop with an error, or print a warning, at this line. |

## Errors

Every error names the file and line, then a note for each include or macro
expansion that led there:

```
ukernel/macros.usasm:88: error: undefined symbol 'WAIT_BOUND'
ukernel/src/ta.usasm:41: note: expanded from here
```

An error from the encoder (an operand the instruction does not take, a
register out of range) comes back the same way, at the line that produced
the instruction.

## The microkernel's sources

| File | Contents |
|---|---|
| `ukernel/ukernel.usasm` | The program: the design notes, then the includes below in order. |
| `ukernel/options.usasm` | The build options, each a `.default` that `-D` overrides. |
| `ukernel/defs.usasm` | Core-independent words, and what follows from the core's values. |
| `ukernel/macros.usasm` | The building blocks: waits, invalidates, register tables, the PD switch. |
| `ukernel/src/*.usasm` | The handlers: event dispatch, init, kick, OOM, TA, TA finished, 3D, render end, transfer, and the SGX544's render form of the 3D kick (`render3d.usasm`, two macros). |
| `ukernel/cores/<core>/core.usasm` | One core's registers, values and tables. A core may include another's and change what differs, as the SGX530 and the SGX544 do with the SGX545's. |

`ukernel/build.py` assembles `ukernel.usasm` with each core's `core.usasm`
and writes the `.usse` file and its manifest. The `UK_*` environment
variables it reads map to `-D` options (`ukernel/README.md`).
