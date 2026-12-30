/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_tex544: the SGX544's texture layout and texture words against what
 * sgx544-a31.md round 45 read from the stock driver's textures: the twiddle
 * of 17 x 13 (32 x 16) and 100 x 30 (128 x 32), a 64 x 64 Morton order, the
 * level offsets of a 16 x 16 and a 32 x 32 RGBA8888 chain, ETC1's swapped
 * halves, and T0 to T3 of the scenes whose words the round quotes.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util/u_math.h"

#include "sgx_tex544.h"

static int failures;

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

#define CHECK(cond, ...)                                                                   \
   do {                                                                                    \
      if (!(cond)) {                                                                       \
         printf("FAIL %s:%d: ", __func__, __LINE__);                                       \
         printf(__VA_ARGS__);                                                              \
         printf("\n");                                                                     \
         failures++;                                                                       \
      }                                                                                    \
   } while (0)

/* sizes of the cases */
#define SIZE_64        64u
#define SIZE_16        16u
#define SIZE_32        32u
#define BYTES_RGBA     4u

/* the squares of the 100 x 30 level, in texels */
#define SQUARE_TEXELS_32 0x400u

/* round 45: the 16 x 16 chain's levels at 0x0, 0x400, 0x500, 0x540 and 0x550
 * (0x554 bytes in all), the 32 x 32 chain's at 0x0, 0x1000, 0x1400, 0x1500,
 * 0x1540 and 0x1550 */
static const size_t offsets16[] = {0x0, 0x400, 0x500, 0x540, 0x550};
static const size_t offsets32[] = {0x0, 0x1000, 0x1400, 0x1500, 0x1540, 0x1550};
#define CHAIN16_BYTES 0x554u
#define CHAIN32_BYTES 0x1554u

static struct sgx544_tex_fmt
fmt(enum pipe_format f)
{
   struct sgx544_tex_fmt out = {0};

   CHECK(sgx544_tex_format(f, &out), "format %d has no entry", f);
   return out;
}

/* the whole image maps one to one onto 0 .. pw * ph - 1, and untwiddle gives
 * each texel back */
static void
check_bijection(unsigned pw, unsigned ph)
{
   size_t n = (size_t)pw * ph;
   unsigned char *seen = calloc(n, 1);

   for (unsigned y = 0; y < ph; y++) {
      for (unsigned x = 0; x < pw; x++) {
         size_t i = sgx544_tex_twiddle(x, y, pw, ph);
         unsigned rx, ry;

         CHECK(i < n, "%ux%u: (%u,%u) -> %zu past the image", pw, ph, x, y, i);
         if (i >= n)
            continue;
         CHECK(!seen[i], "%ux%u: (%u,%u) shares index %zu", pw, ph, x, y, i);
         seen[i] = 1;
         sgx544_tex_untwiddle(i, pw, ph, &rx, &ry);
         CHECK(rx == x && ry == y, "%ux%u: index %zu is (%u,%u), not (%u,%u)", pw, ph, i, rx,
               ry, x, y);
      }
   }
   free(seen);
}

static void
test_pad(void)
{
   CHECK(sgx544_tex_pad(17) == 32, "17 -> %u", sgx544_tex_pad(17));
   CHECK(sgx544_tex_pad(13) == 16, "13 -> %u", sgx544_tex_pad(13));
   CHECK(sgx544_tex_pad(100) == 128, "100 -> %u", sgx544_tex_pad(100));
   CHECK(sgx544_tex_pad(30) == 32, "30 -> %u", sgx544_tex_pad(30));
   CHECK(sgx544_tex_pad(64) == 64, "64 -> %u", sgx544_tex_pad(64));
   CHECK(sgx544_tex_pad(1) == 1, "1 -> %u", sgx544_tex_pad(1));
}

/* 17 x 13 is 32 x 16: one square of 16 per 16 columns, x4 on top (the
 * second square's first texel is index 256) */
static void
test_twiddle_17x13(void)
{
   const unsigned pw = 32, ph = 16;

   CHECK(sgx544_tex_twiddle(0, 0, pw, ph) == 0, "origin");
   /* y is the lowest bit, x the next */
   CHECK(sgx544_tex_twiddle(0, 1, pw, ph) == 1, "y0 is index bit 0");
   CHECK(sgx544_tex_twiddle(1, 0, pw, ph) == 2, "x0 is index bit 1");
   CHECK(sgx544_tex_twiddle(0, 2, pw, ph) == 4, "y1 is index bit 2");
   CHECK(sgx544_tex_twiddle(2, 0, pw, ph) == 8, "x1 is index bit 3");
   CHECK(sgx544_tex_twiddle(8, 0, pw, ph) == 0x80, "x3 is index bit 7");
   CHECK(sgx544_tex_twiddle(0, 8, pw, ph) == 0x40, "y3 is index bit 6");
   /* the squares follow along x */
   CHECK(sgx544_tex_twiddle(16, 0, pw, ph) == 0x100, "x4 is the square: index bit 8");
   CHECK(sgx544_tex_twiddle(16, 1, pw, ph) == 0x101, "second square, y0");
   CHECK(sgx544_tex_twiddle(31, 15, pw, ph) == 0x1ff, "the last texel");
   /* the real 17 x 13 texels all sit inside it */
   for (unsigned y = 0; y < 13; y++)
      for (unsigned x = 0; x < 17; x++)
         CHECK(sgx544_tex_twiddle(x, y, pw, ph) < (size_t)pw * ph, "(%u,%u) outside", x, y);
   check_bijection(pw, ph);
}

/* 100 x 30 is 128 x 32: four squares of 32, at texels 0x0, 0x400, 0x800 and
 * 0xc00 */
static void
test_twiddle_100x30(void)
{
   const unsigned pw = 128, ph = 32;

   for (unsigned s = 0; s < 4; s++)
      CHECK(sgx544_tex_twiddle(s * SIZE_32, 0, pw, ph) == s * SQUARE_TEXELS_32,
            "square %u starts at %zu", s, sgx544_tex_twiddle(s * SIZE_32, 0, pw, ph));
   CHECK(sgx544_tex_twiddle(99, 29, pw, ph) ==
            3 * SQUARE_TEXELS_32 + sgx544_tex_twiddle(99 - 96, 29, SIZE_32, SIZE_32),
         "(99,29) is in the fourth square, at its place there");
   check_bijection(pw, ph);
}

/* a tall image has its squares along y */
static void
test_twiddle_tall(void)
{
   CHECK(sgx544_tex_twiddle(0, 16, 16, 64) == 0x100, "the second square, down y");
   CHECK(sgx544_tex_twiddle(0, 48, 16, 64) == 0x300, "the fourth square, down y");
   check_bijection(16, 64);
   check_bijection(1, 8);
   check_bijection(8, 1);
   check_bijection(1, 1);
}

/* 64 x 64 is one 12-bit Morton order (no 16 x 16 tiles as on the SGX545) */
static void
test_twiddle_64x64(void)
{
   for (unsigned y = 0; y < SIZE_64; y++) {
      for (unsigned x = 0; x < SIZE_64; x++) {
         size_t want = 0;

         for (unsigned b = 0; b < 6; b++)
            want |= (size_t)((y >> b) & 1) << (2 * b) | (size_t)((x >> b) & 1) << (2 * b + 1);
         CHECK(sgx544_tex_twiddle(x, y, SIZE_64, SIZE_64) == want, "(%u,%u): %zu, want %zu", x,
               y, sgx544_tex_twiddle(x, y, SIZE_64, SIZE_64), want);
      }
   }
   /* the corners that tell a 16 x 16 tiling apart from a Morton order */
   CHECK(sgx544_tex_twiddle(16, 0, SIZE_64, SIZE_64) == 0x200, "x4 is index bit 9");
   CHECK(sgx544_tex_twiddle(0, 16, SIZE_64, SIZE_64) == 0x100, "y4 is index bit 8");
   check_bijection(SIZE_64, SIZE_64);
}

static void
test_mip_offsets(void)
{
   struct sgx544_tex_fmt f = fmt(PIPE_FORMAT_R8G8B8A8_UNORM);

   for (unsigned l = 0; l < ARRAY_LEN(offsets16); l++)
      CHECK(sgx544_tex_level_offset(&f, SIZE_16, SIZE_16, l) == offsets16[l],
            "16x16 level %u at %#zx, want %#zx", l, sgx544_tex_level_offset(&f, SIZE_16, SIZE_16, l),
            offsets16[l]);
   CHECK(sgx544_tex_chain_bytes(&f, SIZE_16, SIZE_16, 4) == CHAIN16_BYTES, "16x16 chain %#zx",
         sgx544_tex_chain_bytes(&f, SIZE_16, SIZE_16, 4));
   for (unsigned l = 0; l < ARRAY_LEN(offsets32); l++)
      CHECK(sgx544_tex_level_offset(&f, SIZE_32, SIZE_32, l) == offsets32[l],
            "32x32 level %u at %#zx, want %#zx", l, sgx544_tex_level_offset(&f, SIZE_32, SIZE_32, l),
            offsets32[l]);
   CHECK(sgx544_tex_chain_bytes(&f, SIZE_32, SIZE_32, 5) == CHAIN32_BYTES, "32x32 chain %#zx",
         sgx544_tex_chain_bytes(&f, SIZE_32, SIZE_32, 5));
   /* a level's bytes are its padded size */
   CHECK(sgx544_tex_level_bytes(&f, 17, 13) == 32 * 16 * BYTES_RGBA, "17x13 level");
   CHECK(sgx544_tex_level_bytes(&f, 100, 30) == 128 * 32 * BYTES_RGBA, "100x30 level");
}

/* a cube's faces: back to back without mips, the chain rounded up with them (0x1800 for 32 x 32,
 * round 47) */
static void
test_cube_face_stride(void)
{
   struct sgx544_tex_fmt f = fmt(PIPE_FORMAT_R8G8B8A8_UNORM);

   CHECK(sgx544_tex_face_stride(&f, 32, 32, 0) == 0x1000, "32 x 32 faces, no mips: %#zx",
         sgx544_tex_face_stride(&f, 32, 32, 0));
   CHECK(sgx544_tex_face_stride(&f, 64, 64, 0) == 0x4000, "64 x 64 faces, no mips");
   {
      struct sgx544_tex_fmt l8 = fmt(PIPE_FORMAT_L8_UNORM);

      /* a chain under 0x200 bytes packs; one over keeps the 2 KiB grid */
      CHECK(sgx544_tex_face_stride(&l8, 16, 16, 4) == ALIGN_POT(sgx544_tex_chain_bytes(&l8, 16, 16, 4), 4),
            "16 x 16 L8 faces with mips pack: %#zx", sgx544_tex_face_stride(&l8, 16, 16, 4));
      CHECK(sgx544_tex_face_stride(&l8, 32, 32, 5) % 2048 == 0, "32 x 32 L8 faces with mips: 2 KiB grid");
   }
   CHECK(sgx544_tex_face_stride(&f, 32, 32, 5) == 0x1800, "32 x 32 faces with mips: %#zx",
         sgx544_tex_face_stride(&f, 32, 32, 5));
}

/* encode then decode returns every texel of the box, in each format; the
 * padding is left as it was */
static void
test_round_trip(void)
{
   static const enum pipe_format formats[] = {
      PIPE_FORMAT_R8G8B8A8_UNORM, PIPE_FORMAT_B5G6R5_UNORM, PIPE_FORMAT_B4G4R4A4_UNORM,
      PIPE_FORMAT_B5G5R5A1_UNORM, PIPE_FORMAT_L8A8_UNORM,   PIPE_FORMAT_L8_UNORM,
      PIPE_FORMAT_A8_UNORM,       PIPE_FORMAT_ETC1_RGB8,    PIPE_FORMAT_R8G8_UNORM,
      PIPE_FORMAT_R32G32_FLOAT,   PIPE_FORMAT_R16G16_SINT,  PIPE_FORMAT_R10G10B10A2_UINT,
   };
   const unsigned w = 17, h = 13;

   for (unsigned i = 0; i < ARRAY_LEN(formats); i++) {
      struct sgx544_tex_fmt f = fmt(formats[i]);
      unsigned ux = sgx544_tex_units_w(&f, w), uy = sgx544_tex_units_h(&f, h);
      size_t stride = (size_t)ux * f.unit_bytes, bytes = sgx544_tex_level_bytes(&f, w, h);
      uint8_t *lin = malloc(stride * uy), *back = calloc(stride * uy, 1), *dev = calloc(bytes, 1);

      for (size_t k = 0; k < stride * uy; k++)
         lin[k] = (uint8_t)(k * 7 + 3);
      sgx544_tex_encode_box(&f, w, h, dev, lin, stride, 0, 0, ~0u, ~0u);
      sgx544_tex_decode_box(&f, w, h, back, stride, dev, 0, 0, ~0u, ~0u);
      CHECK(!memcmp(lin, back, stride * uy), "format %d does not round-trip", formats[i]);
      free(lin);
      free(back);
      free(dev);
   }
}

/* the padding of an NPOT level holds the last column and row, so a clamped tap that reads it
 * reads the edge */
static void
test_pad_edge(void)
{
   struct sgx544_tex_fmt f = fmt(PIPE_FORMAT_L8_UNORM);
   const unsigned w = 3, h = 3, pw = 4, ph = 4;
   uint8_t lin[3 * 3], dev[4 * 4];

   for (unsigned i = 0; i < sizeof(lin); i++)
      lin[i] = (uint8_t)(i + 1);
   memset(dev, 0, sizeof(dev));
   sgx544_tex_encode_box(&f, w, h, dev, lin, w, 0, 0, w, h);
   for (unsigned y = 0; y < ph; y++)
      for (unsigned x = 0; x < pw; x++) {
         uint8_t want = lin[(y < h ? y : h - 1) * w + (x < w ? x : w - 1)];

         CHECK(dev[sgx544_tex_twiddle(x, y, pw, ph)] == want, "texel (%u,%u): %u, want %u", x, y,
               dev[sgx544_tex_twiddle(x, y, pw, ph)], want);
      }
}

/* RGB888 is RGBX in memory, with X written 0xff */
static void
test_rgbx(void)
{
   struct sgx544_tex_fmt f = fmt(PIPE_FORMAT_R8G8B8X8_UNORM);
   uint8_t lin[2 * 2 * BYTES_RGBA], dev[2 * 2 * BYTES_RGBA];

   memset(lin, 0x11, sizeof(lin));
   memset(dev, 0, sizeof(dev));
   sgx544_tex_encode_box(&f, 2, 2, dev, lin, 2 * BYTES_RGBA, 0, 0, 2, 2);
   for (unsigned t = 0; t < 4; t++)
      CHECK(dev[t * BYTES_RGBA] == 0x11 && dev[t * BYTES_RGBA + 3] == 0xff,
            "texel %u: %02x ... %02x", t, dev[t * BYTES_RGBA], dev[t * BYTES_RGBA + 3]);
}

/* ETC1: 8 bytes a 4 x 4 block, each 32-bit half's four bytes reversed, the
 * blocks twiddled over the block grid (block (bx, by) at index y0 x0 y1 x1) */
static void
test_etc1(void)
{
   struct sgx544_tex_fmt f = fmt(PIPE_FORMAT_ETC1_RGB8);
   const unsigned w = 16, h = 8; /* a 4 x 2 grid of blocks, padded 4 x 2 */
   uint8_t lin[4 * 2 * 8], dev[4 * 2 * 8];

   CHECK(sgx544_tex_units_w(&f, w) == 4 && sgx544_tex_units_h(&f, h) == 2, "block grid");
   CHECK(sgx544_tex_level_bytes(&f, w, h) == sizeof(dev), "level bytes");
   /* a level of 1 x 1 is one block */
   CHECK(sgx544_tex_level_bytes(&f, 1, 1) == 8, "1x1 level");
   for (unsigned i = 0; i < sizeof(lin); i++)
      lin[i] = (uint8_t)i;
   memset(dev, 0xee, sizeof(dev));
   sgx544_tex_encode_box(&f, w, h, dev, lin, 4 * 8, 0, 0, w, h);
   for (unsigned by = 0; by < 2; by++) {
      for (unsigned bx = 0; bx < 4; bx++) {
         const uint8_t *in = lin + by * 4 * 8 + bx * 8;
         const uint8_t *out = dev + sgx544_tex_twiddle(bx, by, 4, 2) * 8;
         const uint8_t want[8] = {in[3], in[0], in[1], in[2], in[7], in[6], in[5], in[4]}; /* red and blue swapped, then reversed */

         CHECK(!memcmp(out, want, 8), "block (%u,%u) at %zu", bx, by,
               sgx544_tex_twiddle(bx, by, 4, 2));
      }
   }
   /* blocks (0,0) (0,1) (1,0) (1,1) are indices 0 1 2 3 in a 2-block square */
   CHECK(sgx544_tex_twiddle(0, 1, 4, 2) == 1 && sgx544_tex_twiddle(1, 0, 4, 2) == 2,
         "y lowest over blocks");
   CHECK(sgx544_tex_twiddle(2, 0, 4, 2) == 4, "the second square of blocks");
}

