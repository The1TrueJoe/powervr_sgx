# SGX530: host parameter buffer objects, render state, and the background object

**2026-11-29, our stack on the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-11-27-1600](2026-11-27-1600-sgx530-isp-walks-a-host-parameter-buffer.md). Common to every
run:
- the host buffer at `3D_REQ_BASE` (0x01900000);
- render type 0, with 0x408 at its region header;
- b27 in the end-of-tile tile word;
- a pixel program that counts its runs, then writes the clear colour to o0 (with that
  address's page mapped);
- an end-of-tile program that counts its runs, then emits.

`powervr_sgx_blit -H` now also prints the clear's PDS words, and `-J` takes up to 128 pokes.

## With the background object off (C)

| change | result |
|---|---|
| our single object, a triangle inside tile (0,0) | the render completes, the end-of-tile task runs once, **no pixel task**. `ISP_STATUS1` (stream position) 0x1000 |
| the stock clear's triangle exactly ((128,0), (0,128), (0,0), Z 1.0) | the same |
| + the stock render's ISP state: 0x418 (OpenGL mode) = 1, 0x41c/0x420 (perpendicular and cull thresholds) = 0x1e3ce500, 0x424 = 0xed, 0x414 = 0xf0000 (O, 11-20) | the registers hold. The same |
| the stock frame's whole page 0 (three objects) and tile 0's three-entry stream, with our clear's PDS words in the two shaded objects (O, 11-20) | the same, but the stream position reads **0x1010**, the third entry |
| one stock object alone (the clear's, or the triangle's) | the same; stream position 0x1000 |

So the ISP walks every entry in the stream: the position register holds the last entry it
read. But no object leads to a pixel task.

## With the background object on (C)

| `ISP_BGOBJ` (0x4bc) | result |
|---|---|
| 0x300 (the stock render's: `ENABLEBGTAG` and `MASK`), the stock page | pixel tasks run (the counter reads 3). **No end-of-tile task**, the job times out, the destination's last word holds junk |
| 0x300, our single object | the same (2 pixel tasks) |
| 0x100 (`MASK` alone), the stock page | the same (4) |

## Where it stands

In render type 0:
- **with the background object off,** the tile ends and the render completes, but the objects
  give no pixel tasks;
- **with it on,** pixel tasks run, but the tile never ends.

The next things to look at:
- what makes an object visible to the TSP: the stream entry's 0x44a8 / 0x4468 fields, the
  object's PDS words in the stock render;
- why the background in render mode keeps the tile from ending;
- which 3D registers a stock render writes that a transfer doesn't: 0x480/0x484-0x490 (ZLS),
  0x42c, 0x63c, 0x630.
