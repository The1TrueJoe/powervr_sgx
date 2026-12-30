# The .usse firmware format

**Format 1, introduced in v0.4.0.** This page is the specification of the
file that carries the open microkernel to the `powervr_sgx` driver. A `.usse`
file wraps one microkernel image (USSE machine code, built by `ukernel/`)
with what the driver needs to load it without knowing how it was built:
where to enter it, which immediates to fill with buffer addresses, which
instruction set it is written in, which host interface and features it
implements, and a CRC of its code.

The name comes from the USSE, the SGX's Universal Scalable Shader Engine. The
microkernel runs on it.

The words MUST, MUST NOT, SHOULD and MAY are used as in RFC 2119. A *writer*
is any tool that produces a `.usse` file (`drm/tools/mkukfw.py`,
`ukernel/build.py`). A *reader* is anything that consumes one: the driver, or
`tools/ukernel/usse-info.py`.

Contents: [File names](#file-names) · [Layout](#layout) ·
[Header](#header) · [Entry table](#entry-table) ·
[Patch table](#patch-table) · [Feature bits](#feature-bits) ·
[Encoding rules](#encoding-rules) · [Validation](#validation) ·
[Compatibility and versioning](#compatibility-and-versioning) ·
[Worked example](#worked-example) · [Tools](#tools) · [History](#history)

## File names

One file per SGX core design, under the driver's own directory in the
firmware search path:

| core | file | used by |
|---|---|---|
| SGX545 | `powervr_sgx/sgx545.usse` | the CE5300, Cedarview and Clover Trail entries of the core table |
| SGX530 | `powervr_sgx/sgx530.usse` | the OMAP3630 entry |
| SGX535 | `powervr_sgx/sgx535.usse` | the CE4100 entry (experimental, `powervr_sgx.sgx535=1`) |
| SGX544 | `powervr_sgx/sgx544.usse` | the SGX544 port (`ukernel/cores/sgx544`); its core table entry comes with the driver's SGX544 support |

The rule is `powervr_sgx/sgx<core>.usse`, where `<core>` is the core's number
(the `core` field of the driver's `struct pvrsgx_core_family`). Revisions of
one core share the file: the microkernel depends on the core design and its
instruction set (the header's `isa`), not on the revision, and the header can still record the
revision an image was validated on (`core_rev`). A port to another core adds
one file, `sgx<core>.usse`.

Builds that are not the default for a core (test variants) are named
`sgx<core>-<variant>.usse`, for example `sgx545-xferbank.usse`. The driver
never requests such a name. They are swapped in by hand.

**Deprecated name.** Before v0.4.0 the same file was installed as
`powervr_sgx/sgx<core>_ukernel.bin`. The driver requests the `.usse` name
first and then the deprecated one, and logs a warning when it loads the
deprecated one:

```
powervr_sgx ...: powervr_sgx/sgx545_ukernel.bin: deprecated name, install the file as powervr_sgx/sgx545.usse
```

The bytes are the same under both names. Packages install the `.usse` name.
While kernels that know only the old name are still in use, a package SHOULD
also install the old name as a symbolic link to the new file (the
`sgx545-firmware` package does). The fallback will be removed once no
supported kernel needs it. There is no fallback past it: with neither file
present, the driver does not start the GPU (`no microkernel:
powervr_sgx/sgx545.usse (-2)`).

## Layout

```
0x00         fixed header, 96 bytes
0x60         entry table, n_entries pairs of u32
             patch table, n_patches pairs of u32
             zero padding up to header_size
header_size  image: image_size bytes of USSE code
```

A writer puts the entry table at 0x60, the patch table right after it, and
pads with zero bytes to the next multiple of 8. That offset is
`header_size`, and the image starts there. A reader finds every part through
the header's offsets and MUST NOT assume this placement.

## Header

Every field is a little-endian u32 except `magic` and `build_id`, which are
bytes. Offsets are from the start of the file.

| offset | size | field | value |
|---|---|---|---|
| 0x00 | 8 | `magic` | the ASCII bytes `SGX5UKRN`; read as two u32: 0x35584753, 0x4e524b55 |
| 0x08 | 4 | `header_size` | bytes before the image: at least 0x60, a multiple of 8 |
| 0x0c | 4 | `interface` | host interface version, `major << 16 \| minor`; 0x00010000 |
| 0x10 | 4 | `features` | [feature bits](#feature-bits) |
| 0x14 | 4 | `image_size` | bytes of image: nonzero, a multiple of 8 |
| 0x18 | 4 | `image_crc32` | CRC-32 of the image (see [Encoding rules](#encoding-rules)) |
| 0x1c | 4 | `n_entries` | pairs in the entry table: 1 to 64 |
| 0x20 | 4 | `entries_off` | file offset of the entry table |
| 0x24 | 4 | `n_patches` | pairs in the patch table: 0 to 64 |
| 0x28 | 4 | `patches_off` | file offset of the patch table; 0 when `n_patches` is 0 |
| 0x2c | 4 | `core_rev` | the `SGX_CR_CORE_REVISION` the image was validated on; 0 for any |
| 0x30 | 4 | `format` | file format version, `major << 16 \| minor`; 0x00010000 for format 1.0 |
| 0x34 | 4 | `isa` | the USSE instruction set of the image: 1 USSE1, 2 USSE2; 0 in files older than the field, read as 1 |
| 0x38 | 8 | `reserved` | two words; a writer sets 0 |
| 0x40 | 32 | `build_id` | printable ASCII, padded with NUL bytes; no terminator when all 32 are used |

**`interface`** is the protocol between the driver and the running
microkernel: the command set, the control blocks and the host control words
of [UKERNEL.md](UKERNEL.md) §3 (`DRM_POWERVR_SGX_FW_IF_V1` in the driver).
It is independent of `format`, which covers only the file's layout.

**`isa`** says which instruction set the image's machine code is in, and so
which encoding its `limm` placeholders have:

| value | instruction set | cores | encoding |
|---|---|---|---|
| 1 | USSE1 | SGX530, SGX535, SGX545 | `mesa/src/sgx/isa/sgx.xml`, [ISA.md](ISA.md) |
| 2 | USSE2 | SGX543, SGX544, SGX554 | `mesa/src/sgx/isa/sgx2.xml`, [porting/cores/usse2-isa.md](porting/cores/usse2-isa.md) |

A writer MUST set it (the builder takes it from the core's configuration,
`.isa` in `ukernel/cores/<core>/core.usasm`). The driver refuses a value above 2, and
refuses a file whose `isa` is not the instruction set of the core it probed
(the `isa` of the driver's core table entry). An image in the wrong
instruction set would decode as other instructions, so this check stands in
for the many ways such a file would otherwise fail at run time. A file from
before the field has 0 there, and every such file is a USSE1 image.

**`build_id`** names the build, for example `ukernel-3f2a9c1` (the commit). The
driver prints it when it loads the file. The builder's default is `dev`.

**`core_rev`** 0 means the image runs on any revision of the core. When it is
nonzero and differs from the GPU's revision, the driver loads the image and
logs a warning.

## Entry table

`n_entries` pairs `{ u32 program, u32 offset }`:

- `program` names one of the PDS programs the driver builds to start a
  microkernel task: 0 is the event program, which the host's event kick runs;
  1 to 4 are the programs with the DDK's roles ([UKERNEL.md](UKERNEL.md) §1,
  "The five entry PDS programs"); 5 is the worker, the task an SGX544 event
  task starts with `emit` ([UKERNEL.md](UKERNEL.md) §1, "The SGX544: the event
  task emits a worker"). The driver writes the PDS program the event task
  emits for it and patches that program's address (`emitpds`, below).
- `offset` is where that program enters the image, in bytes from the image's
  start: 8-aligned (an instruction boundary) and less than `image_size`.

The table MUST list program 0. A program it doesn't list enters where program
0 does. The open microkernel lists program 0 only, its event entry dispatching
every event itself, except on the SGX544, whose image lists 0 and 5. A writer MUST NOT list a program twice; a reader that
finds one listed twice uses the last pair.

## Patch table

`n_patches` pairs `{ u32 offset, u32 value }`. Each names an `limm`
placeholder at `offset` in the image (8-aligned, at most `image_size - 8`)
that the driver fills with the device address `value` names:

| value | name | the driver writes the device address of |
|---|---|---|
| 1 | `ta3dctl` | the TA3D control block |
| 2 | `hostctl` | the host control block |
| 3 | `ccbctl` | the kernel CCB control words (write and read offsets) |
| 4 | `ccb` | the kernel CCB |
| 5 | `misc` | the misc-info buffer |
| 6 | `pdtable` | the page-directory table; single-context cores only |
| 7 | `emitpds` | the PDS program the event task emits, `>> 4`; an image that lists program 5 |

Value 0 and values above 7 are invalid. Several pairs MAY name the same
value; a writer MUST NOT name the same offset twice.

**The placeholder** is an `limm` instruction of the file's `isa` that loads
`0x0dbeef`: in the source, `limm rN, #0xdbeef`. Both instruction sets keep `limm`'s 32-bit
immediate in the same bits, split over the two words: value bits 0-20 in the
first word's bits 0-20, bits 21-25 in the second word's bits 4-8, and bits
26-31 in the second word's bits 12-17. The driver checks those bits (the
first word's bits 0-20 are 0x0dbeef, the second word's bits under mask
0x0003f1f0 are clear), writes the value into them, and changes nothing else
in the image, so the CRC covers the image as the writer left it, before any
patch.

The opcode bits around the immediate are each instruction set's `limm`. They
happen to match too, and a writer MUST emit them:

| `isa` | `limm` in | first word: mask, bits | second word: mask, bits |
|---|---|---|---|
| 1 (USSE1) | `sgx.xml` | 0xf0000000, 0 | 0xff30000c, 0xfc200000 |
| 2 (USSE2) | `sgx2.xml` | 0xf0000000, 0 | 0xff30000c, 0xfc200000 |

The second word's fixed bits are the class (bits 27-31 = 0x1f), the
"other" group (bits 20-21 = 2) and the `limm` op (bits 24-26 = 4). The
driver doesn't check these; `usse-info.py` warns when a placeholder lacks
them. The destination, the predicate and the `skipinv`, `nosched` and end
flags are the writer's.

The SGX545 image patches `ta3dctl` once. The SGX530 image patches `ta3dctl`
and `pdtable`, the SGX544 image `emitpds` (in its event task) and `ta3dctl`
(at the start of its worker).

## Feature bits

Bits 0-15 are *host-visible*: they change what the driver must do, so the
driver refuses a file that sets one it doesn't know. Bits 16-31 are
*private*: build variants of the microkernel that the driver needn't know,
which it ignores.

| bit | mask | name | meaning |
|---|---|---|---|
| 0 | 0x1 | `CLEANUP_V2` | the DDK's two-phase cleanup protocol. Accepted, unused; the open microkernel doesn't set it (it defers and holds) |
| 1 | 0x2 | `SECURE` | the microkernel needs no firmware heap in any client page directory; the host writes each render's background-object PDS words |
| 2 | 0x4 | `DONE_SEQ` | it counts finished jobs in the TA3D control block's `done_seq` word, then interrupts |
| 3 | 0x8 | `SINGLE_CONTEXT` | it runs on directory list 0 with the jobs, loads page directories from the PD table (`pdtable` patch), and puts the firmware's directory back on list 0 before any completion |
| 4 | 0x10 | `VIS_RESULTS` | at a render's completion (partial ones too) it adds the ISP's eight visibility counters into the 8 words `render_details.vis_results` names |
| 5 | 0x20 | `SGX530_ZLS` | SGX530: transfer command words 17-22 are `ISP_ZLSCTL`, the depth and stencil load and store bases and `BIF_ZLS_REQ_BASE` |
| 6 | 0x40 | `DCU_INVAL` | it invalidates the data cache itself, at the start of every event task and before each transfer's 3D kick; the host needn't before the init kick |
| 7 | 0x80 | `RENDER_3D` | it runs the kernel CCB command `CMD_RENDER_3D` (8): a render job's 3D in the render form ([UKERNEL.md](UKERNEL.md) §1, "The SGX544") |
| 8 | 0x100 | `HOST_TA_EVENTS` | the TA's events (`TA_FINISHED`, out of memory, `TA_TERMINATE`) are the host's: the microkernel neither acknowledges nor handles them, and the driver keeps them from starting the event program |
| 9 | 0x200 | `XR_RELEASE_BY_HOST` | the render form completes at the end of the render and keeps the 3D's pages; the host returns them |
| 10 | 0x400 | `HOST_EVENTS` | `HOST_TA_EVENTS`, and the DPM's pages-freed event is the host's too; set only with `XR_RELEASE_BY_HOST` |
| 11-15 | | | reserved; the driver refuses a file that sets one |
| 16 | 0x10000 | `XFER_BANK_ALL` | private: transfer bank routing for every data master (variant B, `UK_XFER_BANK=1`) |
| 17-31 | | | private, unassigned |

The default images declare 0x12 (SGX545: `SECURE | VIS_RESULTS`), 0x28
(SGX530: `SINGLE_CONTEXT | SGX530_ZLS`) and 0x6d2 (SGX544: `SECURE |
VIS_RESULTS | DCU_INVAL | RENDER_3D | XR_RELEASE_BY_HOST | HOST_EVENTS`; its
serial variant 0x1d2, with `HOST_TA_EVENTS` for the last two). Bits 6-10 are
the SGX544's: a driver learns them with its SGX544 support, and one without
it refuses the SGX544's image, as it must. The names are the driver's `PVRSGX_UKFW_*`
(`drm/powervr_sgx/pvrsgx_fw.h`). How a new host-visible bit reaches the
shipped image without breaking released kernels is in
[UKFW-FEATURES-MIGRATION.md](UKFW-FEATURES-MIGRATION.md).

**Core rules.** An image's `isa` MUST be its core's instruction set (see
[Header](#header)). On a single-context core (the SGX530) an image MUST set
`SINGLE_CONTEXT` and MUST NOT set `SECURE`: the core can't keep the firmware
out of client directories. On a multi-context core (the SGX545, the SGX535 and the SGX544)
an image MUST set `SECURE` and MUST NOT set `SINGLE_CONTEXT`, and its patch
table MUST NOT name `pdtable`.

## Encoding rules

- **Byte order.** Little-endian throughout: every header and table word, and
  the image, whose 8-byte instructions are two little-endian u32 (the low
  word first).
- **Alignment.** `header_size` and `image_size` are multiples of 8, so the
  image starts and ends on an instruction boundary. Table offsets MUST be
  multiples of 4; a writer SHOULD make them multiples of 8. Entry and patch
  offsets are multiples of 8.
- **Limits.** At most 64 pairs in each table. `image_size` is at most 0xddf0
  bytes: the driver's 56 KiB code arena, less the 0x200 bytes of PDS
  programs placed after the image and 0x10 of alignment slack.
- **CRC.** `image_crc32` is the CRC-32 used by zlib, PNG and Ethernet (CRC-32/ISO-HDLC):
  polynomial 0x04c11db7, reflected (0xedb88320), initial value 0xffffffff,
  final XOR 0xffffffff. Its check value, over the ASCII bytes `123456789`, is
  0xcbf43926. It covers the `image_size` bytes at `header_size`, before any
  patch. In Python it is `zlib.crc32(image)`; in the kernel,
  `~crc32_le(~0, image, image_size)`.
- **Zero means absent.** Reserved words, `patches_off` without patches,
  `core_rev` without a validated revision and the padding before the image
  are 0. A writer MUST zero them.
- **After the image.** A file SHOULD end at `header_size + image_size`. The
  driver ignores any bytes after the image.

## Validation

The driver (`ukfw_parse()` and `ukfw_load()` in
`drm/powervr_sgx/pvrsgx_fw.c`) refuses the file, and doesn't start the GPU,
unless all of these hold. The log line names the file and the reason.

| check | log |
|---|---|
| at least 0x60 bytes and the magic | `not a microkernel file` |
| `format` is 0 or has major 1 | `file format not supported` |
| `isa` is 0, 1 or 2 | `instruction set not supported` |
| `header_size` at least 0x60, a multiple of 8, inside the file; `image_size` nonzero, a multiple of 8, inside the file after the header, at most 0xddf0 | `bad sizes` |
| `interface` major 1; no unknown host-visible feature bit | `interface or features not supported` |
| `image_crc32` matches | `image CRC mismatch` |
| each table 4-aligned, inside the file, 1-64 entries and 0-64 patches; each entry's program 0-4 and its offset 8-aligned inside the image; program 0 listed; each patch's offset 8-aligned and at most `image_size - 8`, its value 1-6 (with SGX544 support: program 0-5, value 1-7) | `bad entry or patch table` |
| `isa` (0 read as 1) is the core's instruction set | `an image for USSE2, this core runs USSE1` |
| on a single-context core: `SINGLE_CONTEXT` set, `SECURE` clear | `not an image for a single-context core` |
| on a multi-context core: `SINGLE_CONTEXT` clear | `an image for a single-context core` |
| on a multi-context core: `SECURE` set | `not a secure-mode image; clients would reach the firmware` |
| at upload: no `pdtable` patch on a multi-context core | `a PD table patch on a multi-context core` |
| at upload: a placeholder at each patch offset | `no patch placeholder at +0x...` |

When it accepts the file it logs the build ID, the interface and the features:

```
powervr_sgx ...: powervr_sgx/sgx545.usse: open microkernel ukernel-3f2a9c1, interface 1.0, features 0x12
```

What the driver does **not** check, and a reader MUST therefore not rely on:
the reserved words, the interface minor, `build_id`'s contents, where the
tables sit relative to `header_size`, and bytes after the image.
`usse-info.py` reports those as warnings.

## Compatibility and versioning

Three numbers version a `.usse` file, and each answers a different question:

| number | answers | a reader that doesn't know it |
|---|---|---|
| `format` | can I parse this file? | refuses another major; reads any minor of its own major |
| `interface` | can I talk to this microkernel? | refuses another major; ignores the minor |
| `features` | what must I do for it? | refuses an unknown bit 0-15; ignores bits 16-31 |

**Format.** The magic stays `SGX5UKRN` across versions; the `format` word says
which layout follows.

- A **minor** bump (1.1, 1.2, ...) only adds. A new field takes a reserved
  word or grows the header past 0x60 (with `header_size` moving the image),
  and its 0 value means the field is absent. A format 1.0 reader reads a 1.x
  file correctly by ignoring what it doesn't know. A 1.x writer MUST keep
  everything a 1.0 reader checks valid.
- A **major** bump (2.0) is for a change a 1.x reader would misread: moving
  or redefining a 1.0 field. A reader MUST refuse a major it doesn't know.
- `format` 0 is a file written before the word had a name (before v0.4.0).
  Its layout is exactly format 1.0 with that word 0, and readers treat it as
  1.0.

**Interface.** The minor covers additions an older driver can ignore. A
microkernel that needs the driver to do something new declares a
host-visible feature bit, so an older driver refuses it at probe instead of
running it wrong. The major changes when the protocol breaks.

**Unknown values.** A reader MUST refuse an unknown `isa`, host-visible
feature bit, patch value or entry program, since loading the image without understanding
it would leave the GPU running code the driver can't serve. It MUST ignore
private feature bits, the reserved words and the interface minor.

## Worked example

The header of the SGX545 image built from source by `python3 ukernel/build.py`
(the image of `ukernel/golden/sgx545.sha256`, build ID `dev`), as
`python3 tools/ukernel/usse-info.py --hexdump ukernel/sgx545.usse` prints it:

<!-- usse-example -->
```text
00000000  53 47 58 35 55 4b 52 4e  70 00 00 00 00 00 01 00  |SGX5UKRNp.......|
00000010  12 00 00 00 48 3a 00 00  9c e8 bb 3e 01 00 00 00  |....H:.....>....|
00000020  60 00 00 00 01 00 00 00  68 00 00 00 00 00 00 00  |`.......h.......|
00000030  00 00 01 00 01 00 00 00  00 00 00 00 00 00 00 00  |................|
00000040  64 65 76 00 00 00 00 00  00 00 00 00 00 00 00 00  |dev.............|
00000050  00 00 00 00 00 00 00 00  00 00 00 00 00 00 00 00  |................|
00000060  00 00 00 00 00 00 00 00  08 00 00 00 01 00 00 00  |................|
```

Read word by word:

| offset | bytes | field | value |
|---|---|---|---|
| 0x00 | `53 47 58 35 55 4b 52 4e` | `magic` | `SGX5UKRN` |
| 0x08 | `70 00 00 00` | `header_size` | 0x70: the 0x60 header, one entry and one patch |
| 0x0c | `00 00 01 00` | `interface` | 0x00010000, interface 1.0 |
| 0x10 | `12 00 00 00` | `features` | 0x12, `SECURE \| VIS_RESULTS` |
| 0x14 | `48 3a 00 00` | `image_size` | 0x3a48, 14920 bytes (1865 instructions) |
| 0x18 | `9c e8 bb 3e` | `image_crc32` | 0x3ebbe89c |
| 0x1c | `01 00 00 00` | `n_entries` | 1 |
| 0x20 | `60 00 00 00` | `entries_off` | 0x60 |
| 0x24 | `01 00 00 00` | `n_patches` | 1 |
| 0x28 | `68 00 00 00` | `patches_off` | 0x68 |
| 0x2c | `00 00 00 00` | `core_rev` | 0, any revision |
| 0x30 | `00 00 01 00` | `format` | 0x00010000, format 1.0 |
| 0x34 | `01 00 00 00` | `isa` | 1, USSE1 |
| 0x38 | 8 × `00` | `reserved` | 0 |
| 0x40 | `64 65 76 00 ...` | `build_id` | `dev`, NUL-padded to 32 bytes |
| 0x60 | `00 00 00 00 00 00 00 00` | entry 0 | program 0 (event) at image offset 0 |
| 0x68 | `08 00 00 00 01 00 00 00` | patch 0 | the placeholder at image offset 8 gets the TA3D control block's address (value 1) |

The image starts at 0x70 and the file is 0x70 + 0x3a48 = 15032 bytes long.
The SGX530 file differs as expected: `header_size` 0x78 (a second patch, 6
`pdtable`), `features` 0x28 and its own image.

## Tools

| tool | does |
|---|---|
| `ukernel/build.py` | assembles the image and its manifest, and writes the `.usse` beside them: `ukernel/<core>.img`, `<core>.json`, `<core>.usse` |
| `drm/tools/mkukfw.py` | packs an image into a `.usse` from the manifest or from `--entry`/`--patch` options; `--check` runs the driver's checks. CI packages with it |
| `tools/ukernel/usse-info.py` | prints a `.usse` file and checks it against this page: errors for what the driver refuses, warnings for what a writer must not do. `--core` adds the core rules, `--strict` fails on warnings, `--json` and `--hexdump` print the fields and the header |

`tools/ukernel/test_usse_info.py` checks `usse-info.py` against this page,
including that the worked example above is exactly what it prints. The
`usse-format` workflow runs it and checks every core's built `.usse` with
`usse-info.py --strict`.

## History

| version | change |
|---|---|
| format 1.0 | No layout change: entry program 5 (`worker`), patch value 7 (`emitpds`) and feature bits 6-10, for the SGX544 |
| format 1.0, v0.4.0 | This page. The words at 0x30 and 0x34, reserved before, became `format` and `isa`; the files take the `.usse` name, one per core. Header layout, checks and image bytes are otherwise as before |
| before v0.4.0 | The same layout with 0x30 and 0x34 reserved, specified in [UKERNEL.md](UKERNEL.md) §4a and installed as `powervr_sgx/sgx<core>_ukernel.bin` |