/* T0 to T3 of the scenes round 45 quotes */
struct words_case {
   const char *name;
   enum pipe_format format;
   unsigned w, h;
   struct sgx544_tex_state s;
   uint32_t t0, t1, t3;
};

#define STATE(ws, wt, mn, mg, mip, mips) \
   {.wrap_s = (ws), .wrap_t = (wt), .min_linear = (mn), .mag_linear = (mg), \
    .mip_filter = (mip), .mipmapped = (mips)}

#define STATE_CUBE(ws, wt, mn, mg, mip, mips) \
   {.wrap_s = (ws), .wrap_t = (wt), .min_linear = (mn), .mag_linear = (mg), \
    .mip_filter = (mip), .mipmapped = (mips), .cube = true}

#define BASE_VA 0x1009c000u

static void
test_words(void)
{
   static const struct words_case cases[] = {
      /* the base scene: 16 x 16 RGBA8888, NEAREST, CLAMP_TO_EDGE, no mips */
      {"base", PIPE_FORMAT_R8G8B8A8_UNORM, 16, 16,
       STATE(PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_CLAMP_TO_EDGE, 0, 0, PIPE_TEX_MIPFILTER_NONE, 0),
       0x07fe0090, 0x0c00f00f, 0x00002000},
      {"linear", PIPE_FORMAT_R8G8B8A8_UNORM, 16, 16,
       STATE(PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_CLAMP_TO_EDGE, 1, 1, PIPE_TEX_MIPFILTER_NONE, 0),
       0x07fe1490, 0x0c00f00f, 0x00002000},
      {"mirror", PIPE_FORMAT_R8G8B8A8_UNORM, 16, 16,
       STATE(PIPE_TEX_WRAP_MIRROR_REPEAT, PIPE_TEX_WRAP_MIRROR_REPEAT, 0, 0, PIPE_TEX_MIPFILTER_NONE, 0),
       0x07fe0048, 0x0c00f00f, 0x00002000},
      {"repeat", PIPE_FORMAT_R8G8B8A8_UNORM, 16, 16,
       STATE(PIPE_TEX_WRAP_REPEAT, PIPE_TEX_WRAP_REPEAT, 0, 0, PIPE_TEX_MIPFILTER_NONE, 0),
       0x07fe0000, 0x0c00f00f, 0x00002000},
      /* S REPEAT with T CLAMP gives 0x10 */
      {"s repeat, t clamp", PIPE_FORMAT_R8G8B8A8_UNORM, 16, 16,
       STATE(PIPE_TEX_WRAP_REPEAT, PIPE_TEX_WRAP_CLAMP_TO_EDGE, 0, 0, PIPE_TEX_MIPFILTER_NONE, 0),
       0x07fe0010, 0x0c00f00f, 0x00002000},
      {"nearest mip nearest", PIPE_FORMAT_R8G8B8A8_UNORM, 16, 16,
       STATE(PIPE_TEX_WRAP_REPEAT, PIPE_TEX_WRAP_REPEAT, 0, 0, PIPE_TEX_MIPFILTER_NEAREST, 1),
       0x07f80000, 0x0c00f00f, 0x00002000},
      {"linear mip linear, mag linear", PIPE_FORMAT_R8G8B8A8_UNORM, 16, 16,
       STATE(PIPE_TEX_WRAP_REPEAT, PIPE_TEX_WRAP_REPEAT, 1, 1, PIPE_TEX_MIPFILTER_LINEAR, 1),
       0x07f81600, 0x0c00f00f, 0x00002000},
      /* a mipmapped texture with min NEAREST keeps the no-mips word */
      {"chain, min nearest", PIPE_FORMAT_R8G8B8A8_UNORM, 16, 16,
       STATE(PIPE_TEX_WRAP_REPEAT, PIPE_TEX_WRAP_REPEAT, 0, 0, PIPE_TEX_MIPFILTER_NONE, 1),
       0x07fe0000, 0x0c00f00f, 0x00002000},
      /* real sizes, not the padded ones */
      {"17x13", PIPE_FORMAT_R8G8B8A8_UNORM, 17, 13,
       STATE(PIPE_TEX_WRAP_REPEAT, PIPE_TEX_WRAP_REPEAT, 0, 0, PIPE_TEX_MIPFILTER_NONE, 0),
       0x07fe0000, 0x0c01000c, 0x00002000},
      {"100x30", PIPE_FORMAT_R8G8B8A8_UNORM, 100, 30,
       STATE(PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_CLAMP_TO_EDGE, 0, 0, PIPE_TEX_MIPFILTER_NONE, 0),
       0x07fe0090, 0x0c06301d, 0x00002000},
      /* cube maps (round 47): T1's layout 2, the rest as for 2D */
      {"cube 32", PIPE_FORMAT_R8G8B8A8_UNORM, 32, 32,
       STATE_CUBE(PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_CLAMP_TO_EDGE, 0, 0, PIPE_TEX_MIPFILTER_NONE, 0),
       0x07fe0090, 0x4c01f01f, 0x00002000},
      {"cube 64", PIPE_FORMAT_R8G8B8A8_UNORM, 64, 64,
       STATE_CUBE(PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_CLAMP_TO_EDGE, 0, 0, PIPE_TEX_MIPFILTER_NONE, 0),
       0x07fe0090, 0x4c03f03f, 0x00002000},
      {"cube 32 mag linear", PIPE_FORMAT_R8G8B8A8_UNORM, 32, 32,
       STATE_CUBE(PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_CLAMP_TO_EDGE, 0, 1, PIPE_TEX_MIPFILTER_NONE, 0),
       0x07fe1090, 0x4c01f01f, 0x00002000},
      {"cube 32 mips linear", PIPE_FORMAT_R8G8B8A8_UNORM, 32, 32,
       STATE_CUBE(PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_CLAMP_TO_EDGE, 1, 1, PIPE_TEX_MIPFILTER_LINEAR, 1),
       0x07f81690, 0x4c01f01f, 0x00002000},
      /* the formats: T1 b24-28, T3 b28-30, T0 b31 */
      {"rgbx", PIPE_FORMAT_R8G8B8X8_UNORM, 16, 16,
       STATE(PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_CLAMP_TO_EDGE, 0, 0, PIPE_TEX_MIPFILTER_NONE, 0),
       0x07fe0090, 0x0c00f00f, 0x00002000},
      {"565", PIPE_FORMAT_B5G6R5_UNORM, 16, 16,
       STATE(PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_CLAMP_TO_EDGE, 0, 0, PIPE_TEX_MIPFILTER_NONE, 0),
       0x07fe0090, 0x0500f00f, 0x10002000},
      {"4444", PIPE_FORMAT_B4G4R4A4_UNORM, 16, 16,
       STATE(PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_CLAMP_TO_EDGE, 0, 0, PIPE_TEX_MIPFILTER_NONE, 0),
       0x07fe0090, 0x0200f00f, 0x10002000},
      {"5551", PIPE_FORMAT_B5G5R5A1_UNORM, 16, 16,
       STATE(PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_CLAMP_TO_EDGE, 0, 0, PIPE_TEX_MIPFILTER_NONE, 0),
       0x07fe0090, 0x0400f00f, 0x10002000},
      {"la88", PIPE_FORMAT_L8A8_UNORM, 16, 16,
       STATE(PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_CLAMP_TO_EDGE, 0, 0, PIPE_TEX_MIPFILTER_NONE, 0),
       0x07fe0090, 0x0700f00f, 0x20002000},
      {"l8", PIPE_FORMAT_L8_UNORM, 16, 16,
       STATE(PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_CLAMP_TO_EDGE, 0, 0, PIPE_TEX_MIPFILTER_NONE, 0),
       0x07fe0090, 0x0000f00f, 0x50002000},
      {"a8", PIPE_FORMAT_A8_UNORM, 16, 16,
       STATE(PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_CLAMP_TO_EDGE, 0, 0, PIPE_TEX_MIPFILTER_NONE, 0),
       0x07fe0090, 0x0000f00f, 0x60002000},
      {"etc1", PIPE_FORMAT_ETC1_RGB8, 16, 16,
       STATE(PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_CLAMP_TO_EDGE, 0, 0, PIPE_TEX_MIPFILTER_NONE, 0),
       0x87fe0090, 0x0400f00f, 0x00002000},
   };

   for (unsigned i = 0; i < ARRAY_LEN(cases); i++) {
      const struct words_case *c = &cases[i];
      struct sgx544_tex_fmt f = fmt(c->format);
      uint32_t t[SGX544_TEX_WORDS] = {0};

      CHECK(sgx544_tex_words_raw(&f, c->w, c->h, &c->s, BASE_VA, t), "%s: no words", c->name);
      CHECK(t[0] == c->t0, "%s: T0 %#x, want %#x", c->name, t[0], c->t0);
      CHECK(t[1] == c->t1, "%s: T1 %#x, want %#x", c->name, t[1], c->t1);
      CHECK(t[2] == BASE_VA, "%s: T2 %#x", c->name, t[2]);
      CHECK(t[3] == c->t3, "%s: T3 %#x, want %#x", c->name, t[3], c->t3);
   }
}

/* what has no word is refused */
static void
test_refused(void)
{
   struct sgx544_tex_fmt f = fmt(PIPE_FORMAT_R8G8B8A8_UNORM);
   struct sgx544_tex_state s =
      STATE(PIPE_TEX_WRAP_MIRROR_CLAMP_TO_BORDER, PIPE_TEX_WRAP_REPEAT, 0, 0, PIPE_TEX_MIPFILTER_NONE, 0);
   uint32_t t[SGX544_TEX_WORDS];

   CHECK(!sgx544_tex_words_raw(&f, 16, 16, &s, BASE_VA, t), "a mirrored border clamp has a word");
   s.wrap_s = PIPE_TEX_WRAP_REPEAT;
   CHECK(!sgx544_tex_words_raw(&f, SGX544_T1_SIZE_MAX + 1, 16, &s, BASE_VA, t),
         "a size past T1 has a word");
   CHECK(sgx544_tex_words_raw(&f, SGX544_T1_SIZE_MAX, 16, &s, BASE_VA, t), "4096 wide has none");
   CHECK(sgx544_tex_format(PIPE_FORMAT_B8G8R8A8_UNORM, NULL), "BGRA8 is read as its bytes are");
   CHECK(sgx544_tex_bgr_order(PIPE_FORMAT_B8G8R8A8_UNORM) && !sgx544_tex_bgr_order(PIPE_FORMAT_B5G6R5_UNORM) &&
         !sgx544_tex_bgr_order(PIPE_FORMAT_B5G5R5A1_UNORM) && !sgx544_tex_bgr_order(PIPE_FORMAT_B4G4R4A4_UNORM) &&
         sgx544_tex_bgr_order(PIPE_FORMAT_ETC1_RGB8) && !sgx544_tex_bgr_order(PIPE_FORMAT_L8A8_UNORM) &&
         !sgx544_tex_bgr_order(PIPE_FORMAT_A8_UNORM) && !sgx544_tex_bgr_order(PIPE_FORMAT_R8G8B8A8_UNORM),
         "which formats return blue first");
   CHECK(sgx544_tex_raw_is_color(PIPE_FORMAT_B8G8R8A8_UNORM) && sgx544_tex_raw_is_color(PIPE_FORMAT_L8_UNORM) &&
         sgx544_tex_raw_is_color(PIPE_FORMAT_L8A8_UNORM) && sgx544_tex_raw_is_color(PIPE_FORMAT_A8_UNORM) &&
         !sgx544_tex_raw_is_color(PIPE_FORMAT_R8G8B8A8_UNORM) &&
         !sgx544_tex_raw_is_color(PIPE_FORMAT_B5G6R5_UNORM) &&
         !sgx544_tex_raw_is_color(PIPE_FORMAT_R8G8B8X8_UNORM),
         "which formats a plain read may pass through");
   CHECK(!sgx544_tex_format(PIPE_FORMAT_Z16_UNORM, NULL) && sgx544_tex_format(PIPE_FORMAT_Z32_FLOAT, NULL),
         "24-bit depth is a texture here, and float depth stored as it; 16-bit is not");
}

/* an sRGB format has its linear twin's texture words; the shader decodes the
 * sample (nir_lower_tex's lower_srgb), and the channel order is the twin's */
static void
test_srgb_formats(void)
{
   static const struct {
      enum pipe_format srgb, linear;
   } pairs[] = {
      {PIPE_FORMAT_R8G8B8A8_SRGB, PIPE_FORMAT_R8G8B8A8_UNORM},
      {PIPE_FORMAT_B8G8R8A8_SRGB, PIPE_FORMAT_B8G8R8A8_UNORM},
      {PIPE_FORMAT_R8G8B8X8_SRGB, PIPE_FORMAT_R8G8B8X8_UNORM},
      {PIPE_FORMAT_B8G8R8X8_SRGB, PIPE_FORMAT_B8G8R8X8_UNORM},
      {PIPE_FORMAT_L8_SRGB, PIPE_FORMAT_L8_UNORM},
      {PIPE_FORMAT_L8A8_SRGB, PIPE_FORMAT_L8A8_UNORM},
   };

   for (unsigned i = 0; i < ARRAY_LEN(pairs); i++) {
      struct sgx544_tex_fmt s = fmt(pairs[i].srgb);
      struct sgx544_tex_fmt l = fmt(pairs[i].linear);

      CHECK(s.t1_format == l.t1_format && s.t3_select == l.t3_select &&
               s.etc1 == l.etc1 && s.force_alpha == l.force_alpha &&
               s.unit_bytes == l.unit_bytes && s.block_w == l.block_w &&
               s.block_h == l.block_h,
            "sRGB format %d does not match its linear twin", pairs[i].srgb);
      CHECK(sgx544_tex_bgr_order(pairs[i].srgb) == sgx544_tex_bgr_order(pairs[i].linear),
            "sRGB format %d's channel order", pairs[i].srgb);
      CHECK(sgx544_tex_raw_is_color(pairs[i].srgb) ==
               sgx544_tex_raw_is_color(pairs[i].linear),
            "sRGB format %d's plain-read order", pairs[i].srgb);
   }
   CHECK(sgx544_tex_bgr_order(PIPE_FORMAT_B8G8R8A8_SRGB) &&
            !sgx544_tex_bgr_order(PIPE_FORMAT_R8G8B8A8_SRGB),
         "sRGB 8888 channel order");
   CHECK(sgx544_tex_raw_is_color(PIPE_FORMAT_L8_SRGB) &&
            sgx544_tex_raw_is_color(PIPE_FORMAT_L8A8_SRGB),
         "sRGB luminance's plain read");
}

/* the same words from gallium's state: a 16 x 16 texture with 5 levels, a
 * view of all of them and of the last 3 (the view's first level sets the size) */
