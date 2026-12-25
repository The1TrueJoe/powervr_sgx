<!-- SPDX-License-Identifier: MIT -->
<!-- Copyright © 2026 Andrew Haines -->
# Naming constants, flags and fields

Every value the code writes, compares or masks has a name. Bits are named so they
can never be mistaken for, or collide with, ordinary constants: **a small set of
suffixes is reserved for bits and fields, and nothing else may end in one.**

## The stem

A register's bits take the register's name as their stem, so a flag shows which
register it belongs to:

```c
#define SGX544_CR_EVENT_STATUS                  0x012c  /* the register */
#define SGX544_CR_EVENT_STATUS_TA_FINISHED_SHIFT        13
#define SGX544_CR_EVENT_STATUS_TA_FINISHED_FLAG BIT(SGX544_CR_EVENT_STATUS_TA_FINISHED_SHIFT)
```

Bits of an in-memory word (a command field, a stream word, a shader register) take
the word's name as their stem, e.g. `EOT_R0_`.

## Reserved suffixes

| Suffix | What it is | Defined as |
|---|---|---|
| `_SHIFT` | a flag's bit number, 0-31 (0-63 for a u64) | a decimal number |
| `_FLAG` | a one-bit mask | `BIT(<stem>_SHIFT)` only |
| `_MASK` | a multi-bit field, in place (not shifted down) | `GENMASK(hi, lo)` only |
| `_VAL_<NAME>` | one value of a field, unshifted | a number |
| `_RAW_<ROLE>` | a whole word whose bits are not yet understood | a hex number, with a comment saying what is known |

- **Ordinary constants never end in a reserved suffix,** and never use `_VAL_` or `_RAW_`
  in their name. Ordinary constants are register offsets, sizes, counts, timeouts and
  addresses. They carry their unit instead: `_BYTES`, `_PAGES`, `_TILES`, `_PX`, `_US`,
  `_MS`, `_WORDS`.
- **Don't use other suffixes for bits:** not `_EN`, `_BIT`, `_ON` or `_ENABLE`. A flag that
  enables something is `<stem>_<THING>_ENABLE_FLAG`.
- **Unknown registers are named by offset:** `SGX544_CR_0A74`, as today. Unknown bits are
  `<stem>_B<n>_SHIFT` and `<stem>_B<n>_FLAG`, renamed once their meaning is found.

## Using them

```c
v |= SGX544_CR_EVENT_STATUS_TA_FINISHED_FLAG;                   /* set */
if (v & SGX544_CR_EVENT_STATUS_TA_FINISHED_FLAG)                /* test */
v |= FIELD_PREP(EOT_R0_CHAN_MASK, EOT_R0_CHAN_VAL_RGBA);        /* write a field */
chan = FIELD_GET(EOT_R0_CHAN_MASK, r0);                         /* read a field */
```

- **Never write a bit inline:** no `BIT(13)`, `1 << 13` or `0x2000` in code. No `<<` or
  `>>` by a bare number either: shifts go through `FIELD_PREP`/`FIELD_GET` or a `_SHIFT`.
- **A flag or field is only ORed into its own stem's word:** a `SGX544_CR_A_..._FLAG` is never
  written to `SGX544_CR_B`. When two registers share a layout, give the layout its own stem
  and say in a comment which registers use it.
- **A whole word is built from its flags and fields** wherever they're known. A `_RAW_` word
  is a to-do, not a resting place.
- **Core ids are named:** `PVRSGX_CORE_SGX530`, `PVRSGX_CORE_SGX544`, `PVRSGX_CORE_SGX545`.
  Never `core == 544`.

## Userspace

Userspace code (the blit, Mesa) may lack `<linux/bits.h>` and `<linux/bitfield.h>`. It
uses the same names, plus the local helpers `BIT()`, `GENMASK()`, `FIELD_PREP()` and
`FIELD_GET()`, defined in one shared header if not already present. It doesn't write the
shifts out by hand.

## Comments

Register numbers and raw values inside comments stay as they are. They're how a reader
matches the code to the docs.
