# ukernel: an open SGX microkernel

The open replacement for Imagination's USSE microkernel (the "EDM"). Written
from the behavioral spec in `docs/UKERNEL.md` (what the DDK microkernel
*does*, reproduced in our own code and layout), never translated from its
bytes.

| file | what |
|---|---|
| `ukernel.usasm` | the microkernel in USSE assembly ([docs/USSE-ASM.md](../docs/USSE-ASM.md)): includes the files below in order |
| `options.usasm` | the build options, each a `.default` that `-D` (or a `UK_*` variable, through `build.py`) overrides |
| `defs.usasm` | core-independent words, and what follows from the core's values |
| `macros.usasm` | the building blocks: waits, invalidates, register tables, the PD switch |
| `src/*.usasm` | the handlers, one module each (event, init, kick, oom, ta, ta_finished, d3, render, xfer; render3d, the SGX544's render form of the 3D kick) |
| `cores/<core>/core.usasm` | one core's registers, control-block layout, tables and features (register-programming tables = docs/UKERNEL.md §7) |
| `build.py` | assembles it for a core with the `usse` front end (`tools/usse`) and `sgx-asm` (built from `sgx.xml` by `sgx-asm.sh`; `SGX_ASM` points at it) into the image, the `.usse` file and a JSON manifest of entry byte-offsets |
| `test_emu.py` | drives each entry through the offline emulator (`tools/ukernel/`) and asserts docs/UKERNEL.md's behavior; no GPU, no trace |
| `test_usse2.py` | checks the SGX544's USSE2 image through `sgx2-disasm`: the lowering, the task ends, the branches, the event task and the worker |
| `stores.py` | counts the memory operations each handler makes in one task (the SGX544's event task may make ten) |
| `run_ours.py` | runs ours through a whole frame and lists the core registers it programs, per phase |
| `build.sh` | build + test |

    ukernel/build.sh                                    # build + the no-dependency tests
    python3 ukernel/run_ours.py TRACE                   # the registers a frame programs

`TRACE` is a pvrtrace log (a DDK capture, or a `tools/gen` `frame-fake -t`
run, which builds on any machine). `srvinit` will grow a mode that loads this
image and takes its entry offsets from the manifest, with the host-kick table
set to the identity (so a command's `ui32ServiceAddress` is its type);
`docs/SRVINIT.md` covers the DDK build's fixed constants ours replaces. The
build outputs are generated, not committed.

## State

Implemented and validated offline (no hardware):

- **event entry** — the one task the bare-DOUTU event program starts. It loads
  the control-block base from a loader-patched limm, populates the four `sa`
  the handlers use (self / host-control / CCB-control / kernel-CCB), and
  dispatches on `ui32InitStatus` and `EUR_CR_EVENT_STATUS` (host kick → kick,
  TA finished → ta_finished, 3D end → render_done). Every handler is a branch
  target of this one task;
- **init** — reached from the event entry (sa populated). Clean boot sets
  `ui32InitStatus`; **recovery** re-init (the host control block's HWR bit set)
  first discards the surviving kernel CCB (read offset := write offset) and
  empties the render-in-flight list (docs/UKERNEL.md §5a — the double-lockup fix);
- **host-kick dispatch** — reads the kernel CCB command, dispatches on its
  type (our host-kick table is the identity);
- **TA kick** — derives the TA command, render details, PB descriptor and RT
  entry from the context and the client CCB, points the BIF at the context's
  page directory, invalidates the caches and **waits** for the done bits,
  programs the parameter-buffer registers, loads the DPM state/control and
  **waits** for the free list, programs the TE/macrotile/screen and RT
  registers (41 struct-sourced), then starts the TA;
- **TA finished** — walks the TA command's status-value list (count at
  command+0x5c, `{address, value}` pairs from +0x118) and writes each value to
  its sync-heap address (the counters the host and next client wait on);
- **3D start** — programs the ISP/PBE 3D state from the render details (61
  struct-sourced registers), invalidates the 3D-side caches and **waits**,
  then starts the 3D;
- **render done** — the TA3D destination sync update (`*complete = pending+1`
  for the sync the host/replay polls on) and the write-ops reset, then the
  host-interrupt tail (`SW_EVENT`).

`run_ours.py` confirms ours programs **every** struct-sourced core register
with the same value as the DDK, per phase, for four frames (the reference DDK
capture and three `frame-fake` scenes: default, a 320×200 clear+color, and a
depth test), and that the TA status-value writes to the sync heap match the
DDK's (7 on the reference capture).

Not yet reproduced (the next increments, each needs its own validation): the rest
of the render teardown the DDK does
at 3D-end (its other sync-category list walks, the parameter-buffer free-list
return, the render-in-flight list and context refcount — these need the
control-block bookkeeping a multi-render scheduler keeps; ours does the one
destination-sync write a single replayed frame is polled on), transfers,
cleanup, power, and the `srvinit --ours` loader. Nothing runs on hardware until
a full frame's completion path is reproduced offline and the box + recovery
method are chosen.

## Building

One command, no external dependencies — only CPython (3.7 or newer; dict
insertion order, which the manifest relies on, is guaranteed from 3.7):

    ukernel/build.sh                 # assemble + run the no-GPU emulator tests

or just the assemble step:

    python3 ukernel/build.py [core] [OUT.img] [MANIFEST.json]

`usse asm ukernel/ukernel.usasm -c sgx545` does the same assembly from the
command line (`tools/usse`); `build.py` adds the manifest and the `UK_*`
switches below.

| variable | `-D` symbol | effect |
|---|---|---|
| `UK_SENTINEL=1` | `DEBUG_SENTINEL` | chain markers in the control block |
| `UK_XFER_BANK=1` | `XFER_BANK_ALL` | transfer BANK routing for every data master (feature bit 16) |
| `UK_RTLOG=1`, `UK_CCBTRACE=1`, `UK_PWRLOG=1`, `UK_K2LOG=1`, `UK_DPMLOG=1`, `UK_TMRLOG=1`, `UK_WAITLOG=1`, `UK_FRAMEPROF=1` | `RT_LOG`, `CCB_TRACE`, `CR_PWRLOG`, `K2_LOG`, `DPM_LOG`, `TMR_LOG`, `WAIT_LOG`, `FRAMEPROF` | debug logs (`options.usasm` describes each) |
| `UK_OVERLAP=1` | `OVERLAP` | TA/3D overlap (multi-context cores) |
| `UK_HOST_TA_EVENTS=1` | `HOST_TA_EVENTS` | SGX544: the TA's events are the host's (feature bit 8) |
| `UK_XR_RELEASE_BY_HOST=1` | `XR_RELEASE_BY_HOST` | SGX544: the host returns the render form's pages (feature bit 9; on by default there) |
| `UK_HOST_EVENTS=1` | `HOST_EVENTS` | SGX544: the TA's and the DPM's events are the host's (feature bit 10; on by default there) |
| `UK_TIMERDIV=N` | `TIMER_DIV` | the EDM keep-alive timer N times slower |
| `UK_NO_IDLE_AP=1` | `NO_IDLE_AP` | skip the idle active-power raise, keep only the timer keep-alive |
| `UK530_VAR=a,b` | `UK530_NORESET`, ... | SGX530 bring-up variants: noreset, nofl, nodpmload, noinv, otpm1, kick2 |
| `UK530_KICKVAL=N` | `UK530_KICKVAL` | the SGX530 TA_KICK value |
| `UK530_POKE=reg:val,...` | `UK530_POKE` | SGX530 register writes after the TA soft reset |
| `UK_FEATURES=N` | | the header's feature bits 0-15, in place of the core's |
| `UK_BUILD_ID=TEXT` | | the manifest and header `build_id` |

The build is **reproducible**: `sgx-asm` and the label resolution write no timestamps,
host paths or randomness, so the same source produces byte-identical `.img` and
`.json` on any machine and any supported Python. `UK_BUILD_ID` sets the manifest
`build_id` (default `dev`); set it to the commit for a release. The outputs
(the image `<core>.img`, its `.img.pat`, the `.json` manifest, and
`<core>.usse`, the file the driver loads, [docs/USSE-FORMAT.md](../docs/USSE-FORMAT.md))
are generated, not committed. Install `<core>.usse` as
`/lib/firmware/powervr_sgx/<core>.usse`; the raw `.img` is not loadable.

## Per-core images

The microkernel programs the SGX core registers for one specific SGX5xx variant
(the register-programming tables are docs/UKERNEL.md §7). Each core's
`cores/<core>/core.usasm` names it with `.core` (`sgx545`, the GPU in the
Intel Atom CE5300; `sgx530`, on an OMAP3630 board; `sgx531`, on an
MT8377 tablet; `sgx535`, the GPU in the
Intel CE4100; `sgx544`, the SGX544MP2 of the Allwinner A31), and build.py names the output files and the manifest
`core` field from it, so builds for two cores never collide.

The SGX531's core file includes the SGX545's and takes the SGX530's one memory context.
It boots on an MT8377 and runs 3D transfers with depth and stencil
([measurements](../docs/porting/cores/sgx531.md)). The emulator also checks
the TA and native render paths (`python3 ukernel/test_sgx531.py`).

The SGX535's core file includes the SGX545's. Its event task's `r` bank takes
no writes, so the file sets `TEMP_BANK = "pa"` and build.py assembles the
working registers `r<n>` as `pa<n>` (`usse asm` doesn't, so build.py is the way
to build it); it also invalidates the data cache before it reads the kernel
CCB's offsets outside a host kick (`KCCB_DC_INVAL`) and acknowledges the events
left from before the start at init (`INIT_EVENT_ACK`).

The SGX544 is a USSE2 core: its core file includes the SGX545's, says `.isa
usse2` and lowers the USSE1-spelled handlers (docs/USSE-ASM.md, "Lowering"),
and `build.py sgx544` assembles with `sgx2-asm` (beside `SGX_ASM`, or
`SGX2_ASM`). Its image splits the event entry into the event task and the
worker it emits, runs the render form of the 3D kick and leaves the TA's and
the DPM's events to the host: docs/UKERNEL.md §1, "The SGX544". Its default
build is the one-list TA/3D overlap image; `UK_HOST_EVENTS=0
UK_XR_RELEASE_BY_HOST=0 UK_HOST_TA_EVENTS=1` builds the serial one.
`python3 -I ukernel/test_usse2.py` checks the image through `sgx2-disasm`, and
`python3 ukernel/stores.py sgx544` counts each handler's memory operations per
task. Porting to another SGX5xx core means a new
`cores/<core>/core.usasm`, which may include an existing core's file and set
only what differs; the loader selects the image by core.

## Feature bits

The manifest's `features` word, which the `.usse` header carries, declares the
capabilities the loader must assume. Each core's default is its `FEATURES`
(`cores/<core>/core.usasm`, emitted with `.feature`): 0x12 (`SECURE | VIS_RESULTS`) for the SGX545, 0x28
(`SINGLE_CONTEXT | SGX530_ZLS`) for the SGX530 and SGX531, 0x22 (`SECURE | SGX530_ZLS`) for the SGX535, 0x6d2 for the SGX544 (the
SGX545's and `DCU_INVAL | RENDER_3D | XR_RELEASE_BY_HOST | HOST_EVENTS`, which
follow from its values and options); `UK_FEATURES` overrides it.
Every bit, and the rules a loader applies to them, are in
[docs/USSE-FORMAT.md](../docs/USSE-FORMAT.md#feature-bits). A loader keys its
behavior on these bits, not on the build id.

## Manifest fields

`build.py` writes a JSON manifest beside the binary:

| field | meaning |
|---|---|
| `core` | the SGX core this image targets (see Per-core images) |
| `version` | microkernel interface version, `major.minor` |
| `features` | the feature-bit word (see Feature bits) |
| `usse` | the instruction set, the `.usse` header's `isa`: 1 USSE1, 2 USSE2 (`.isa` in `cores/<core>/core.usasm`) |
| `build_id` | a free-form build identifier (`UK_BUILD_ID`, default `dev`) |
| `bytes`, `instructions` | image size and instruction count |
| `entries` | byte offset of each entry/label the loader points its PDS programs and host-kick table at (`worker` on the SGX544: the task its event task emits) |
| `patches` | byte offset of each `limm` site the loader fills at load (e.g. `ctlblk`, the control-block base; `emitpds` on the SGX544) |
| `temps` | the temporary registers the image uses (its highest `rN` plus 1; 0 for the SGX535, whose working registers are `pa<n>`) |
| `isa` | the core whose encodings it was assembled with, when not its own (the SGX530 and the SGX535 use the SGX545's) |
| `waits` | each bounded wait's id and what it polls, on a core built with `WAIT_BOUND` |

## License

MIT OR Apache-2.0, at your option (`LICENSE` holds both texts); every source
file carries an `SPDX-License-Identifier: MIT OR Apache-2.0` header. The
Apache-2.0 option carries an explicit patent grant, which linux-firmware's
LICENSE-CRITERIA (section 3.1) asks of a firmware license.