static void
test_pipe_state(void)
{
   struct pipe_resource res = {
      .format = PIPE_FORMAT_R8G8B8A8_UNORM, .width0 = 16, .height0 = 16, .depth0 = 1,
      .array_size = 1, .last_level = 4, .target = PIPE_TEXTURE_2D,
   };
   struct pipe_sampler_view view = {.texture = &res, .format = PIPE_FORMAT_R8G8B8A8_UNORM,
                                    .target = PIPE_TEXTURE_2D};
   struct pipe_sampler_state ss = {
      .wrap_s = PIPE_TEX_WRAP_REPEAT, .wrap_t = PIPE_TEX_WRAP_REPEAT,
      .min_img_filter = PIPE_TEX_FILTER_LINEAR, .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
      .min_mip_filter = PIPE_TEX_MIPFILTER_LINEAR,
      .max_lod = PIPE_MAX_TEXTURE_LEVELS,
   };
   uint32_t t[SGX544_TEX_WORDS];

   view.u.tex.first_level = 0;
   view.u.tex.last_level = 4;
   CHECK(sgx544_tex_words(&view, &ss, BASE_VA, t), "no words");
   CHECK(t[0] == 0x07f81600 && t[1] == 0x0c00f00f, "T0 %#x T1 %#x", t[0], t[1]);
   /* a view or a MAX_LOD that stops short: its last level, from T1's */
   view.u.tex.last_level = 3;
   CHECK(sgx544_tex_words(&view, &ss, BASE_VA, t) && FIELD_GET(SGX544_T0_LAST_LEVEL_MASK, t[0]) == 3 &&
            FIELD_GET(SGX544_T0_LOD_BIAS_MASK, t[0]) == SGX544_T0_LOD_BIAS_VAL_NONE,
         "MAX_LEVEL 3: T0 %#x", t[0]);
   view.u.tex.first_level = 1;
   CHECK(sgx544_tex_words(&view, &ss, BASE_VA, t) && FIELD_GET(SGX544_T0_LAST_LEVEL_MASK, t[0]) == 2,
         "BASE_LEVEL 1, MAX_LEVEL 3: T0 %#x", t[0]);
   view.u.tex.first_level = 0;
   view.u.tex.last_level = 4;
   static const struct {
      float max_lod;
      enum pipe_tex_mipfilter mip;
      bool fits;
      unsigned last;
   } lods[] = {
      {2.0f, PIPE_TEX_MIPFILTER_LINEAR, true, 2},
      {2.5f, PIPE_TEX_MIPFILTER_LINEAR, false, SGX544_T0_LAST_LEVEL_VAL_MAX}, /* the program's */
      {2.5f, PIPE_TEX_MIPFILTER_NEAREST, true, 2},
      {2.6f, PIPE_TEX_MIPFILTER_NEAREST, true, 3},
      {0.5f, PIPE_TEX_MIPFILTER_NEAREST, true, SGX544_T0_LAST_LEVEL_VAL_NO_MIPS},
      {0.0f, PIPE_TEX_MIPFILTER_LINEAR, true, SGX544_T0_LAST_LEVEL_VAL_NO_MIPS},
   };
   for (unsigned i = 0; i < ARRAY_SIZE(lods); i++) {
      ss.max_lod = lods[i].max_lod;
      ss.min_mip_filter = lods[i].mip;
      CHECK(sgx544_tex_words(&view, &ss, BASE_VA, t) && sgx544_tex_max_lod_fits(&view, &ss) == lods[i].fits &&
               FIELD_GET(SGX544_T0_LAST_LEVEL_MASK, t[0]) == lods[i].last,
            "MAX_LOD %.1f: T0 %#x", lods[i].max_lod, t[0]);
   }
   ss.max_lod = PIPE_MAX_TEXTURE_LEVELS;
   ss.min_mip_filter = PIPE_TEX_MIPFILTER_LINEAR;
   /* one level: no mipmaps whatever the filter */
   view.u.tex.last_level = 0;
   CHECK(sgx544_tex_words(&view, &ss, BASE_VA, t), "no words");
   CHECK(t[0] == 0x07fe1400, "one level: T0 %#x", t[0]);
   /* from level 2: the 4 x 4 size */
   view.u.tex.first_level = 2;
   view.u.tex.last_level = 4;
   CHECK(sgx544_tex_words(&view, &ss, BASE_VA, t), "no words");
   CHECK(t[1] == 0x0c003003, "level 2: T1 %#x", t[1]);
}

/* a 24-bit depth texture: its word read as an 8888 texel, B, G, R, A (the depth's bytes from
 * low to high), never filtered: LINEAR and the LINEAR mip filter become NEAREST */
static void
test_z24(void)
{
   struct pipe_resource res = {
      .format = PIPE_FORMAT_Z24X8_UNORM, .width0 = 16, .height0 = 16, .depth0 = 1,
      .array_size = 1, .last_level = 4, .target = PIPE_TEXTURE_2D,
   };
   struct pipe_sampler_view view = {.texture = &res, .format = PIPE_FORMAT_Z24X8_UNORM,
                                    .target = PIPE_TEXTURE_2D};
   struct pipe_sampler_state lin = {
      .wrap_s = PIPE_TEX_WRAP_REPEAT, .wrap_t = PIPE_TEX_WRAP_REPEAT,
      .min_img_filter = PIPE_TEX_FILTER_LINEAR, .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
      .min_mip_filter = PIPE_TEX_MIPFILTER_LINEAR,
   };
   struct pipe_sampler_state near = lin;
   struct sgx544_tex_fmt f, rgba;
   uint32_t t[SGX544_TEX_WORDS], tn[SGX544_TEX_WORDS];

   CHECK(sgx544_tex_format(PIPE_FORMAT_Z24X8_UNORM, &f) &&
         sgx544_tex_format(PIPE_FORMAT_Z24_UNORM_S8_UINT, NULL) &&
         sgx544_tex_format(PIPE_FORMAT_B8G8R8A8_UNORM, &rgba) && !memcmp(&f, &rgba, sizeof(f)),
         "Z24 has the 8888 words");
   CHECK(sgx544_tex_is_z24(PIPE_FORMAT_Z24X8_UNORM) && sgx544_tex_is_z24(PIPE_FORMAT_Z24_UNORM_S8_UINT) &&
         !sgx544_tex_is_z24(PIPE_FORMAT_B8G8R8A8_UNORM), "which formats are 24-bit depth");
   CHECK(sgx544_tex_bgr_order(PIPE_FORMAT_Z24X8_UNORM), "Z24 reads as B, G, R, A");
   CHECK(sgx544_tex_format(PIPE_FORMAT_R16G16B16A16_FLOAT, &f) && f.unit_bytes == 8 &&
         sgx544_tex_format(PIPE_FORMAT_L16A16_FLOAT, &f) && f.unit_bytes == 4 &&
         sgx544_tex_format(PIPE_FORMAT_L16_FLOAT, &f) && f.unit_bytes == 2 &&
         sgx544_tex_format(PIPE_FORMAT_A16_FLOAT, &f) && f.unit_bytes == 2,
         "the half-float texel sizes");
   CHECK(sgx544_tex_is_float(PIPE_FORMAT_R16G16B16A16_FLOAT) &&
         !sgx544_tex_is_float(PIPE_FORMAT_B8G8R8A8_UNORM), "which formats are half floats");
   near.min_img_filter = near.mag_img_filter = PIPE_TEX_FILTER_NEAREST;
   near.min_mip_filter = PIPE_TEX_MIPFILTER_NEAREST;
   view.u.tex.last_level = 4;
   CHECK(sgx544_tex_words(&view, &lin, BASE_VA, t) && sgx544_tex_words(&view, &near, BASE_VA, tn),
         "no words");
   CHECK(!memcmp(t, tn, sizeof(t)), "LINEAR on depth: T0 %#x, NEAREST T0 %#x", t[0], tn[0]);
}

/* the sampler view swizzle: an X8 color format's X byte reads as alpha in the sampler, and
 * the view swizzle replaces it with 1; alpha formats and an explicit view swizzle pass through */
static void
test_view_swizzle(void)
{
   static const uint8_t xyzw[4] = {PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z,
                                   PIPE_SWIZZLE_W};
   static const uint8_t zyxw[4] = {PIPE_SWIZZLE_Z, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_X,
                                   PIPE_SWIZZLE_W};
   static const uint8_t xyza1[4] = {PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z,
                                    PIPE_SWIZZLE_1};
   uint16_t sw = 0;

   CHECK(!sgx544_tex_view_swizzle(PIPE_FORMAT_B8G8R8A8_UNORM, xyzw, &sw), "BGRA8 XYZW swizzle %#x", sw);
   CHECK(!sgx544_tex_view_swizzle(PIPE_FORMAT_R8G8B8A8_UNORM, xyzw, &sw), "RGBA8 XYZW swizzle %#x", sw);
   CHECK(sgx544_tex_view_swizzle(PIPE_FORMAT_B8G8R8X8_UNORM, xyzw, &sw), "BGRX8 XYZW has no swizzle");
   CHECK(sw == (0x8000u | PIPE_SWIZZLE_X | PIPE_SWIZZLE_Y << 3 | PIPE_SWIZZLE_Z << 6 |
                PIPE_SWIZZLE_1 << 9),
         "BGRX8 XYZW swizzle %#x", sw);
   CHECK(sgx544_tex_view_swizzle(PIPE_FORMAT_R8G8B8X8_UNORM, xyzw, &sw), "RGBX8 XYZW has no swizzle");
   CHECK(sw == (0x8000u | PIPE_SWIZZLE_X | PIPE_SWIZZLE_Y << 3 | PIPE_SWIZZLE_Z << 6 |
                PIPE_SWIZZLE_1 << 9),
         "RGBX8 XYZW swizzle %#x", sw);
   CHECK(sgx544_tex_view_swizzle(PIPE_FORMAT_B8G8R8X8_UNORM, zyxw, &sw), "BGRX8 ZYXW has no swizzle");
   CHECK(sw == (0x8000u | PIPE_SWIZZLE_Z | PIPE_SWIZZLE_Y << 3 | PIPE_SWIZZLE_X << 6 |
                PIPE_SWIZZLE_1 << 9),
         "BGRX8 ZYXW swizzle %#x", sw);
   CHECK(sgx544_tex_view_swizzle(PIPE_FORMAT_B8G8R8X8_UNORM, xyza1, &sw), "BGRX8 XYZ1 has no swizzle");
   CHECK(sw == (0x8000u | PIPE_SWIZZLE_X | PIPE_SWIZZLE_Y << 3 | PIPE_SWIZZLE_Z << 6 |
                PIPE_SWIZZLE_1 << 9),
         "BGRX8 XYZ1 swizzle %#x", sw);
}

/* signed bytes: half floats in the sampled copy, -127 and -128 both -1, and a box that starts inside
 * the level takes its own texels */
static void
test_snorm8(void)
{
#define HALF_ONE      0x3c00u
#define HALF_NEG_ONE  0xbc00u
   static const int8_t lin[2 * 2 * 2] = {127, -127, -128, 0, 0, 127, 127, 127};
   static const uint16_t want[2 * 2 * 2] = {HALF_ONE, HALF_NEG_ONE, HALF_NEG_ONE, 0,
                                            0, HALF_ONE, HALF_ONE, HALF_ONE};
   struct sgx544_tex_fmt f = fmt(PIPE_FORMAT_R8G8_SNORM);
   uint16_t dev[2 * 2 * 2];

   memset(dev, 0, sizeof(dev));
   CHECK(sgx544_tex_level_bytes(&f, 2, 2) == sizeof(dev), "RG8_SNORM 2x2: %zu bytes",
         sgx544_tex_level_bytes(&f, 2, 2));
   sgx544_tex_encode_box(&f, 2, 2, (uint8_t *)dev, (const uint8_t *)lin, 2 * 2, 0, 0, 2, 2);
   for (unsigned y = 0; y < 2; y++)
      for (unsigned x = 0; x < 2; x++)
         for (unsigned c = 0; c < 2; c++) {
            const uint16_t got = dev[sgx544_tex_twiddle(x, y, 2, 2) * 2 + c];

            CHECK(got == want[(y * 2 + x) * 2 + c], "texel (%u,%u).%u: %04x, want %04x", x, y, c, got,
                  want[(y * 2 + x) * 2 + c]);
         }
   memset(dev, 0, sizeof(dev));
   sgx544_tex_encode_box(&f, 2, 2, (uint8_t *)dev, (const uint8_t *)lin, 2 * 2, 1, 1, 2, 2);
   CHECK(dev[sgx544_tex_twiddle(1, 1, 2, 2) * 2] == HALF_ONE && !dev[0] && !dev[1],
         "a box of one texel: %04x, the first texel %04x %04x",
         dev[sgx544_tex_twiddle(1, 1, 2, 2) * 2], dev[0], dev[1]);
}

/* signed 16-bit norm: half floats in the sampled copy, and back; -32768 is -1 */
static void
test_snorm16(void)
{
   static const int16_t lin[2 * 1 * 2] = {32767, -32767, -32768, 0};
   static const uint16_t want[2 * 1 * 2] = {HALF_ONE, HALF_NEG_ONE, HALF_NEG_ONE, 0};
   struct sgx544_tex_fmt f = fmt(PIPE_FORMAT_R16G16_SNORM);
   uint16_t dev[2 * 1 * 2] = {0};

   sgx544_tex_encode_box(&f, 2, 1, (uint8_t *)dev, (const uint8_t *)lin, sizeof(lin), 0, 0, 2, 1);
   CHECK(!memcmp(dev, want, sizeof(dev)), "RG16_SNORM: %04x %04x %04x %04x", dev[0], dev[1], dev[2], dev[3]);
}

/* an sRGB texture st may render into: its resource keeps the bytes, a view that decodes reads a copy
 * of half floats, and one of the linear twin a copy of the bytes */
static void
test_srgb_copy(void)
{
   struct pipe_resource t = {.format = PIPE_FORMAT_B8G8R8A8_SRGB, .target = PIPE_TEXTURE_2D, .width0 = 4,
                             .height0 = 4, .depth0 = 1, .array_size = 1,
                             .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET};
   struct sgx544_tex_fmt f;

   sgx544_tex_set_srgb_half(true);
   CHECK(!sgx544_tex_srgb_half(&t) && sgx544_tex_copy_half(&t, t.format) &&
            !sgx544_tex_copy_half(&t, PIPE_FORMAT_B8G8R8A8_UNORM),
         "an sRGB target's copies");
   CHECK(sgx544_tex_copy_format(&t, true, &f) && f.unit_bytes == 8 && f.srgb_half == SGX544_SRGB_HALF_BGRA &&
            sgx544_tex_copy_format(&t, false, &f) && f.unit_bytes == 4 && !f.srgb_half,
         "their formats: %u bytes", f.unit_bytes);
   t.bind = PIPE_BIND_SAMPLER_VIEW;
   CHECK(sgx544_tex_srgb_half(&t) && !sgx544_tex_copy_half(&t, t.format), "one never a target is kept decoded");
   t.bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET | PIPE_BIND_SHARED;
   CHECK(!sgx544_tex_srgb_half(&t) && !sgx544_tex_copy_half(&t, t.format), "a shared one has its bytes");
   sgx544_tex_set_srgb_half(false);
}

/* the ES 3 formats' missing channels are 0, 0, 1; RG8's green is the sampler's alpha, for the
 * integer ones too, and every one of them is an ES 3 format */
