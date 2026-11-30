# SGX530: what the stock TA writes to the parameter buffer

**2026-11-30, the OMAP3630 test board: one observation-only capture boot (the SD boot
restored and verified after it), then RAM-only runs with a fresh boot before each.** It
follows 2026-11-30-1100. A stock render of our test scene (a clear and three triangles) was
held, and the first four pages of its parameter buffer were read through its page
directory. Most of those pages were stale memory and was purged. Only what the TA wrote is
described here.

## The format (O)

- **The DPM's pages.** The TA takes three pages from the free list, plus the one extra
  allocation that 0x72c counts (1030). Primitive data starts in page 0, the region control
  streams are in page 1, and more primitive data is in page 2.
- **Region control streams.** Each region has a 64-byte chunk at 0x1000 + 0x40 × region,
  the pointer the TE puts in its region table (0945). A stream is a list of two-word
  entries: a 0x44xxffff word, then a dword offset of a primitive block from the PB base. The
  list ends with 0xc0000000. The chunk's last words carry other content.
- **A primitive block, at that offset:**
  - first the per-vertex TSP data, before the offset: (1.0, colour) for each of three
    vertices;
  - at the offset, the ISP words: the clear's object is 0x01e00000, each triangle 0x01d00200
    followed by 0xf0;
  - then 0x46124612, and 0x41 or 0x42;
  - then three vertices, each x << 16 | y in 16ths of a pixel from 0x4000, followed by depth
    1.0 (the form our background object uses, 2026-11-30-0500);
  - then the object's three PDS state words: secondary binding, pixel control, primary
    binding.
- **The PDS state words.** For the clear's object they are 0x00000800, 0x20030001 and
  0x0c00140e. For the triangles they are 0x0c0014xx, 0x20078001 and 0x0c000802. The pixel
  control word has PDSTASK (b25-29) at 16 in each of them.

## Against our state block (C)

Our clear's state block is: mask 0xd4c3, ISP A 0x01d00200, B 0xf0, then PDS state
0x04000110, 0x00030001, 0x08000114, region clip 0x80000003 / 3, output selects 0x08001800,
MTE control 0x10000, texture sizes 5, 0.
- **ISP A and B** match a stock triangle's.
- **PDS state:** the stock's secondary binding has 0 rows or 3, ours 1. Its primary binding
  has 3 rows, ours 2. Its pixel control has PDSTASK 16, ours 0.
- **Our pixel control with PDSTASK 16** (0x20030001), **or 8:** the TA still faults at page 0.

The fault also comes with no draw at all, when the TA writes no object, so the per-object
words are unlikely to be its cause.
