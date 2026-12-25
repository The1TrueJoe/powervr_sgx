<!--
Copyright © 2026 Andrew Haines
SPDX-License-Identifier: MIT
-->

# SGX544: observed program forms and register values the driver follows

Spec side. Each fact below was seen in the stock driver's work on the A31 tablet
(**capture**), in a stock-compiled program (**oracle**), or on our own driver's runs
(**hardware**); the tag says which. The implementation cites this page by section
number. Wider context is in [usse2-isa.md](usse2-isa.md) and
[sgx544-a31.md](sgx544-a31.md).

## 1. The pixel control word's b25 in a four-DOUTI task (capture)

The stock driver's jellyfish pixel task (four DOUTIs, a window of 20) runs with b25 of
the pixel control word clear. With two DOUTIs it was seen set only at the window of 8.
On our driver, glmark2's jellyfish without b25 drew the same pixels slightly faster than
with it (**hardware**, 2026-12-19).

## 2. F32 texture reads come back normalised (capture)

When a dependent read or a PDS sample returns F32 texels, the stock driver sets b31 of the
texture state's last word (T3). The four floats are then 0.0-1.0, not 0-255, so the program
does not scale them. Our driver set the same bit and got the same 0-1 floats (**hardware**,
2026-12-19, sgx544-a31.md "Pixel control b25 and T3 b31 on our sm_jelly").

## 3. Dependent reads in a pixel program (oracle)

- **No nop before the sample.** The stock compiler's dependent `smp` is not preceded by a
  scheduling `nop`.
- **Dead pa registers are reused.** Once a program has read an iterated value for the last
  time, the stock compiler writes other values into that pa register: a dependent read's
  coordinate over the varying it is computed from, and an F32 texel's four registers over
  four dead pa.
- **vec3 sums as four-lane words.** The stock compiler does a vec3 colour sum (glmark2's
  jellyfish) with words that make a fourth lane as a copy of the third.
- **A packed texel with constant channels.** For `vec4(t.rgb, 0.6)` of a dependent read whose
  packed bytes are already the colour's order, the texel stays packed U8 in one register and
  the colour is that register with the constant's byte masked in: an `and` that keeps the other
  bytes and an `or` of the constant byte (0.6 is 153). No temporaries hold the texel.

## 4. A discarding pixel program (capture)

The stock driver's discarding program on the SGX544 is two phases:

    phas.i #<phase 1>, #<temporaries / 4> [wait=1]
    phase 0: the program up to the keep test, which writes p1
    (p1) atst8 pa0, pa0, sa<k>, sa<k + 1> [end]   (h18 ends phase 0; p1 false kills)
    nop                                           (the feedback nop, never run)
    phase 1: the rest, with its colour move to o0 and no end
    phas.i #0, #0 [end wait=7]

The phase-0 header's pc counts from the task's code base. There is no `pcoeff` and no
depth plane. `atst8`'s colour is pa0, as both source and destination. The two sa words the
`atst8` reads are sa3 and sa4 unless the program uses them, and hold 0x0000e008 and 0.
As the SGX545's depth and alpha test words those would test nothing that works, and every
pixel with p1 true survives, so only the predicate kills. The kill works under ISPA pass
type 4.

## 5. The pixel-event program's render form (capture)

A render's pixel-event program differs from a transfer's in three places, each adding to
the last: data word 4, the third path's task, names a task that only ends (no temporaries,
`phas.i #0, #0 [end wait=7]`) instead of a second end-of-tile store; data word 6 is 0 and
the third path's DOUTU takes its third word from src2 row 1, not row 0; and data word 2
names a second store task (the end-of-tile task with r4 = 1, r5 = 0 and 4 temporaries).
A punch-through (discarding) render first finished on our driver with the second of these
forms (**hardware**, 2026-12-18).

## 6. The pixel-event program the driver builds

`sgx544_pixel_event_form()` (`sgx_frame544.c`) builds 12 data words in three rows and 13
code words. Data words 0 and 4 are the end-of-tile task's DOUTU word 0 and word 2 the
end-of-render task's (§5 for the render's forms); words 6-11 are the in0 path's constants,
of which word 6 and word 9 are not read by the code. The code tests the first event
condition and, when it holds, issues the end-of-tile task, its third DOUTU word from the
input registers, and halts. Otherwise it tests the second condition and, when that fails,
issues the task in word 4 and halts. The remaining path tests in1's b8, builds the task's
word 1 as `(in0 & word 7) | word 10`, picks word 0 or word 11 as the task word by that
test, and issues the DOUTU from the temporaries. [PDS.md](../../PDS.md) has the
instructions' fields.

## 7. 0x04dc at a render kick (capture)

The stock driver writes 0x04dc at every render kick. Its meaning is unknown. The value is
0x400 (b10) when no pixel program of the render uses temporaries, 0x200 (b9, the reset
value) otherwise, and 0x008 (b3) for the system UI's renders. Our driver writes b9 by
default; glmark2's jellyfish ran its 3D faster with b9 than with b10, with the same
pixels (**hardware**, 2026-12-19).