static void
test_es3_swizzle(void)
{
   static const uint8_t xyzw[4] = {PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z,
                                   PIPE_SWIZZLE_W};
#define SWZ(r, g, b, a) \
   (0x8000u | PIPE_SWIZZLE_##r | PIPE_SWIZZLE_##g << 3 | PIPE_SWIZZLE_##b << 6 | PIPE_SWIZZLE_##a << 9)
   static const struct {
      enum pipe_format format;
      unsigned swz; /* 0: none */
      enum sgx544_int_texel kind;
      bool is_float;
   } cases[] = {
      {PIPE_FORMAT_R8_UNORM, SWZ(X, 0, 0, 1), SGX544_INT_TEXEL_NONE, false},
      {PIPE_FORMAT_R8G8_UNORM, SWZ(X, W, 0, 1), SGX544_INT_TEXEL_NONE, false},
      {PIPE_FORMAT_R16G16_FLOAT, SWZ(X, Y, 0, 1), SGX544_INT_TEXEL_NONE, true},
      {PIPE_FORMAT_R11G11B10_FLOAT, SWZ(X, Y, Z, 1), SGX544_INT_TEXEL_NONE, true},
      {PIPE_FORMAT_R10G10B10A2_UNORM, 0, SGX544_INT_TEXEL_NONE, true},
      {PIPE_FORMAT_R8G8B8A8_SNORM, 0, SGX544_INT_TEXEL_NONE, true},
      {PIPE_FORMAT_R16_UNORM, SWZ(X, 0, 0, 1), SGX544_INT_TEXEL_NONE, true},
      {PIPE_FORMAT_R16G16_SNORM, SWZ(X, Y, 0, 1), SGX544_INT_TEXEL_NONE, true},
      {PIPE_FORMAT_R8_UINT, SWZ(X, 0, 0, 1), SGX544_INT_TEXEL_U8, true},
      {PIPE_FORMAT_R8G8_SINT, SWZ(X, W, 0, 1), SGX544_INT_TEXEL_S8, true},
      {PIPE_FORMAT_R16G16_SINT, SWZ(X, Y, 0, 1), SGX544_INT_TEXEL_S16, true},
      {PIPE_FORMAT_R10G10B10A2_UINT, 0, SGX544_INT_TEXEL_U10_2, true},
   };

   for (unsigned i = 0; i < ARRAY_LEN(cases); i++) {
      const enum pipe_format f = cases[i].format;
      uint16_t sw = 0;

      sgx544_tex_view_swizzle(f, xyzw, &sw);
      CHECK(sw == cases[i].swz, "format %d: swizzle %#x, want %#x", f, sw, cases[i].swz);
      CHECK(sgx544_tex_is_es3(f), "format %d is not marked ES 3", f);
      CHECK(sgx544_tex_int_texel(f) == cases[i].kind, "format %d: kind %d", f, sgx544_tex_int_texel(f));
      CHECK(sgx544_tex_is_float(f) == cases[i].is_float, "format %d: read as F32 %d", f,
            sgx544_tex_is_float(f));
   }
}

/* a 2D array's layers: each a whole chain, on the next 2 KiB whatever its size */
static void
test_layer_stride(void)
{
   struct sgx544_tex_fmt l8 = fmt(PIPE_FORMAT_L8_UNORM), rgba = fmt(PIPE_FORMAT_R8G8B8A8_UNORM);

   CHECK(sgx544_tex_layer_stride(&l8, 4, 4, 2) == SGX544_ARRAY_LAYER_ALIGN, "a small chain: %#zx",
         sgx544_tex_layer_stride(&l8, 4, 4, 2));
   CHECK(sgx544_tex_layer_stride(&rgba, SIZE_32, SIZE_32, 0) == SIZE_32 * SIZE_32 * BYTES_RGBA,
         "32 x 32 without levels: %#zx", sgx544_tex_layer_stride(&rgba, SIZE_32, SIZE_32, 0));
   CHECK(sgx544_tex_layer_stride(&rgba, SIZE_32, SIZE_32, 5) ==
            ALIGN_POT(CHAIN32_BYTES, SGX544_ARRAY_LAYER_ALIGN),
         "the 32 x 32 chain: %#zx", sgx544_tex_layer_stride(&rgba, SIZE_32, SIZE_32, 5));
}

/* the layout and pitch of a linear 2D surface: layout 3 when the pitch is the width rounded
 * to 8 texels, layout 6 with the pitch otherwise; pitches it can't carry are refused */
static void
test_linear_layout(void)
{
   unsigned layout;

   CHECK(sgx544_tex_linear_layout(64, 64, &layout) && layout == SGX544_T1_LAYOUT_VAL_LINEAR,
         "64 wide, pitch 64: layout %u", layout);
   CHECK(sgx544_tex_linear_layout(40, 40, &layout) && layout == SGX544_T1_LAYOUT_VAL_LINEAR,
         "40 wide, pitch 40: layout %u", layout);
   CHECK(sgx544_tex_linear_layout(300, 304, &layout) && layout == SGX544_T1_LAYOUT_VAL_LINEAR,
         "300 wide, pitch 304 (align 8): layout %u", layout);
   CHECK(sgx544_tex_linear_layout(300, 320, &layout) && layout == SGX544_T1_LAYOUT_VAL_STRIDED,
         "300 wide, pitch 320 (our export's align 32): layout %u", layout);
   CHECK(sgx544_tex_linear_layout(64, 96, &layout) && layout == SGX544_T1_LAYOUT_VAL_STRIDED,
         "64 wide, pitch 96: layout %u", layout);
   CHECK(sgx544_tex_linear_layout(64, SGX544_STRIDED_PITCH_MAX_TEXELS, &layout) &&
            layout == SGX544_T1_LAYOUT_VAL_STRIDED,
         "the largest pitch T0 carries");
   CHECK(!sgx544_tex_linear_layout(64, 60, &layout), "a pitch below the width");
   CHECK(!sgx544_tex_linear_layout(64, 65, &layout), "a pitch not a multiple of 8");
   CHECK(!sgx544_tex_linear_layout(64, SGX544_STRIDED_PITCH_MAX_TEXELS + 8, &layout),
         "a pitch past T0's 13 bits");
   CHECK(!sgx544_tex_linear_layout(0, 64, &layout), "a zero width");
}

/* an imported strided 2D surface's texture words: 300 x 60 BGRX8 in an exported buffer with
 * 320-texel rows (layout 6, pitch 320), and the same width at the 8-texel pitch (layout 3).
 * LINEAR sets the mag filter bit; layout 6's pitch occupies b9-11 where min_linear would be,
 * so the min filter bit is part of the pitch there.  The X format's words are its alpha
 * twin's: the compiler's swizzle forces alpha to 1. */
static void
test_imported_strided(void)
{
   struct pipe_resource res = {
      .format = PIPE_FORMAT_B8G8R8X8_UNORM, .width0 = 300, .height0 = 60, .depth0 = 1,
      .array_size = 1, .last_level = 0, .target = PIPE_TEXTURE_2D,
   };
   struct pipe_sampler_view view = {
      .texture = &res, .format = PIPE_FORMAT_B8G8R8X8_UNORM, .target = PIPE_TEXTURE_2D,
   };
   struct pipe_sampler_state nearest = {
      .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE, .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      .min_img_filter = PIPE_TEX_FILTER_NEAREST, .mag_img_filter = PIPE_TEX_FILTER_NEAREST,
      .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
   };
   struct pipe_sampler_state linear = nearest;
   uint32_t t[SGX544_TEX_WORDS];
   unsigned layout;

   linear.min_img_filter = PIPE_TEX_FILTER_LINEAR;
   linear.mag_img_filter = PIPE_TEX_FILTER_LINEAR;
   view.u.tex.first_level = 0;
   view.u.tex.last_level = 0;
   CHECK(sgx544_tex_words(&view, &nearest, BASE_VA, t), "strided nearest: no words");
   CHECK(sgx544_tex_linear_layout(300, 320, &layout) && layout == SGX544_T1_LAYOUT_VAL_STRIDED,
         "300 wide, pitch 320 is layout %u", layout);
   sgx544_tex_set_layout(t, layout, 320);
   CHECK(t[0] == 0x004e0e90, "strided nearest T0 %#x", t[0]);
   CHECK(t[1] == 0xcc12b03b, "strided T1 %#x", t[1]);
   CHECK(t[2] == BASE_VA, "strided T2 %#x", t[2]);
   CHECK(t[3] == 0x00002000, "strided T3 %#x", t[3]);

   CHECK(sgx544_tex_words(&view, &linear, BASE_VA, t), "strided linear: no words");
   sgx544_tex_set_layout(t, SGX544_T1_LAYOUT_VAL_STRIDED, 320);
   CHECK(t[0] == 0x004e1e90, "strided linear T0 %#x", t[0]);
   CHECK(t[1] == 0xcc12b03b, "strided linear T1 %#x", t[1]);

   CHECK(sgx544_tex_linear_layout(300, 304, &layout) && layout == SGX544_T1_LAYOUT_VAL_LINEAR,
         "300 wide, pitch 304 is layout %u", layout);
   CHECK(sgx544_tex_words(&view, &linear, BASE_VA, t), "layout 3 linear: no words");
   sgx544_tex_set_layout(t, layout, 304);
   CHECK(t[0] == 0x07fe1490, "layout 3 linear T0 %#x", t[0]);
   CHECK(t[1] == 0x6c12b03b, "layout 3 linear T1 %#x", t[1]);

   res.format = view.format = PIPE_FORMAT_B8G8R8A8_UNORM;
   CHECK(sgx544_tex_words(&view, &nearest, BASE_VA, t), "alpha twin: no words");
   sgx544_tex_set_layout(t, SGX544_T1_LAYOUT_VAL_STRIDED, 320);
   CHECK(t[0] == 0x004e0e90 && t[1] == 0xcc12b03b && t[3] == 0x00002000,
         "alpha twin words T0 %#x T1 %#x T3 %#x", t[0], t[1], t[3]);
}

/* ---- the block encoder against the texel-by-texel one ---- */

#define RAND_SEED          0x2545f491u
#define SMALL_SIZE_MAX     20u  /* whole levels of every size up to here */
#define SMALL_BOX_SIZE_MAX 10u  /* every box of every size up to here */
#define STRIDE_EXTRA_BYTES 5u   /* source rows further apart than the level is wide */
#define GUARD_BYTES        64u  /* after the level: no write may reach them */
#define LARGE_BOXES        40u

static uint32_t rand_state = RAND_SEED;

static uint32_t
rnd(void)
{
   rand_state ^= rand_state << 13;
   rand_state ^= rand_state >> 17;
   rand_state ^= rand_state << 5;
   return rand_state;
}

static void
rnd_fill(uint8_t *p, size_t n)
{
   for (size_t i = 0; i < n; i++)
      p[i] = (uint8_t)(rnd() >> 11);
}

static unsigned long n_encodes;

/* the box by both encoders into the same random memory: every byte must agree, those outside the
 * box and after the level too */
static bool
same_box(const struct sgx544_tex_fmt *f, unsigned w, unsigned h, const uint8_t *lin, size_t stride,
         const uint8_t *before, uint8_t *a, uint8_t *b, unsigned x0, unsigned y0, unsigned x1,
         unsigned y1)
{
   size_t bytes = sgx544_tex_level_bytes(f, w, h) + GUARD_BYTES;

   memcpy(a, before, bytes);
   memcpy(b, before, bytes);
   sgx544_tex_encode_box_ref(f, w, h, a, lin, stride, x0, y0, x1, y1);
   sgx544_tex_encode_box(f, w, h, b, lin, stride, x0, y0, x1, y1);
   n_encodes++;
   return !memcmp(a, b, bytes);
}

/* a level of w x h: the whole of it, and all its boxes or n_boxes random ones */
static void
compare_level(enum pipe_format format, unsigned w, unsigned h, bool every_box, unsigned n_boxes)
{
   struct sgx544_tex_fmt f = fmt(format);
   size_t stride = (size_t)sgx544_tex_units_w(&f, w) * sgx544_tex_src_unit_bytes(&f) + STRIDE_EXTRA_BYTES;
   size_t lin_bytes = stride * sgx544_tex_units_h(&f, h);
   size_t bytes = sgx544_tex_level_bytes(&f, w, h) + GUARD_BYTES;
   uint8_t *lin = malloc(lin_bytes), *before = malloc(bytes), *a = malloc(bytes), *b = malloc(bytes);

   rnd_fill(lin, lin_bytes);
   rnd_fill(before, bytes);
   CHECK(same_box(&f, w, h, lin, stride, before, a, b, 0, 0, ~0u, ~0u), "format %d %ux%u", format, w, h);
   for (unsigned x0 = 0; every_box && x0 < w; x0++)
      for (unsigned y0 = 0; y0 < h; y0++)
         for (unsigned x1 = x0 + 1; x1 <= w; x1++)
            for (unsigned y1 = y0 + 1; y1 <= h; y1++)
               CHECK(same_box(&f, w, h, lin, stride, before, a, b, x0, y0, x1, y1),
                     "format %d %ux%u box %u,%u to %u,%u", format, w, h, x0, y0, x1, y1);
   for (unsigned i = 0; i < n_boxes; i++) {
      unsigned x0 = rnd() % w, y0 = rnd() % h;
      unsigned x1 = x0 + 1 + rnd() % (w - x0), y1 = y0 + 1 + rnd() % (h - y0);

      CHECK(same_box(&f, w, h, lin, stride, before, a, b, x0, y0, x1, y1),
            "format %d %ux%u box %u,%u to %u,%u", format, w, h, x0, y0, x1, y1);
   }
   /* a box of nothing writes nothing (the reference writes the padding again from itself) */
   memcpy(b, before, bytes);
   sgx544_tex_encode_box(&f, w, h, b, lin, stride, ALIGN_POT(w, f.block_w), 0, w, h);
   sgx544_tex_encode_box(&f, w, h, b, lin, stride, 0, ALIGN_POT(h, f.block_h), w, h);
   CHECK(!memcmp(b, before, bytes), "format %d %ux%u: an empty box wrote", format, w, h);
   free(lin);
   free(before);
   free(a);
   free(b);
}

/* the mip chains of a texture's faces, each level at its offset, by both encoders */
static void
compare_chains(enum pipe_format format, unsigned w0, unsigned h0, unsigned faces)
{
   struct sgx544_tex_fmt f = fmt(format);
   unsigned last = 0;

   while ((w0 >> last) > 1 || (h0 >> last) > 1)
      last++;

   size_t face_stride = sgx544_tex_face_stride(&f, w0, h0, last), bytes = faces * face_stride;
   uint8_t *a = malloc(bytes), *b = malloc(bytes);

   rnd_fill(a, bytes);
   memcpy(b, a, bytes);
   for (unsigned face = 0; face < faces; face++)
      for (unsigned l = 0; l <= last; l++) {
         unsigned w = (w0 >> l) ? w0 >> l : 1, h = (h0 >> l) ? h0 >> l : 1;
         size_t stride = (size_t)sgx544_tex_units_w(&f, w) * sgx544_tex_src_unit_bytes(&f);
         size_t off = face * face_stride + sgx544_tex_level_offset(&f, w0, h0, l);
         uint8_t *lin = malloc(stride * sgx544_tex_units_h(&f, h));

         rnd_fill(lin, stride * sgx544_tex_units_h(&f, h));
         sgx544_tex_encode_box_ref(&f, w, h, a + off, lin, stride, 0, 0, ~0u, ~0u);
         sgx544_tex_encode_box(&f, w, h, b + off, lin, stride, 0, 0, ~0u, ~0u);
         n_encodes++;
         free(lin);
      }
   CHECK(!memcmp(a, b, bytes), "format %d %ux%u, %u faces, %u levels", format, w0, h0, faces, last + 1);
   free(a);
   free(b);
}

static void
test_encoders_agree(void)
{
   static const struct {
      unsigned w, h;
   } large[] = {{64, 64},   {256, 256}, {100, 30}, {30, 100},  {257, 129}, {129, 257}, {1024, 8},
                {8, 1024}, {4096, 1},  {1, 4096}, {4096, 3},  {2, 2048},  {333, 77},  {4095, 5}};
   unsigned n_formats = 0;

   for (unsigned fo = 0; fo < PIPE_FORMAT_COUNT; fo++) {
      if (!sgx544_tex_format(fo, NULL))
         continue;
      n_formats++;
      for (unsigned w = 1; w <= SMALL_SIZE_MAX; w++)
         for (unsigned h = 1; h <= SMALL_SIZE_MAX; h++)
            compare_level(fo, w, h, w <= SMALL_BOX_SIZE_MAX && h <= SMALL_BOX_SIZE_MAX,
                          LARGE_BOXES);
      for (unsigned i = 0; i < ARRAY_LEN(large); i++)
         compare_level(fo, large[i].w, large[i].h, false, LARGE_BOXES);
      compare_chains(fo, 64, 64, SGX544_CUBE_FACES);
      compare_chains(fo, 16, 16, SGX544_CUBE_FACES);
      compare_chains(fo, 37, 37, SGX544_CUBE_FACES);
      compare_chains(fo, 256, 256, 1);
      compare_chains(fo, 100, 30, 1);
      compare_chains(fo, 5, 300, 1);
   }
   /* (the half floats and the depth formats are in the table this walks) */
   static const enum pipe_format named[] = {
      PIPE_FORMAT_R16G16B16A16_FLOAT, PIPE_FORMAT_L16A16_FLOAT, PIPE_FORMAT_L16_FLOAT,
      PIPE_FORMAT_A16_FLOAT,          PIPE_FORMAT_Z24X8_UNORM,  PIPE_FORMAT_Z24_UNORM_S8_UINT,
   };
   for (unsigned i = 0; i < ARRAY_LEN(named); i++)
      CHECK(sgx544_tex_format(named[i], NULL), "format %d has no word", named[i]);
   CHECK(n_formats >= 23, "%u formats", n_formats);
   printf("block encoder: %lu encodes of %u formats compared\n", n_encodes, n_formats);
}

#define SLICES_SIDE_MAX 128u
#define SLICES_PAGED_SIDE 256u
#define SLICES_W 5u
#define SLICES_H 3u
#define SLICES_D 7u

/* a 3D texture's slices as tiles: every size up to 128 on a side has a grid, the largest no more
 * than 2048 x 2048; and each tile, its gutter too, holds its slice's texels, the gutter the
 * opposite edge's, whether the slice is written at once or a texel at a time */
static void
test_slices(void)
{
   struct sgx544_tex_fmt f = fmt(PIPE_FORMAT_R8G8B8A8_UNORM);
   struct sgx_slices s;
   uint32_t src[SLICES_H][SLICES_W];

   for (unsigned w = 1; w <= SLICES_SIDE_MAX; w++)
      for (unsigned d = 1; d <= SLICES_SIDE_MAX; d++)
         CHECK(sgx544_tex_slice_grid(w, SLICES_SIDE_MAX, d, SGX_SLICE_LEVELS_MAX, &s) && s.cols * s.rows >= d &&
                  sgx544_tex_slices_w(&s) <= SGX544_T1_SIZE_MAX &&
                  sgx544_tex_slices_h(&s) <= SGX544_T1_SIZE_MAX,
               "no grid for %u x %u x %u", w, SLICES_SIDE_MAX, d);
   sgx544_tex_slice_grid(SLICES_SIDE_MAX, SLICES_SIDE_MAX, SLICES_SIDE_MAX, SGX_SLICE_LEVELS_MAX, &s);
   CHECK(sgx544_tex_slices_bytes(&f, &s) == 2048u * 2048u * BYTES_RGBA, "128 cubed takes %zu bytes",
         sgx544_tex_slices_bytes(&f, &s));
   CHECK(s.pages == 1, "128 cubed is on %u pages", s.pages);
   for (unsigned levels = 1; levels <= SGX_SLICE_LEVELS_MAX; levels++)
      CHECK(sgx544_tex_slice_grid(SLICES_PAGED_SIDE, SLICES_PAGED_SIDE, SLICES_PAGED_SIDE, levels, &s) &&
               s.pages > 1 && s.cols * sgx_slices_level_rows(&s, 0) * s.pages >= SLICES_PAGED_SIDE &&
               sgx544_tex_slices_bytes(&f, &s) <= 2 * SLICES_PAGED_SIDE * SLICES_PAGED_SIDE *
                                                     SLICES_PAGED_SIDE * BYTES_RGBA,
            "256 cubed of %u levels takes %zu bytes on %u pages", levels, sgx544_tex_slices_bytes(&f, &s),
            s.pages);
   CHECK(!sgx544_tex_slice_grid(4096, 4, 4, 1, &s), "a slice with no room for its gutter has a grid");
   for (unsigned single = 0; single < 2; single++) {
      CHECK(sgx544_tex_slice_grid(SLICES_W, SLICES_H, SLICES_D, 1, &s), "no grid");
      uint8_t *mem = calloc(1, sgx544_tex_slices_bytes(&f, &s));
      const unsigned pw = sgx544_tex_pad(sgx544_tex_slices_w(&s));
      const unsigned ph = sgx544_tex_pad(sgx544_tex_slices_h(&s));
      unsigned wrong = 0;

      for (unsigned z = 0; z < SLICES_D; z++) {
         for (unsigned y = 0; y < SLICES_H; y++)
            for (unsigned x = 0; x < SLICES_W; x++)
               src[y][x] = 1 + x + 16 * y + 256 * z;
         if (!single)
            sgx544_tex_encode_slice(&f, &s, 0, z, mem, (const uint8_t *)src, sizeof(src[0]), 0, 0, ~0u,
                                    ~0u);
         for (unsigned i = 0; single && i < SLICES_W * SLICES_H; i++)
            sgx544_tex_encode_slice(&f, &s, 0, z, mem, (const uint8_t *)src, sizeof(src[0]),
                                    i % SLICES_W, i / SLICES_W, i % SLICES_W + 1, i / SLICES_W + 1);
      }
      for (unsigned z = 0; z < SLICES_D; z++) {
         for (unsigned y = 0; y < SLICES_H + 2; y++) {
            for (unsigned x = 0; x < SLICES_W + 2; x++) {
               const unsigned tx = z % s.cols * (SLICES_W + 2) + x;
               const unsigned ty = z / s.cols * (SLICES_H + 2) + y;
               uint32_t got;

               memcpy(&got, mem + sgx544_tex_twiddle(tx, ty, pw, ph) * BYTES_RGBA, sizeof(got));
               wrong += got != 1 + (x + SLICES_W - 1) % SLICES_W +
                                  16 * ((y + SLICES_H - 1) % SLICES_H) + 256 * z;
            }
         }
      }
      CHECK(!wrong, "%u texels of the tiles are wrong%s", wrong, single ? ", written singly" : "");
      free(mem);
   }
}

/* a mipmap's levels: every texel and gutter of every slice of every level is at its own place, where
 * the level's tiles are, and nothing else is written */
static void
test_slices_levels(void)
{
   const struct sgx544_tex_fmt f = fmt(PIPE_FORMAT_R8G8B8A8_UNORM);
   static const unsigned sizes[][SGX_SLICE_AXES] = {{16, 16, 16}, {5, 3, 7}, {32, 4, 1}, {1, 8, 30},
                                                    {5, 6, 30}};
   static const unsigned pages[ARRAY_SIZE(sizes)] = {[4] = 3};

   for (unsigned i = 0; i < ARRAY_SIZE(sizes); i++) {
      const unsigned *n = sizes[i];
      const unsigned levels = util_logbase2(MAX3(n[0], n[1], n[2])) + 1;
      struct sgx_slices s;

      CHECK(sgx544_tex_slice_grid(n[0], n[1], n[2], levels, &s), "no grid");
      /* (the same grid on several pages, as one too large for one is) */
      if (pages[i])
         s.pages = pages[i];
      const size_t page = sgx544_tex_slices_page_bytes(&f, &s) / BYTES_RGBA;
      const unsigned aw = sgx544_tex_slices_w(&s), ah = sgx544_tex_slices_h(&s);
      const unsigned pw = sgx544_tex_pad(aw), ph = sgx544_tex_pad(ah);
      const size_t texels = sgx544_tex_slices_bytes(&f, &s) / BYTES_RGBA;
      uint32_t *mem = calloc(texels, BYTES_RGBA), *src = malloc(n[0] * n[1] * BYTES_RGBA);
      unsigned wrong = 0, written = 0, places = 0;

      for (unsigned l = 0; l < levels; l++) {
         const unsigned w = u_minify(n[0], l), h = u_minify(n[1], l);

         for (unsigned z = 0; z < u_minify(n[2], l); z++) {
            for (unsigned t = 0; t < w * h; t++)
               src[t] = 1 + t + 4096 * z + 1048576 * l;
            sgx544_tex_encode_slice(&f, &s, l, z, (uint8_t *)mem, (const uint8_t *)src,
                                    w * BYTES_RGBA, 0, 0, ~0u, ~0u);
         }
      }
      for (unsigned l = 0; l < levels; l++) {
         const unsigned w = u_minify(n[0], l), h = u_minify(n[1], l);

         for (unsigned z = 0; z < u_minify(n[2], l); z++)
            for (unsigned y = 0; y < h + 2; y++)
               for (unsigned x = 0; x < w + 2; x++) {
                  const unsigned tx = z % s.cols * (w + 2) + x;
                  const unsigned rows = sgx_slices_level_rows(&s, l), row = z / s.cols;
                  const unsigned ty = sgx_slices_level_y(&s, l) + row % rows * (h + 2) + y;

                  places++;
                  wrong += tx >= aw || ty >= ah ||
                           mem[row / rows * page + sgx544_tex_twiddle(tx, ty, pw, ph)] !=
                              1 + (y + h - 1) % h * w + (x + w - 1) % w + 4096 * z + 1048576 * l;
               }
      }
      for (size_t t = 0; t < texels; t++)
         written += mem[t] != 0;
      CHECK(!wrong && written == places, "size %u: %u texels wrong, %u written of %u", i, wrong,
            written, places);
      free(mem);
      free(src);
   }
}

/* a 3D texture's tiles as sgx544_tex_encode_slice writes them, against the block encoder given the
 * same tiles, gutters and all, as one flat image: every tile's bytes agree, in every format */
static void
test_slices_agree(void)
{
   unsigned n_formats = 0;

   for (unsigned fo = 0; fo < PIPE_FORMAT_COUNT; fo++) {
      struct sgx544_tex_fmt f;
      struct sgx_slices s;

      if (!sgx544_tex_format(fo, &f) || f.etc1)
         continue;
      n_formats++;
      CHECK(sgx544_tex_slice_grid(SLICES_W, SLICES_H, SLICES_D, 1, &s), "no grid");

      const unsigned aw = sgx544_tex_slices_w(&s), ah = sgx544_tex_slices_h(&s);
      const unsigned tw = SLICES_W + 2 * SGX_SLICE_GUTTER, th = SLICES_H + 2 * SGX_SLICE_GUTTER;
      /* (the CPU copy's texel is smaller for the signed bytes, larger for planar halves or a depth) */
      const size_t ub = f.unit_bytes, sb = sgx544_tex_src_unit_bytes(&f);
      const size_t row = SLICES_W * sb, slice = row * SLICES_H;
      const size_t bytes = sgx544_tex_slices_bytes(&f, &s);
      uint8_t *src = malloc(slice * SLICES_D), *flat = calloc(ah, aw * sb);
      uint8_t *a = calloc(1, bytes), *b = calloc(1, bytes);
      unsigned wrong = 0;

      rnd_fill(src, slice * SLICES_D);
      for (unsigned z = 0; z < SLICES_D; z++) {
         const uint8_t *from = src + z * slice;
         uint8_t *to = flat + (z / s.cols * th * aw + z % s.cols * tw) * sb;

         sgx544_tex_encode_slice(&f, &s, 0, z, a, from, row, 0, 0, ~0u, ~0u);
         for (unsigned y = 0; y < th; y++)
            for (unsigned x = 0; x < tw; x++)
               memcpy(to + (y * aw + x) * sb,
                      from + (y + SLICES_H - SGX_SLICE_GUTTER) % SLICES_H * row +
                         (x + SLICES_W - SGX_SLICE_GUTTER) % SLICES_W * sb,
                      sb);
      }
      sgx544_tex_encode_box(&f, aw, ah, b, flat, aw * sb, 0, 0, ~0u, ~0u);
      for (unsigned y = 0; y < ah; y++)
         for (unsigned x = 0; x < aw; x++) {
            const size_t at =
               sgx544_tex_twiddle(x, y, sgx544_tex_pad(aw), sgx544_tex_pad(ah)) * ub;

            /* (a place past the last slice is nobody's: encode_slice leaves it) */
            if (y / th * s.cols + x / tw < SLICES_D)
               wrong += memcmp(a + at, b + at, ub) != 0;
         }
      CHECK(!wrong, "format %u: %u texels of the slices differ from the block encoder's", fo, wrong);
      free(src);
      free(flat);
      free(a);
      free(b);
   }
   CHECK(n_formats >= 22, "%u formats", n_formats);
}

/* ---- the sampled copy of a rendered depth buffer ---- */

#define DEPTH_SEED         0x2545f491u
#define DEPTH_EXTRA_STORED 40u /* a render wider and higher than the texture */
#define DEPTH_F32_ONE      0x3f800000u
#define DEPTH_GUARD        0xa5a5a5a5u
#define DEPTH_S8_MASK      0xff000000u

static uint32_t
depth_random(uint32_t *s)
{
   *s ^= *s << 13;
   *s ^= *s >> 17;
   *s ^= *s << 5;
   return *s;
}

/* a depth from 0 to 1, the ends and the values next to them often */
static uint32_t
depth_bits(uint32_t *s)
{
   static const uint32_t edge[] = {0, 1, DEPTH_F32_ONE, DEPTH_F32_ONE - 1, DEPTH_F32_ONE / 2, 0x33800000u,
                                   0x337fffffu, 0x3effffffu};
   const uint32_t r = depth_random(s);
   float f = (float)(r >> 8) / (float)(1u << 24);
   uint32_t b;

   if (!(r & 0xf))
      return edge[r >> 4 & 7];
   if ((r & 0xf) == 1)
      return depth_random(s) % (DEPTH_F32_ONE + 1); /* any float of the range, denormals too */
   memcpy(&b, &f, sizeof(b));
   return b;
}

/* where a render of width w keeps pixel (x, y), as sgx_resource.c zls_index has it */
static size_t
depth_index(unsigned w, unsigned x, unsigned y)
{
   return ((size_t)(y / 32) * ((w + 31) / 32) + x / 32) * 1024 + y % 32 * 32 + x % 32;
}

/* the burst and the straight copy against the pixel by pixel one: read by index, packed by
 * util_format, encoded by the reference encoder */
static void
test_depth_copies(void)
{
   static const unsigned size[][2] = {{32, 32}, {33, 32}, {32, 33}, {64, 64}, {100, 75}, {130, 33}, {45, 300},
                                      {1000, 37}, {63, 65}, {256, 200}, {800, 600}, {31, 64}, {5, 3}};
   static const enum pipe_format format[] = {PIPE_FORMAT_Z16_UNORM, PIPE_FORMAT_Z24X8_UNORM,
                                             PIPE_FORMAT_Z24_UNORM_S8_UINT};
   uint32_t seed = DEPTH_SEED;

   for (unsigned n = 0; n < ARRAY_SIZE(size) * 2; n++) {
      const unsigned w = size[n / 2][0], h = size[n / 2][1];
      const unsigned sw = w + (n & 1) * DEPTH_EXTRA_STORED, sh = h + (n & 1) * DEPTH_EXTRA_STORED;
      const size_t plane = (size_t)ALIGN_POT(sw, 32) * ALIGN_POT(sh, 32);
      uint32_t *zls = malloc(plane * 5);
      uint8_t *st = (uint8_t *)(zls + plane);
      float *z = malloc(w * sizeof(*z));
      uint32_t *f32 = malloc(w * sizeof(*f32));
      uint8_t *s = malloc(w), *s8 = malloc(w);

      for (size_t i = 0; i < plane; i++) {
         zls[i] = depth_bits(&seed);
         st[i] = (uint8_t)depth_random(&seed);
      }
      for (unsigned k = 0; k < ARRAY_SIZE(format); k++) {
         const unsigned bpp = util_format_get_blocksize(format[k]);
         const bool has_s = util_format_has_stencil(util_format_description(format[k]));
         uint8_t *was = calloc((size_t)w * h, bpp), *now = calloc((size_t)w * h, bpp);
         struct sgx544_tex_fmt f;

         for (unsigned y = 0; y < h; y++) {
            for (unsigned x = 0; x < w; x++) {
               memcpy(&z[x], &zls[depth_index(sw, x, y)], sizeof(z[x]));
               s[x] = st[depth_index(sw, x, y)];
            }
            util_format_pack_z_float(format[k], was + (size_t)y * w * bpp, z, w);
            sgx544_depth_row(zls, has_s ? st : NULL, sw, y, w, f32, s8);
            if (sgx544_tex_is_z24(format[k]))
               sgx544_z24_from_f32((uint32_t *)now + (size_t)y * w, f32, w);
            else
               util_format_pack_z_float(format[k], now + (size_t)y * w * bpp, (const float *)f32, w);
            if (has_s) {
               util_format_pack_s_8uint(format[k], was + (size_t)y * w * bpp, s, w);
               util_format_pack_s_8uint(format[k], now + (size_t)y * w * bpp, s8, w);
            }
         }
         CHECK(!memcmp(was, now, (size_t)w * h * bpp), "%ux%u of %ux%u, format %u: rows differ", w, h, sw, sh, k);

         if (sgx544_tex_format(format[k], &f)) {
            const size_t words = sgx544_tex_level_bytes(&f, w, h) / sizeof(uint32_t);
            uint32_t *ref = malloc((words + 1) * sizeof(*ref)), *dst = malloc((words + 1) * sizeof(*dst));
            const uint32_t flat = depth_bits(&seed);
            uint32_t flat24;
            size_t wrong = 0;
            float ff;

            for (size_t i = 0; i <= words; i++)
               ref[i] = dst[i] = DEPTH_GUARD;
            sgx544_tex_encode_box_ref(&f, w, h, (uint8_t *)ref, was, (size_t)w * bpp, 0, 0, w, h);
            if (sgx544_tex_encode_depth((uint8_t *)dst, w, h, zls, sw, 0)) {
               for (size_t i = 0; i < words; i++)
                  wrong += (ref[i] & ~DEPTH_S8_MASK) != dst[i] || (!has_s && ref[i] != dst[i]);
               CHECK(!wrong && dst[words] == DEPTH_GUARD, "%ux%u of %ux%u, format %u: straight: %zu words wrong",
                     w, h, sw, sh, k, wrong);
               memcpy(&ff, &flat, sizeof(ff));
               util_format_pack_z_float(PIPE_FORMAT_Z24X8_UNORM, &flat24, &ff, 1);
               sgx544_tex_encode_depth((uint8_t *)dst, w, h, NULL, sw, flat);
               for (size_t i = 0; i < words; i++)
                  wrong += dst[i] != flat24;
               CHECK(!wrong && dst[words] == DEPTH_GUARD, "%ux%u: one value: %zu words wrong", w, h, wrong);
            } else {
               CHECK(w < 17 || h < 17, "%ux%u refused", w, h);
               CHECK(dst[0] == DEPTH_GUARD, "%ux%u refused but written", w, h);
            }
            free(ref);
            free(dst);
         }
         free(was);
         free(now);
      }
      free(zls), free(z), free(f32), free(s), free(s8);
   }
}

/* ---- a mipmap's wrapped edge (sgx544_tex_level_reads) ---- */

#define SEAM_LEVELS_MAX  8u
#define SEAM_STEPS       16u    /* coordinates a texel */
#define SEAM_TOLERANCE   5.0f   /* of 255: the sampler's weights are in 64ths */

/* one axis of the sampler's LINEAR filter: texels i0 and i1 and the second one's weight. clamps: the
 * fault measured with mipmaps, texel i1 not wrapped past a REPEAT axis whose size is no power of two */
static void
seam_taps(unsigned wrap, float c, unsigned n, bool clamps, unsigned *i0, unsigned *i1, float *weight)
{
   const float p = (wrap == SGX544_T0_WRAP_VAL_REPEAT ? c - floorf(c) : CLAMP(c, 0.0f, 1.0f)) * n - 0.5f;
   const int k = (int)floorf(p);
   const bool repeat = wrap == SGX544_T0_WRAP_VAL_REPEAT;

   *weight = p - k;
   *i0 = k >= 0 ? k : repeat ? n - 1 : 0;
   *i1 = k + 1 < (int)n ? k + 1 : repeat && !(clamps && !util_is_power_of_two_nonzero(n)) ? 0 : n - 1;
}

/* the first channel of the texel at (s, t) of one level, LINEAR, from the level's memory (or its
 * linear copy, lin) */
static float
seam_read(const struct sgx544_tex_fmt *f, const uint8_t *mem, bool lin, unsigned w, unsigned h,
          unsigned wrap_s, unsigned wrap_t, bool clamps, float s, float t)
{
   unsigned x[2], y[2];
   float wx, wy, sum = 0.0f;

   seam_taps(wrap_s, s, w, clamps, &x[0], &x[1], &wx);
   seam_taps(wrap_t, t, h, clamps, &y[0], &y[1], &wy);
   for (unsigned k = 0; k < 4; k++) {
      const unsigned px = x[k & 1], py = y[k >> 1];
      const size_t at = lin ? (size_t)py * w + px
                            : sgx544_tex_twiddle(px, py, sgx544_tex_pad(w), sgx544_tex_pad(h));

      sum += mem[at * f->unit_bytes] * (k & 1 ? wx : 1.0f - wx) * (k >> 1 ? wy : 1.0f - wy);
   }
   return sum;
}

static unsigned
seam_size(uint32_t t1, uint32_t mask)
{
   return (mask == SGX544_T1_WIDTH_MASK ? FIELD_GET(SGX544_T1_WIDTH_MASK, t1)
                                        : FIELD_GET(SGX544_T1_HEIGHT_MASK, t1)) + 1;
}

/* Every level of NPOT mipmaps, read across its edges by a model of the sampler with the fault the
 * hardware showed, through the state the driver gives the read, against OpenGL's filter of the
 * image. The mipmap's own words must fail it, or the model has not the fault */
static void
test_level_reads(void)
{
   static const uint16_t sizes[][2] = {{63, 57}, {17, 13}, {48, 64}, {64, 24}, {123, 107}, {5, 3}, {64, 32}};
   static const enum pipe_format formats[] = {PIPE_FORMAT_R8G8B8A8_UNORM, PIPE_FORMAT_L8_UNORM,
                                              PIPE_FORMAT_L8A8_UNORM};
   static const enum pipe_tex_wrap wraps[] = {PIPE_TEX_WRAP_REPEAT, PIPE_TEX_WRAP_CLAMP_TO_EDGE};
   unsigned reads = 0, wrong = 0, wrong_mipmap = 0;

   for (unsigned c = 0; c < ARRAY_LEN(sizes) * ARRAY_LEN(formats) * 4; c++) {
      const unsigned w0 = sizes[c / 4 % ARRAY_LEN(sizes)][0], h0 = sizes[c / 4 % ARRAY_LEN(sizes)][1];
      const enum pipe_format format = formats[c / 4 / ARRAY_LEN(sizes)];
      const unsigned last = util_logbase2(MAX2(w0, h0));
      const struct sgx544_tex_fmt f = fmt(format);
      struct pipe_resource res = {.format = format, .width0 = w0, .height0 = h0, .depth0 = 1,
                                  .array_size = 1, .last_level = last, .target = PIPE_TEXTURE_2D};
      struct pipe_sampler_view view = {.texture = &res, .format = format, .target = PIPE_TEXTURE_2D};
      const struct pipe_sampler_state ss = {
         .wrap_s = wraps[c & 1], .wrap_t = wraps[c >> 1 & 1],
         .min_img_filter = PIPE_TEX_FILTER_LINEAR, .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
         .min_mip_filter = PIPE_TEX_MIPFILTER_NEAREST, .max_lod = PIPE_MAX_TEXTURE_LEVELS};
      uint8_t *mem = calloc(sgx544_tex_chain_bytes(&f, w0, h0, last), 1);
      uint8_t *lin[SEAM_LEVELS_MAX] = {NULL};
      struct sgx_level_reads r;
      uint32_t t[SGX544_TEX_WORDS];

      view.u.tex.last_level = last;
      for (unsigned l = 0; l <= last; l++) {
         const unsigned w = MAX2(w0 >> l, 1), h = MAX2(h0 >> l, 1);

         lin[l] = malloc((size_t)w * h * f.unit_bytes);
         for (unsigned i = 0; i < w * h; i++) /* (bright on the right and at the bottom) */
            memset(&lin[l][i * f.unit_bytes], (i % w * 160 / w) + (i / w * 90 / h), f.unit_bytes);
         sgx544_tex_encode_box(&f, w, h, mem + sgx544_tex_level_offset(&f, w0, h0, l), lin[l],
                               (size_t)w * f.unit_bytes, 0, 0, ~0u, ~0u);
      }
      CHECK(sgx544_tex_words(&view, &ss, BASE_VA, t), "no words");
      const bool seam = (ss.wrap_s == PIPE_TEX_WRAP_REPEAT && !util_is_power_of_two_nonzero(w0)) ||
                        (ss.wrap_t == PIPE_TEX_WRAP_REPEAT && !util_is_power_of_two_nonzero(h0));
      const bool own = sgx544_tex_level_reads(&view, &ss, &r);
      /* (the 1 and 2 byte chains whose small levels lie off the grid stay the sampler's) */
      bool on_grid = true;

      for (unsigned l = 0; l <= last; l++)
         on_grid &= sgx544_tex_level_offset(&f, w0, h0, l) % SGX544_TEX_LEVEL_ALIGN == 0;
      CHECK(own == (seam && on_grid), "%ux%u format %d: read a level at a time: %d", w0, h0, format, own);
      CHECK(r.levels == (own ? last + 1 : 0), "%u levels", r.levels);
      for (unsigned l = 0; l <= last && (on_grid || !seam); l++) {
         const unsigned w = MAX2(w0 >> l, 1), h = MAX2(h0 >> l, 1);

         for (unsigned i = 0; i < 2 * SEAM_STEPS * (w + h); i++) {
            /* along s across a period and more, then along t */
            const bool along_s = i < 2 * SEAM_STEPS * w;
            const unsigned k = along_s ? i : i - 2 * SEAM_STEPS * w;
            const float at = (k + 0.5f) / (SEAM_STEPS * (along_s ? w : h)) - 0.5f;
            const float s = along_s ? at : 0.5f / w, u = along_s ? 0.5f / h : at;
            const uint32_t t0 = own ? r.t0_min : t[0], t1 = own ? r.t1[l] : t[1];
            const bool mips = FIELD_GET(SGX544_T0_LAST_LEVEL_MASK, t0) != SGX544_T0_LAST_LEVEL_VAL_NO_MIPS;
            const unsigned rw = seam_size(t1, SGX544_T1_WIDTH_MASK) >> (mips ? l : 0);
            const unsigned rh = seam_size(t1, SGX544_T1_HEIGHT_MASK) >> (mips ? l : 0);
            const unsigned ws = FIELD_GET(SGX544_T0_WRAP_S_MASK, t0);
            const unsigned wt = FIELD_GET(SGX544_T0_WRAP_T_MASK, t0);
            const uint8_t *level = mem + (own ? r.at[l] : sgx544_tex_level_offset(&f, w0, h0, l));
            const float want = seam_read(&f, lin[l], true, w, h, ws, wt, false, s, u);
            const float got = seam_read(&f, level, false, MAX2(rw, 1), MAX2(rh, 1), ws, wt, mips, s, u);
            const float plain = seam_read(&f, lin[l], true, w, h, ws, wt, true, s, u);

            reads++;
            wrong += fabsf(got - want) > SEAM_TOLERANCE;
            wrong_mipmap += own && fabsf(plain - want) > SEAM_TOLERANCE;
         }
      }
      for (unsigned l = 0; l <= last; l++)
         free(lin[l]);
      free(mem);
   }
   CHECK(reads > 10000, "%u reads", reads);
   CHECK(!wrong, "%u of %u reads are not OpenGL's", wrong, reads);
   CHECK(wrong_mipmap > 100, "the mipmap's own words fail only %u reads", wrong_mipmap);

   /* the filters: each way's own, and the views that are left to the sampler */
   struct pipe_resource res = {.format = PIPE_FORMAT_R8G8B8A8_UNORM, .width0 = 63, .height0 = 57,
                               .depth0 = 1, .array_size = 4, .last_level = 5,
                               .target = PIPE_TEXTURE_2D_ARRAY};
   struct pipe_sampler_view view = {.texture = &res, .format = res.format, .target = res.target};
   struct pipe_sampler_state ss = {.min_img_filter = PIPE_TEX_FILTER_NEAREST,
                                   .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
                                   .min_mip_filter = PIPE_TEX_MIPFILTER_LINEAR};
   struct sgx_level_reads r;

   view.u.tex.first_level = 1;
   view.u.tex.last_level = 4;
   CHECK(sgx544_tex_level_reads(&view, &ss, &r) && r.levels == 4 && r.mip_linear && r.mag_half,
         "an array from level 1: %u levels", r.levels);
   CHECK((r.t0_mag & SGX544_T0_MIN_LINEAR_FLAG) && (r.t0_mag & SGX544_T0_MAG_LINEAR_FLAG) &&
            !(r.t0_min & (SGX544_T0_MIN_LINEAR_FLAG | SGX544_T0_MAG_LINEAR_FLAG)),
         "T0 %#x and %#x", r.t0_mag, r.t0_min);
   CHECK(r.at[0] == 0 && seam_size(r.t1[0], SGX544_T1_WIDTH_MASK) == 31, "T1 %#x", r.t1[0]);
   ss.seamless_cube_map = true;
   CHECK(sgx544_tex_level_reads(&view, &ss, &r) && !r.mag_half, "an ES 3.0 context's limit is not 0");
   ss.mag_img_filter = PIPE_TEX_FILTER_NEAREST;
   CHECK(!sgx544_tex_level_reads(&view, &ss, &r) && !r.levels, "NEAREST both ways");
   ss.mag_img_filter = PIPE_TEX_FILTER_LINEAR;
   ss.min_mip_filter = PIPE_TEX_MIPFILTER_NONE;
   CHECK(!sgx544_tex_level_reads(&view, &ss, &r) && !r.levels, "no mipmap filter");
   /* the same limit for a 3D texture's slices */
   for (unsigned es3 = 0; es3 < 2; es3++) {
      struct sgx_slices slices = {0};

      ss.min_mip_filter = PIPE_TEX_MIPFILTER_NEAREST;
      ss.seamless_cube_map = es3;
      CHECK(sgx544_tex_slice_state(&ss, 0, 4, &slices) && slices.mag_half == !es3, "3D, ES 3.0 %u: %d", es3,
            slices.mag_half);
   }
}

/* ---- textures past 2048 texels a side (to T1's 4096) ---- */

#define BIG_SIDE          4096u /* SGX544_T1_SIZE_MAX */
#define BIG_HALF          2048u /* the old limit: the side's top bit */
#define BIG_LEVELS        13u   /* 4096 to 1 */
#define THIN_SIDE         16u
/* a compositor's window at scale 2 (gtk4-widget-factory under Weston, 2026-12-20), padded */
#define WIN_W             2486u
#define WIN_H             1594u
#define WIN_PAD_W         4096u
#define WIN_PAD_H         2048u
#define WIN_PITCH_TEXELS  2488u /* the width on 8 texels (layout 3) */
#define WIN_STRIDED_PITCH 2560u
/* a box that straddles x 2048 and the rows around 1024 */
#define WIN_BOX_X0        2000u
#define WIN_BOX_Y0        700u
#define WIN_BOX_X1        2300u
#define WIN_BOX_Y1        1100u
#define TALL_NPOT_H       3000u
#define BIG_BOXES         6u

/* the bytes of a chain of square-or-not RGBA levels from w0 x h0, worked out here: each level the
 * padded level 0 halved (sgx544_tex_level_pad) */
static size_t
rgba_chain_offset(unsigned w0, unsigned h0, unsigned level)
{
   size_t off = 0;

   for (unsigned l = 0; l < level; l++)
      off += (size_t)MAX2(sgx544_tex_pad(w0) >> l, 1) * MAX2(sgx544_tex_pad(h0) >> l, 1) * BYTES_RGBA;
   return off;
}

static void
test_past_2048(void)
{
   struct sgx544_tex_fmt f = fmt(PIPE_FORMAT_B8G8R8A8_UNORM);
   struct sgx544_tex_state s = STATE(PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_CLAMP_TO_EDGE, false,
                                     false, PIPE_TEX_MIPFILTER_NONE, false);
   uint32_t t[SGX544_TEX_WORDS];
   unsigned layout;

   /* the padding */
   CHECK(sgx544_tex_pad(WIN_W) == WIN_PAD_W && sgx544_tex_pad(WIN_H) == WIN_PAD_H, "%u x %u pads to %u x %u",
         WIN_W, WIN_H, sgx544_tex_pad(WIN_W), sgx544_tex_pad(WIN_H));
   CHECK(sgx544_tex_pad(BIG_SIDE) == BIG_SIDE && sgx544_tex_pad(BIG_HALF + 1) == BIG_SIDE, "4096");
   CHECK(sgx544_tex_level_bytes(&f, WIN_W, WIN_H) == (size_t)WIN_PAD_W * WIN_PAD_H * BYTES_RGBA,
         "the window's level: %zu bytes", sgx544_tex_level_bytes(&f, WIN_W, WIN_H));

   /* the top bit of each side: a square's x11 is index bit 23 (2048 * 2048 * 2), y11 bit 22; a thin image's squares
    * follow one another, the 129th at 128 squares of 256 texels */
   CHECK(sgx544_tex_twiddle(BIG_HALF, 0, BIG_SIDE, BIG_SIDE) == (size_t)BIG_HALF * BIG_HALF * 2, "x 2048 of 4096 x 4096: %#zx",
         sgx544_tex_twiddle(BIG_HALF, 0, BIG_SIDE, BIG_SIDE));
   CHECK(sgx544_tex_twiddle(0, BIG_HALF, BIG_SIDE, BIG_SIDE) == (size_t)BIG_HALF * BIG_HALF, "y 2048 of 4096 x 4096: %#zx",
         sgx544_tex_twiddle(0, BIG_HALF, BIG_SIDE, BIG_SIDE));
   CHECK(sgx544_tex_twiddle(BIG_SIDE - 1, BIG_SIDE - 1, BIG_SIDE, BIG_SIDE) ==
            (size_t)BIG_SIDE * BIG_SIDE - 1,
         "the last texel of 4096 x 4096");
   CHECK(sgx544_tex_twiddle(BIG_HALF, 0, BIG_SIDE, THIN_SIDE) == (size_t)BIG_HALF * THIN_SIDE,
         "x 2048 of 4096 x 16: %#zx", sgx544_tex_twiddle(BIG_HALF, 0, BIG_SIDE, THIN_SIDE));
   CHECK(sgx544_tex_twiddle(0, BIG_HALF, THIN_SIDE, BIG_SIDE) == (size_t)BIG_HALF * THIN_SIDE,
         "y 2048 of 16 x 4096: %#zx", sgx544_tex_twiddle(0, BIG_HALF, THIN_SIDE, BIG_SIDE));
   CHECK(sgx544_tex_twiddle(BIG_HALF, 0, WIN_PAD_W, WIN_PAD_H) == (size_t)WIN_PAD_H * WIN_PAD_H,
         "x 2048 of the window: the second square");
   check_bijection(BIG_SIDE, THIN_SIDE);
   check_bijection(THIN_SIDE, BIG_SIDE);
   check_bijection(WIN_PAD_W, WIN_PAD_H);
   check_bijection(BIG_SIDE, BIG_SIDE);

   /* a chain of 13 levels: its offsets are the padded levels', 64 MiB for level 0 */
   CHECK(sgx544_tex_level_offset(&f, BIG_SIDE, BIG_SIDE, 1) == (size_t)BIG_SIDE * BIG_SIDE * BYTES_RGBA,
         "level 1 of 4096 x 4096");
   for (unsigned l = 0; l < BIG_LEVELS; l++) {
      CHECK(sgx544_tex_level_offset(&f, BIG_SIDE, BIG_SIDE, l) == rgba_chain_offset(BIG_SIDE, BIG_SIDE, l),
            "level %u of 4096 x 4096 at %#zx", l, sgx544_tex_level_offset(&f, BIG_SIDE, BIG_SIDE, l));
      CHECK(sgx544_tex_level_offset(&f, BIG_SIDE, THIN_SIDE, l) == rgba_chain_offset(BIG_SIDE, THIN_SIDE, l),
            "level %u of 4096 x 16", l);
      CHECK(sgx544_tex_level_offset(&f, WIN_W, WIN_H, l) == rgba_chain_offset(WIN_W, WIN_H, l),
            "level %u of the window", l);
   }
   CHECK(sgx544_tex_chain_bytes(&f, BIG_SIDE, BIG_SIDE, BIG_LEVELS - 1) ==
            rgba_chain_offset(BIG_SIDE, BIG_SIDE, BIG_LEVELS),
         "the 4096 x 4096 chain: %zu bytes", sgx544_tex_chain_bytes(&f, BIG_SIDE, BIG_SIDE, BIG_LEVELS - 1));

   /* both encoders, whole levels and boxes (one across x 2048), and back */
   static const enum pipe_format big_formats[] = {PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_FORMAT_B8G8R8X8_UNORM,
                                                  PIPE_FORMAT_L8A8_UNORM, PIPE_FORMAT_L8_UNORM,
                                                  PIPE_FORMAT_ETC1_RGB8};
   for (unsigned i = 0; i < ARRAY_LEN(big_formats); i++) {
      compare_level(big_formats[i], BIG_SIDE, THIN_SIDE, false, BIG_BOXES);
      compare_level(big_formats[i], THIN_SIDE, BIG_SIDE, false, BIG_BOXES);
      compare_level(big_formats[i], WIN_W, WIN_H, false, BIG_BOXES);
      compare_chains(big_formats[i], BIG_SIDE, THIN_SIDE, 1);
      compare_chains(big_formats[i], THIN_SIDE, BIG_SIDE, 1);
   }
   compare_level(PIPE_FORMAT_B8G8R8A8_UNORM, BIG_SIDE, BIG_SIDE, false, BIG_BOXES);
   {
      const size_t stride = (size_t)WIN_W * BYTES_RGBA, lin_bytes = stride * WIN_H;
      const size_t bytes = sgx544_tex_level_bytes(&f, WIN_W, WIN_H);
      uint8_t *lin = malloc(lin_bytes), *back = malloc(lin_bytes), *a = malloc(bytes), *b = malloc(bytes);

      rnd_fill(lin, lin_bytes);
      {
         uint8_t *before = malloc(bytes + GUARD_BYTES), *ra = malloc(bytes + GUARD_BYTES),
                 *rb = malloc(bytes + GUARD_BYTES);

         rnd_fill(before, bytes + GUARD_BYTES);
         CHECK(same_box(&f, WIN_W, WIN_H, lin, stride, before, ra, rb, WIN_BOX_X0, WIN_BOX_Y0, WIN_BOX_X1,
                        WIN_BOX_Y1),
               "the window, a box across x 2048");
         free(before);
         free(ra);
         free(rb);
      }
      rnd_fill(a, bytes);
      memcpy(b, a, bytes);
      sgx544_tex_encode_box_ref(&f, WIN_W, WIN_H, a, lin, stride, 0, 0, ~0u, ~0u);
      sgx544_tex_encode_box(&f, WIN_W, WIN_H, b, lin, stride, 0, 0, ~0u, ~0u);
      CHECK(!memcmp(a, b, bytes), "the window, whole");
      sgx544_tex_decode_box(&f, WIN_W, WIN_H, back, stride, b, 0, 0, ~0u, ~0u);
      CHECK(!memcmp(lin, back, lin_bytes), "the window does not round-trip");
      /* a sub-image across x 2048 changes that box and nothing else */
      for (unsigned y = WIN_BOX_Y0; y < WIN_BOX_Y1; y++)
         for (unsigned x = WIN_BOX_X0; x < WIN_BOX_X1; x++)
            lin[y * stride + x * BYTES_RGBA] ^= 0xff;
      memcpy(a, b, bytes);
      sgx544_tex_encode_box(&f, WIN_W, WIN_H, b, lin, stride, WIN_BOX_X0, WIN_BOX_Y0, WIN_BOX_X1, WIN_BOX_Y1);
      unsigned changed = 0, outside = 0;

      for (size_t k = 0; k < bytes; k++) {
         if (a[k] == b[k])
            continue;
         unsigned x, y;

         sgx544_tex_untwiddle(k / BYTES_RGBA, WIN_PAD_W, WIN_PAD_H, &x, &y);
         changed++;
         outside += x < WIN_BOX_X0 || x >= WIN_BOX_X1 || y < WIN_BOX_Y0 || y >= WIN_BOX_Y1;
      }
      CHECK(changed == (WIN_BOX_X1 - WIN_BOX_X0) * (WIN_BOX_Y1 - WIN_BOX_Y0) && !outside,
            "the sub-image changed %u bytes, %u outside its box", changed, outside);
      free(lin);
      free(back);
      free(a);
      free(b);
   }

   /* the words: each side less one in 12 bits, 4096 too */
   CHECK(sgx544_tex_words_raw(&f, BIG_SIDE, BIG_SIDE, &s, BASE_VA, t) &&
            FIELD_GET(SGX544_T1_WIDTH_MASK, t[1]) == BIG_SIDE - 1 &&
            FIELD_GET(SGX544_T1_HEIGHT_MASK, t[1]) == BIG_SIDE - 1,
         "4096 x 4096: T1 %#x", t[1]);
   CHECK(sgx544_tex_words_raw(&f, WIN_W, WIN_H, &s, BASE_VA, t) &&
            FIELD_GET(SGX544_T1_WIDTH_MASK, t[1]) == WIN_W - 1 &&
            FIELD_GET(SGX544_T1_HEIGHT_MASK, t[1]) == WIN_H - 1 &&
            FIELD_GET(SGX544_T1_FORMAT_MASK, t[1]) == SGX544_T1_FORMAT_VAL_RGBA8888,
         "the window: T1 %#x", t[1]);
   CHECK(!sgx544_tex_words_raw(&f, BIG_SIDE, BIG_SIDE + 1, &s, BASE_VA, t), "4097 high has a word");
   s.mipmapped = true;
   s.mip_filter = PIPE_TEX_MIPFILTER_LINEAR;
   CHECK(sgx544_tex_words_raw(&f, BIG_SIDE, THIN_SIDE, &s, BASE_VA, t) &&
            FIELD_GET(SGX544_T0_LAST_LEVEL_MASK, t[0]) == SGX544_T0_LAST_LEVEL_VAL_MAX,
         "a 4096 x 16 mipmap: T0 %#x", t[0]);

   /* sampled where it lies: the window at the 8-texel pitch, or strided */
   CHECK(sgx544_tex_linear_layout(WIN_W, WIN_PITCH_TEXELS, &layout) && layout == SGX544_T1_LAYOUT_VAL_LINEAR,
         "the window's rows: layout %u", layout);
   CHECK(sgx544_tex_linear_layout(WIN_W, WIN_STRIDED_PITCH, &layout) &&
            layout == SGX544_T1_LAYOUT_VAL_STRIDED,
         "the window strided: layout %u", layout);
   CHECK(sgx544_tex_linear_layout(BIG_SIDE, BIG_SIDE, &layout) && layout == SGX544_T1_LAYOUT_VAL_LINEAR,
         "4096 rows: layout %u", layout);
   CHECK(sgx544_tex_target_words(PIPE_FORMAT_B8G8R8A8_UNORM, WIN_W, WIN_H, BASE_VA, WIN_PITCH_TEXELS, t) &&
            FIELD_GET(SGX544_T1_LAYOUT_MASK, t[1]) == SGX544_T1_LAYOUT_VAL_LINEAR &&
            FIELD_GET(SGX544_T1_WIDTH_MASK, t[1]) == WIN_W - 1,
         "the window's rows: T1 %#x", t[1]);

   /* a 4096 mipmap read a level at a time, all 13 levels, level 10 (4 x 2 with room for 4 x 4) too */
   {
      struct pipe_resource res = {.format = PIPE_FORMAT_R8G8B8A8_UNORM, .width0 = BIG_SIDE,
                                  .height0 = TALL_NPOT_H, .depth0 = 1, .array_size = 1,
                                  .last_level = BIG_LEVELS - 1, .target = PIPE_TEXTURE_2D};
      struct pipe_sampler_view view = {.texture = &res, .format = res.format, .target = res.target};
      struct pipe_sampler_state ss = {.wrap_s = PIPE_TEX_WRAP_REPEAT, .wrap_t = PIPE_TEX_WRAP_REPEAT,
                                      .min_img_filter = PIPE_TEX_FILTER_LINEAR,
                                      .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
                                      .min_mip_filter = PIPE_TEX_MIPFILTER_LINEAR};
      struct sgx_level_reads r;

      view.u.tex.last_level = BIG_LEVELS - 1;
      CHECK(sgx544_tex_level_reads(&view, &ss, &r) && r.levels == BIG_LEVELS, "4096 x 3000: %u levels",
            r.levels);
   }
}


/* an NPOT chain as the sampler walks it (sgx544_tex_level_pad): 17 x 13 is 32 x 16 halved each
 * level, so its level 1 (8 x 6) has room for 16 x 8 and level 2 starts 512 + 128 texels on; each
 * level's texels lie where a texture of its own size has them, level 3's (2 x 1 with room for 4 x 2)
 * too. The chain goes on past level 4 to the padded size's own 1 x 1 (sgx544_tex_chain_end) */
#define CHAIN_W               17u
#define CHAIN_H               13u
#define CHAIN_LEVELS          5u
#define CHAIN_L0_TEXELS       (32u * 16u)
#define CHAIN_L1_TEXELS       (16u * 8u)
#define CHAIN_L2_TEXELS       (8u * 4u)
#define CHAIN_L3_TEXELS       (4u * 2u)
#define CHAIN_L4_TEXELS       (2u * 1u)
#define CHAIN_END_TEXELS      1u

static void
test_npot_chain(void)
{
   const struct sgx544_tex_fmt f = fmt(PIPE_FORMAT_R8G8B8A8_UNORM);
   static const size_t at[] = {0, CHAIN_L0_TEXELS, CHAIN_L0_TEXELS + CHAIN_L1_TEXELS,
                               CHAIN_L0_TEXELS + CHAIN_L1_TEXELS + CHAIN_L2_TEXELS,
                               CHAIN_L0_TEXELS + CHAIN_L1_TEXELS + CHAIN_L2_TEXELS + CHAIN_L3_TEXELS};
   unsigned pw, ph;

   for (unsigned l = 0; l < CHAIN_LEVELS; l++)
      CHECK(sgx544_tex_level_offset(&f, CHAIN_W, CHAIN_H, l) == at[l] * BYTES_RGBA,
            "17x13 level %u at %#zx, want %#zx", l, sgx544_tex_level_offset(&f, CHAIN_W, CHAIN_H, l),
            at[l] * BYTES_RGBA);
   sgx544_tex_level_pad(&f, CHAIN_W, CHAIN_H, 1, &pw, &ph);
   CHECK(pw == 16 && ph == 8, "17x13 level 1 padded %ux%u", pw, ph);
   for (unsigned l = 0; l < CHAIN_LEVELS; l++)
      CHECK(sgx544_tex_chain_end(CHAIN_W, CHAIN_H, l) == (l == CHAIN_LEVELS - 1), "17x13 level %u ends the chain", l);
   CHECK(sgx544_tex_chain_bytes(&f, CHAIN_W, CHAIN_H, CHAIN_LEVELS - 1) ==
            (at[CHAIN_LEVELS - 1] + CHAIN_L4_TEXELS + CHAIN_END_TEXELS) * BYTES_RGBA,
         "17x13: %zu bytes", sgx544_tex_chain_bytes(&f, CHAIN_W, CHAIN_H, CHAIN_LEVELS - 1));
   /* a power of two is its own chain */
   for (unsigned l = 0; l < ARRAY_LEN(offsets32); l++)
      CHECK(!sgx544_tex_chain_end(SIZE_32, SIZE_16, l), "32x16 level %u", l);

   /* every level encoded and decoded at its chain place, the bytes the plain encoder's; the chain's
    * end is the last level's texel again */
   const size_t bytes = sgx544_tex_chain_bytes(&f, CHAIN_W, CHAIN_H, CHAIN_LEVELS - 1);
   uint8_t *mem = calloc(bytes, 1), *own = calloc(bytes, 1);

   for (unsigned l = 0; l < CHAIN_LEVELS; l++) {
      const unsigned w = MAX2(CHAIN_W >> l, 1), h = MAX2(CHAIN_H >> l, 1);
      const size_t stride = (size_t)w * BYTES_RGBA, off = sgx544_tex_level_offset(&f, CHAIN_W, CHAIN_H, l);
      uint8_t *lin = malloc(stride * h), *back = calloc(stride * h, 1);

      rnd_fill(lin, stride * h);
      sgx544_tex_encode_level(&f, CHAIN_W, CHAIN_H, l, mem + off, lin, stride, 0, 0, ~0u, ~0u);
      sgx544_tex_encode_box(&f, w, h, own + off, lin, stride, 0, 0, ~0u, ~0u);
      sgx544_tex_decode_level(&f, CHAIN_W, CHAIN_H, l, back, stride, mem + off, 0, 0, ~0u, ~0u);
      CHECK(!memcmp(lin, back, stride * h), "17x13 level %u back from its chain's layout", l);
      for (unsigned y = 0; y < h; y++)
         for (unsigned x = 0; x < w; x++) {
            const size_t i =
               off + sgx544_tex_twiddle(x, y, sgx544_tex_pad(w), sgx544_tex_pad(h)) * BYTES_RGBA;

            CHECK(!memcmp(mem + i, lin + y * stride + x * BYTES_RGBA, BYTES_RGBA) &&
                     !memcmp(own + i, mem + i, BYTES_RGBA),
                  "17x13 level %u texel (%u,%u) where its own size has it", l, x, y);
         }
      if (l == CHAIN_LEVELS - 1)
         CHECK(!memcmp(mem + bytes - BYTES_RGBA, lin, BYTES_RGBA), "17x13's chain end");
      free(lin);
      free(back);
   }
   free(mem);
   free(own);
}


/* which views and samplers have their NPOT wrap filtered in the program (sgx544_tex_npot_wrap) */
#define NW_NPOT_W 63u
#define NW_NPOT_H 57u
#define NW_POT    64u

static bool
npot_wrap_case_form(unsigned w, unsigned h, enum pipe_texture_target target, enum pipe_format format,
                    enum pipe_tex_wrap ws, enum pipe_tex_wrap wt, enum pipe_tex_filter mag,
                    enum pipe_tex_filter min, enum pipe_tex_mipfilter mip, unsigned last, unsigned form,
                    unsigned lod_mode, struct sgx_npot_wrap *nw)
{
   struct pipe_resource res = {.format = format, .width0 = w, .height0 = h, .depth0 = 1,
                               .array_size = 1, .last_level = last, .target = target};
   struct pipe_sampler_view view = {.texture = &res, .format = format, .target = target};
   const struct pipe_sampler_state ss = {.wrap_s = ws, .wrap_t = wt, .mag_img_filter = mag,
                                         .min_img_filter = min, .min_mip_filter = mip};

   view.u.tex.last_level = last;
   return sgx544_tex_npot_wrap(&view, &ss, form, lod_mode, nw);
}

/* (FULL, the first form, as its tests were written) */
static bool
npot_wrap_case(unsigned w, unsigned h, enum pipe_texture_target target, enum pipe_format format,
               enum pipe_tex_wrap ws, enum pipe_tex_wrap wt, enum pipe_tex_filter mag,
               enum pipe_tex_filter min, enum pipe_tex_mipfilter mip, unsigned last,
               struct sgx_npot_wrap *nw)
{
   return npot_wrap_case_form(w, h, target, format, ws, wt, mag, min, mip, last, SGX_NPOT_WRAP_FORM_FULL,
                              SGX_NPOT_LOD_WRAP, nw);
}

static void
test_npot_wrap_units(void)
{
   const enum pipe_format rgba = PIPE_FORMAT_R8G8B8A8_UNORM;
   const enum pipe_tex_filter lin = PIPE_TEX_FILTER_LINEAR, near = PIPE_TEX_FILTER_NEAREST;
   const enum pipe_tex_wrap rep = PIPE_TEX_WRAP_REPEAT, mir = PIPE_TEX_WRAP_MIRROR_REPEAT,
                            clamp = PIPE_TEX_WRAP_CLAMP_TO_EDGE;
   struct sgx_npot_wrap nw;

   CHECK(npot_wrap_case(NW_NPOT_W, NW_NPOT_H, PIPE_TEXTURE_2D, rgba, rep, rep, lin, lin,
                        PIPE_TEX_MIPFILTER_NONE, 0, &nw) &&
            nw.axes == (SGX_NPOT_WRAP_S_FLAG | SGX_NPOT_WRAP_T_FLAG) && !nw.mirror &&
            nw.mip == SGX_NPOT_WRAP_MIP_NONE && nw.size[0] == NW_NPOT_W && nw.size[1] == NW_NPOT_H,
         "63x57 REPEAT LINEAR: both axes");
   CHECK(npot_wrap_case(NW_POT, NW_NPOT_H, PIPE_TEXTURE_2D, rgba, rep, rep, lin, lin,
                        PIPE_TEX_MIPFILTER_NONE, 0, &nw) && nw.axes == SGX_NPOT_WRAP_T_FLAG,
         "64x57: t alone");
   CHECK(npot_wrap_case(NW_NPOT_W, NW_NPOT_H, PIPE_TEXTURE_2D, rgba, mir, clamp, lin, lin,
                        PIPE_TEX_MIPFILTER_NONE, 0, &nw) && nw.axes == SGX_NPOT_WRAP_S_FLAG &&
            nw.mirror == SGX_NPOT_WRAP_S_FLAG,
         "MIRRORED_REPEAT s, CLAMP t: s, mirrored");
   CHECK(npot_wrap_case(NW_NPOT_W, NW_NPOT_H, PIPE_TEXTURE_2D, rgba, rep, rep, lin, lin,
                        PIPE_TEX_MIPFILTER_LINEAR, 5, &nw) && nw.mip == SGX_NPOT_WRAP_MIP_LINEAR &&
            nw.top == 5 && nw.mag_linear && nw.min_linear && !nw.mag_half,
         "LINEAR_MIPMAP_LINEAR: two levels");
   CHECK(npot_wrap_case(NW_NPOT_W, NW_NPOT_H, PIPE_TEXTURE_2D, rgba, rep, rep, lin, near,
                        PIPE_TEX_MIPFILTER_NEAREST, 5, &nw) && nw.mip == SGX_NPOT_WRAP_MIP_NEAREST &&
            nw.mag_linear && !nw.min_linear && nw.mag_half,
         "LINEAR to magnify beside NEAREST_MIPMAP_NEAREST: up to 0.5");
   CHECK(npot_wrap_case(NW_NPOT_W, NW_NPOT_H, PIPE_TEXTURE_2D, rgba, rep, rep, lin, lin,
                        PIPE_TEX_MIPFILTER_NONE, 5, &nw) && nw.mip == SGX_NPOT_WRAP_MIP_NONE && !nw.top,
         "levels without a mip filter: one");
   CHECK(npot_wrap_case(NW_NPOT_W, NW_NPOT_H, PIPE_TEXTURE_2D, rgba, rep, rep, near, lin,
                        PIPE_TEX_MIPFILTER_LINEAR, 5, &nw) && nw.axes == (SGX_NPOT_WRAP_S_FLAG | SGX_NPOT_WRAP_T_FLAG),
         "NEAREST to magnify, LINEAR to minify, both axes: done");
   CHECK(npot_wrap_case(NW_NPOT_W, NW_POT, PIPE_TEXTURE_2D, rgba, rep, rep, near, lin,
                        PIPE_TEX_MIPFILTER_LINEAR, 5, &nw) && nw.axes == SGX_NPOT_WRAP_S_FLAG,
         "NEAREST to magnify, LINEAR to minify, one axis: done");
   CHECK(npot_wrap_case(NW_NPOT_W, NW_POT, PIPE_TEXTURE_2D, rgba, rep, rep, near, lin,
                        PIPE_TEX_MIPFILTER_NONE, 0, &nw) && nw.axes == SGX_NPOT_WRAP_S_FLAG,
         "NEAREST to magnify, LINEAR to minify, one level: done");
   /* the draws that keep their one read */
   CHECK(!npot_wrap_case(NW_POT, NW_POT, PIPE_TEXTURE_2D, rgba, rep, mir, lin, lin,
                         PIPE_TEX_MIPFILTER_LINEAR, 6, &nw) && !nw.axes, "64x64: none");
   CHECK(!npot_wrap_case(NW_NPOT_W, NW_NPOT_H, PIPE_TEXTURE_2D, rgba, clamp, clamp, lin, lin,
                         PIPE_TEX_MIPFILTER_NONE, 0, &nw) && !nw.axes, "CLAMP: none");
   CHECK(!npot_wrap_case(NW_NPOT_W, NW_NPOT_H, PIPE_TEXTURE_2D, rgba, rep, rep, near, near,
                         PIPE_TEX_MIPFILTER_LINEAR, 5, &nw) && !nw.axes, "NEAREST both ways: none");
   CHECK(!npot_wrap_case(NW_NPOT_W, NW_POT, PIPE_TEXTURE_2D, rgba, clamp, rep, lin, lin,
                         PIPE_TEX_MIPFILTER_NONE, 0, &nw) && !nw.axes, "REPEAT on the POT axis only: none");
   CHECK(npot_wrap_case(NW_NPOT_W, NW_NPOT_H, PIPE_TEXTURE_2D_ARRAY, rgba, rep, rep, lin, lin,
                        PIPE_TEX_MIPFILTER_NONE, 0, &nw) && nw.axes, "a 2D array: done");
   CHECK(!npot_wrap_case(NW_NPOT_W, NW_NPOT_H, PIPE_TEXTURE_RECT, rgba, rep, rep, lin, lin,
                         PIPE_TEX_MIPFILTER_NONE, 0, &nw), "a rectangle: none");
   CHECK(!npot_wrap_case(NW_NPOT_W, NW_NPOT_H, PIPE_TEXTURE_2D, PIPE_FORMAT_Z24X8_UNORM, rep, rep, lin,
                         lin, PIPE_TEX_MIPFILTER_NONE, 0, &nw), "a 24-bit depth texture: none");
   /* BAND (and FLAT): the same units, with the form; and the NPOT mipmaps whose LOD the program works out */
   const unsigned band = SGX_NPOT_WRAP_FORM_BAND;
   CHECK(npot_wrap_case_form(NW_NPOT_W, NW_NPOT_H, PIPE_TEXTURE_2D, rgba, rep, rep, lin, lin,
                             PIPE_TEX_MIPFILTER_LINEAR, 5, band, SGX_NPOT_LOD_WRAP, &nw) &&
            nw.form == band && nw.axes == (SGX_NPOT_WRAP_S_FLAG | SGX_NPOT_WRAP_T_FLAG) && nw.lod_fix,
         "BAND LINEAR_MIPMAP_LINEAR: both axes, the program's LOD");
   CHECK(npot_wrap_case_form(NW_NPOT_W, NW_NPOT_H, PIPE_TEXTURE_2D, rgba, rep, rep, lin, lin,
                             PIPE_TEX_MIPFILTER_NONE, 0, band, SGX_NPOT_LOD_WRAP, &nw) &&
            nw.axes && !nw.lod_fix,
         "BAND one level: no LOD of its own");
   CHECK(npot_wrap_case_form(NW_NPOT_W, NW_NPOT_H, PIPE_TEXTURE_2D, rgba, rep, rep, near, near,
                             PIPE_TEX_MIPFILTER_LINEAR, 5, band, SGX_NPOT_LOD_WRAP, &nw) &&
            !nw.axes && nw.lod_fix && nw.mip == SGX_NPOT_WRAP_MIP_LINEAR,
         "BAND NEAREST_MIPMAP_LINEAR, NEAREST: the LOD alone");
   CHECK(npot_wrap_case_form(NW_NPOT_W, NW_NPOT_H, PIPE_TEXTURE_2D, rgba, rep, rep, lin, near,
                             PIPE_TEX_MIPFILTER_LINEAR, 5, band, SGX_NPOT_LOD_WRAP, &nw) &&
            nw.axes && nw.lod_fix && nw.mag_linear && !nw.min_linear && nw.mag_half,
         "BAND NEAREST_MIPMAP_LINEAR, LINEAR to magnify: both");
   CHECK(npot_wrap_case_form(NW_NPOT_W, NW_POT, PIPE_TEXTURE_2D, rgba, rep, rep, near, lin,
                             PIPE_TEX_MIPFILTER_LINEAR, 5, band, SGX_NPOT_LOD_WRAP, &nw) &&
            nw.axes == SGX_NPOT_WRAP_S_FLAG && nw.lod_fix,
         "BAND NEAREST to magnify, LINEAR to minify, one axis: the axis and the LOD");
   CHECK(!npot_wrap_case_form(NW_NPOT_W, NW_NPOT_H, PIPE_TEXTURE_2D, rgba, rep, rep, near, near,
                              PIPE_TEX_MIPFILTER_LINEAR, 5, band, SGX_NPOT_LOD_OFF, &nw),
         "SGX_NPOT_LOD=0: NEAREST both ways, none");
   CHECK(!npot_wrap_case_form(NW_NPOT_W, NW_NPOT_H, PIPE_TEXTURE_2D, rgba, clamp, clamp, lin, lin,
                              PIPE_TEX_MIPFILTER_LINEAR, 5, band, SGX_NPOT_LOD_WRAP, &nw),
         "CLAMP NPOT mipmap, SGX_NPOT_LOD=1: none");
   CHECK(npot_wrap_case_form(NW_NPOT_W, NW_NPOT_H, PIPE_TEXTURE_2D, rgba, clamp, clamp, lin, lin,
                             PIPE_TEX_MIPFILTER_LINEAR, 5, band, SGX_NPOT_LOD_ALL, &nw) &&
            !nw.axes && nw.lod_fix,
         "CLAMP NPOT mipmap, SGX_NPOT_LOD=2: the LOD alone");
   CHECK(!npot_wrap_case_form(NW_POT, NW_POT, PIPE_TEXTURE_2D, rgba, rep, rep, lin, lin,
                              PIPE_TEX_MIPFILTER_LINEAR, 6, band, SGX_NPOT_LOD_ALL, &nw),
         "64x64, SGX_NPOT_LOD=2: none");
   CHECK(!npot_wrap_case_form(NW_NPOT_W, NW_NPOT_H, PIPE_TEXTURE_2D, rgba, rep, rep, lin, lin,
                              PIPE_TEX_MIPFILTER_LINEAR, 5, 0, SGX_NPOT_LOD_ALL, &nw),
         "SGX_NPOT_WRAP=0: none");
   CHECK(npot_wrap_case_form(NW_NPOT_W, NW_NPOT_H, PIPE_TEXTURE_2D, rgba, rep, rep, near, near,
                             PIPE_TEX_MIPFILTER_LINEAR, 5, SGX_NPOT_WRAP_FORM_FULL, SGX_NPOT_LOD_ALL, &nw) == false,
         "FULL: no LOD of its own");
}

int
main(void)
{
   test_pad();
   test_twiddle_17x13();
   test_twiddle_100x30();
   test_twiddle_tall();
   test_twiddle_64x64();
   test_mip_offsets();
   test_round_trip();
   test_encoders_agree();
   test_rgbx();
   test_pad_edge();
   test_pad_edge();
   test_etc1();
   test_words();
   test_cube_face_stride();
   test_npot_chain();
   test_npot_wrap_units();
   test_refused();
   test_srgb_formats();
   test_pipe_state();
   test_z24();
   test_depth_copies();
   test_view_swizzle();
   test_snorm8();
   test_snorm16();
   test_srgb_copy();
   test_layer_stride();
   test_es3_swizzle();
   test_linear_layout();
   test_imported_strided();
   test_slices();
   test_slices_levels();
   test_slices_agree();
   test_level_reads();
   test_past_2048();
   if (failures) {
      printf("%d failures\n", failures);
      return 1;
   }
   printf("sgx_tex544: all passed\n");
   return 0;
}
