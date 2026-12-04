/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Host-tiled frames, for a core whose TA isn't driven (sgx_core.host_tiled):
 * the CPU writes the parameter buffer the TA would have (region headers,
 * control streams, object blocks) and the frame runs as a 3D-only transfer
 * job with DRM_POWERVR_SGX_EXT_SGX530_TRANSFER (docs/porting/cores/
 * sgx530-host-tiling.md).  The background object carries the clear
 * colour.  Triangles come shaded and clipped from the driver (the draw
 * module, on the CPU) in window coordinates with a colour per vertex, and
 * go in the streams of the tiles their bounding box touches; a tile no
 * triangle touches holds one zero-area object (an empty stream hangs the
 * 3D).
 */

#include <errno.h>
#include <math.h>
#include <stdio.h> /* EXP */
#include <stdlib.h>
#include <string.h>

#include "util/log.h"
#include "util/macros.h"
#include "util/u_math.h"

#include "sgx_frame.h"

/* ---- the parameter buffer: one per slot, its base 1 MiB aligned (the 3D
 * request base; streams and objects are offsets from it) */
#define HT_PB_ALIGN (1u << 20)
#define HT_BG 0x000         /* the background object block */
#define HT_PBE 0x080        /* the PBE words and the pitch, DMA'd at each tile's end */
#define HT_CLEAR 0x100      /* the clear object, first in every tile's stream */
#define HT_HEADERS 0x200    /* the region headers, 12 bytes a tile, then the
                               triangles' objects and the tiles' streams */
#define HT_OBJ_DWORDS 24    /* a triangle's object block (20 dwords), 16-byte aligned */
#define HT_MAX_COLOURS 64   /* a frame's colour programs */
#define HT_TILE_W 16
#define HT_TILE_H 16
#define HT_PART_TILES 16    /* region headers a transfer takes: a 17th stalls
                               the 3D, so a frame is a transfer per 16 tiles */
#define HT_PAGE 4096        /* an object block crossing one stalls the 3D */
#define HT_OBJS_PER_PAGE (HT_PAGE / (HT_OBJ_DWORDS * 4))
#define HT_BLOCK 64         /* a stream block: 7 entries, then the end or a
                               link; an 8th entry stalls the 3D */
#define HT_BLOCK_ENTRIES 7
/* an object's PDS control word, but its pixel size (b0-6): PDSTASK 16
 * (b25-29).  At 8, an object whose vertical edge is at x = 8 (mod 16) and
 * hides part of an earlier one in its tile stalls the 3D; at 16 none
 * does, over 16 nothing renders (2026-12-03). */
#define HT_OBJ_CTL ht_obj_ctl() /* EXP */
static uint32_t
ht_obj_ctl(void)
{
   const char *e = getenv("SGX_HT_CTL");

   return e ? strtoul(e, NULL, 0) : 0x20030000u;
}

/* EXP: SGX_HT_TILES=x0,y0,x1,y1 bins triangles into those tiles only */
static bool
ht_tile_on(unsigned x, unsigned y)
{
   static int r[4] = {-1};

   if (r[0] == -1) {
      const char *e = getenv("SGX_HT_TILES");

      if (!e || sscanf(e, "%d,%d,%d,%d", &r[0], &r[1], &r[2], &r[3]) != 4)
         r[0] = 0, r[1] = 0, r[2] = 1 << 20, r[3] = 1 << 20;
   }
   return (int)x >= r[0] && (int)y >= r[1] && (int)x <= r[2] && (int)y <= r[3];
}

/* triangle i's object block, objs page aligned: none crosses a page */
static uint32_t
ht_obj(uint32_t objs, unsigned i)
{
   return objs + i / HT_OBJS_PER_PAGE * HT_PAGE + i % HT_OBJS_PER_PAGE * HT_OBJ_DWORDS * 4;
}

/* entry e of the stream at byte offset `at`, in its blocks */
static uint32_t *
ht_entry(uint32_t *w, uint32_t at, unsigned e)
{
   return w + at / 4 + e / HT_BLOCK_ENTRIES * (HT_BLOCK / 4) + e % HT_BLOCK_ENTRIES * 2;
}

/* PDS data in 8-word blocks: DS0[k] / DS1[k] of rows of DS0 DS0 DS1 DS1 */
static uint32_t
ds_word(unsigned reg)
{
   unsigned k = reg & 0x3f, ds1 = reg >= 0x40;

   return (k >> 3) * 16 + ds1 * 8 + (k & 7);
}

static uint32_t
pds_rows(unsigned rows)
{
   return rows ? ds_word(0x40 + rows * 2 - 1) / 4 + 1 : 0;
}

/* a program of `rows` rows of DS0 DS0 DS1 DS1, then its code, into the PDS
 * pixel ring; its address, its data rows in *rows_out */
static uint32_t
pds_put(struct sgxws_ctx *c, const uint32_t *src, unsigned rows,
        unsigned code_words, uint32_t *rows_out)
{
   unsigned out = pds_rows(rows);
   uint32_t *p, va = sgxws_pds_pix_alloc(c, (out * 4 + code_words) * 4, &p);

   memset(p, 0, out * 16);
   for (unsigned i = 0; i < rows * 4; i++)
      p[ds_word((i >> 2) * 2 + (i & 1) + (i & 2 ? 0x40 : 0))] = src[i];
   memcpy(p + out * 4, src + rows * 4, code_words * 4);
   *rows_out = out;
   return va;
}

/* the PDS state word of a pixel program: rows, offset from PDS_EXEC_BASE */
static uint32_t
pds_state(struct sgxws_ctx *c, uint32_t va, uint32_t rows)
{
   return rows << 26 | (va - c->dev->heap_base[SGX_HEAP_PDSPIXEL]) >> 4;
}

/* DOUTU word 0: the task's code by its code base window, and its temporaries */
static uint32_t
doutu(struct sgxws_ctx *c, uint32_t use_va, unsigned temps)
{
   uint32_t off = use_va - c->dev->heap_base[SGX_HEAP_PIXSHADER];
   unsigned win = c->dev->usse_window_log2;
   uint32_t in = off & ((1u << win) - 1);

   return ((temps + 3) >> 2) << 24 | ((off >> win) + c->dev->usse_base_index[0]) |
          (c->dev->doutu_offset_bytes ? (in & ~7u) << 4 : (in >> 3) << 4);
}

/* PDS encodings (PDS.md) */
#define MOVS(r1, r2, a, b, dest)                                               \
   (0x07000000u | (r1) << 18 | (r2) << 13 | (a) << 11 | (b) << 9 | (dest))
#define DOUTU 5
#define DOUTD 3
#define ALU(op, s, s1, s2, dst)                                                \
   (0x07000000u | (uint32_t)(op) << 28 | (uint32_t)(s) << 27 | (s1) << 16 |     \
    (s2) << 9 | (dst))
#define AND(s1, s2, dst) ALU(0xc, 1, s1, s2, dst)
#define OR(s1, s2, dst) ALU(0xc, 0, s1, s2, dst)
#define S1_DS0(w) (2 * (w))
#define S1_IN(n) (2 * (0x40 + (n)))
#define S2_DS1(w) (2 * (w))
#define U_DS0(w) (w)
#define U_DS1(w) (0x40 + (w))
#define U_IN(n) (0x80 + (n))
#define SHL(src, n, dst) (0xf7000000u | (src) << 16 | (n) << 8 | (dst))
#define TST2(s2) (0x87000000u | (s2) << 9 | 0x100) /* p0 = src2 == 0 */
#define BRA_P0(t) (0x90000000u | (t))
#define HALT 0xaf000000u
#define DOUTU_DS0 0x07000305u /* DOUTU ds0[0], ds0[1] */
#define DOUTI_DS1 0x070418a2u /* DOUTI ds1[1] */

/* the PBE's words for the target: BGRA8888 rows (TEX.md section 4) */
#define PBE_SIDE_ALWAYS 0x200
#define PBE_SIDE_TWIDDLED 0x2000

struct sgxws_ht {
   struct sgxws_bo pb[SGXWS_MAX_SLOTS];
   uint32_t pb_size[SGXWS_MAX_SLOTS];
   /* the fixed programs: the background's secondary task, the end-of-tile
    * task (its PBE words by DMA, so no temporaries), the ptoff task, the
    * iterated colour's pixel task */
   uint32_t nop_use, eot_use, ptoff_use, iter_use;
   bool clear;
   uint32_t clear_argb;
   float clear_depth;
   /* the frame's triangles, in draw order (sgxws_ht_tri): the vertex words
    * (x << 16 | y in 16ths of a pixel from 0x4000), depths, colours, and the
    * tiles the bounding box touches */
   struct ht_tri {
      uint32_t v[3];
      float z[3];
      uint32_t argb[3];
      uint16_t tx0, ty0, tx1, ty1;
   } *tris;
   unsigned n_tris, max_tris;
};

static const uint32_t nop_shader[4] = {0x00000000, 0xfa440700, 0x00000000, 0xf8040140};
static const uint32_t ptoff_shader[2] = {0x00000000, 0xf8348000};
/* or o0, pa0, pa0 [skipinv end]: the iterated colour (mov hangs on this core) */
static const uint32_t iter_shader[2] = {0xa0000000, 0x50841009};

/* emit.t0 pa0, pa1, pa4 [f3_20 imm=16], then emit.t0 pa2, pa3, pa4 [end
 * f3_20 side]: the PBE words and pitch are pa0-pa4 (2026-12-01-1000) */
static void
eot_program(uint32_t *o, uint32_t side)
{
   for (int i = 0; i < 10; i += 2)
      o[i] = 0x00000000, o[i + 1] = 0xf8000140; /* nop */
   o[10] = 0xa4200084, o[11] = 0xfb200004;
   o[12] = (side & 0x3f) << 22 | 0xa0208184;
   o[13] = 0xfb240004 | (side & 0x3000) << 10 | (side >> 3 & 0x1f8);
}

int
sgxws_ht_init(struct sgxws_ctx *c)
{
   struct sgxws_ht *h = calloc(1, sizeof(*h));
   uint32_t eot[14];

   if (!h)
      return -ENOMEM;
   eot_program(eot, PBE_SIDE_ALWAYS | 4);
   h->nop_use = sgxws_usse_upload(c, false, nop_shader, 2, NULL, 0);
   h->eot_use = sgxws_usse_upload(c, false, eot, 7, NULL, 0);
   h->ptoff_use = sgxws_usse_upload(c, false, ptoff_shader, 1, NULL, 0);
   h->iter_use = sgxws_usse_upload(c, false, iter_shader, 1, NULL, 0);
   if (!h->nop_use || !h->eot_use || !h->ptoff_use || !h->iter_use) {
      free(h);
      return -ENOMEM;
   }
   c->ht = h;
   return 0;
}

void
sgxws_ht_fini(struct sgxws_ctx *c)
{
   struct sgxws_ht *h = c->ht;

   if (!h)
      return;
   for (unsigned i = 0; i < SGXWS_MAX_SLOTS; i++)
      if (h->pb_size[i])
         sgxws_bo_free(c->dev, &h->pb[i]);
   free(h->tris);
   free(h);
   c->ht = NULL;
}

void
sgxws_ht_begin(struct sgxws_ctx *c)
{
   c->ht->clear = false;
   c->ht->n_tris = 0;
}

void
sgxws_ht_clear(struct sgxws_ctx *c, uint32_t argb, float depth)
{
   c->ht->clear = true;
   c->ht->clear_argb = argb;
   c->ht->clear_depth = depth;
}

static uint32_t
unorm8(float x)
{
   return x >= 1.0f ? 255 : x > 0.0f ? (uint32_t)(x * 255.0f + 0.5f) : 0;
}

/* a vertex coordinate in 16ths of a pixel from 0x4000 (-1024 to 3071) */
static uint32_t
coord16(float p)
{
   long v = lroundf(CLAMP(p, -1024.0f, 3071.0f) * 16.0f) + 0x4000;

   return (uint32_t)CLAMP(v, 0, 0xffff);
}

int
sgxws_ht_tri(struct sgxws_ctx *c, const float xyz[3][3], const float rgba[3][4])
{
   struct sgxws_ht *h = c->ht;
   const struct sgxws_rt *s = c->rt;
   float x0 = INFINITY, y0 = INFINITY, x1 = -INFINITY, y1 = -INFINITY;
   struct ht_tri *t;

   if (!h || !s)
      return -ENOTSUP;
   for (int i = 0; i < 3; i++) {
      x0 = MIN2(x0, xyz[i][0]), x1 = MAX2(x1, xyz[i][0]);
      y0 = MIN2(y0, xyz[i][1]), y1 = MAX2(y1, xyz[i][1]);
   }
   /* off the target, or no pixel centre can be inside */
   if (!(x1 > 0 && y1 > 0 && x0 < s->w && y0 < s->h) || x0 == x1 || y0 == y1)
      return 0;
   if (h->n_tris == h->max_tris) {
      unsigned n = MAX2(64, 2 * h->max_tris);
      void *p = realloc(h->tris, n * sizeof(*h->tris));

      if (!p)
         return -ENOMEM;
      h->tris = p;
      h->max_tris = n;
   }
   t = &h->tris[h->n_tris++];
   for (int i = 0; i < 3; i++) {
      t->v[i] = coord16(xyz[i][0]) << 16 | coord16(xyz[i][1]);
      t->z[i] = CLAMP(xyz[i][2], 0.0f, 1.0f);
   }
   for (int i = 0; i < 3; i++)
      t->argb[i] = unorm8(rgba[i][3]) << 24 | unorm8(rgba[i][0]) << 16 |
                   unorm8(rgba[i][1]) << 8 | unorm8(rgba[i][2]);
   t->tx0 = (uint16_t)(MAX2(x0, 0.0f) / HT_TILE_W);
   t->ty0 = (uint16_t)(MAX2(y0, 0.0f) / HT_TILE_H);
   t->tx1 = (uint16_t)((MIN2(x1, (float)s->w) - 1e-3f) / HT_TILE_W);
   t->ty1 = (uint16_t)((MIN2(y1, (float)s->h) - 1e-3f) / HT_TILE_H);
   c->draws++;
   return 0;
}

/* the transfer's pixel event program (sgxtex's, for the SGX530 with the
 * end-of-tile's words by DMA): in1 & 8 -> the ptoff task; in1 & 2 -> DMA the
 * PBE words into pa0-pa4, then the end-of-tile task with the SGX535's tile
 * word (b28, the tile from in0 << 11, in1 b2 at b27) */
static uint32_t
pixel_event(struct sgxws_ctx *c, uint32_t pbe_va, uint32_t *rows)
{
   const uint32_t eot = doutu(c, c->ht->eot_use, 0);
   const uint32_t emit = doutu(c, c->ht->ptoff_use, 0);
   uint32_t p[16 + 28] = {
      /* rows of DS0 DS0 DS1 DS1 */
      emit, 0x00800000, eot, 0,
      emit, 0x00c00000, 8, 2,
      0x07f7f800, 0x08000000, 0, 0,
      pbe_va, 0x80000004, 0x10000000, 0,
      /* code */
      AND(S1_IN(1), S2_DS1(2), U_DS1(0x30)),
      TST2(S2_DS1(0x30)),
      BRA_P0(5),
      MOVS(0, 0, 0, 1, DOUTU),
      HALT,
      AND(S1_IN(1), S2_DS1(3), U_DS1(0x30)),
      TST2(S2_DS1(0x30)),
      BRA_P0(22),
      AND(S1_IN(1), S2_DS1(5), U_DS1(0x30)),
      TST2(S2_DS1(0x30)),
      BRA_P0(13),
      MOVS(1, 0, 0, 1, DOUTU),
      HALT,
      MOVS(3, 0, 0, 1, DOUTD),
      SHL(U_IN(0), 11, U_DS1(0x30)),
      AND(S1_DS0(4), S2_DS1(0x30), U_DS0(0x30)),
      OR(S1_DS0(0x30), S2_DS1(6), U_DS0(0x30)),
      SHL(U_IN(1), 25, U_DS1(0x30)),
      AND(S1_DS0(5), S2_DS1(0x30), U_DS1(0x30)),
      OR(S1_DS0(0x30), S2_DS1(0x30), U_DS0(0x30)),
      0x07000000u | 0x18 << 18 | 2 << 11 | 3 << 9 | DOUTU,
      HALT,
      AND(S1_IN(1), S2_DS1(4), U_DS1(0x30)),
      TST2(S2_DS1(0x30)),
      BRA_P0(27),
      MOVS(1, 0, 0, 1, DOUTU),
      HALT,
      HALT,
   };

   return pds_put(c, p, 4, 28, rows);
}

static int
pb_room(struct sgxws_ctx *c, uint32_t size)
{
   struct sgxws_ht *h = c->ht;
   unsigned s = c->slot;
   int e;

   if (h->pb_size[s] >= size)
      return 0;
   if (h->pb_size[s])
      sgxws_bo_free(c->dev, &h->pb[s]);
   h->pb_size[s] = 0;
   size = (size + 0xfff) & ~0xfffu;
   if ((e = sgxws_bo_alloc_heap(c->dev, &h->pb[s], SGX_HEAP_GENERAL, 0x1, size,
                                HT_PB_ALIGN)))
      return e;
   h->pb_size[s] = size;
   return 0;
}

/* an object block (the stock layout): the PDS words, (1.0, colour) per
 * vertex, ISP words A and B, 0x46124612, vertex format 0x42 (2 TSP words),
 * 0x40000000, then the vertices (x << 16 | y in 16ths of a pixel from 0x4000)
 * and their depths */
static void
object(uint32_t *o, const uint32_t pds[3], const uint32_t colour[3], uint32_t ispa,
       const uint32_t vtx[3], const float z[3])
{
   memcpy(o, pds, 3 * 4);
   for (int v = 0; v < 3; v++)
      o[3 + 2 * v] = 0x3f800000, o[4 + 2 * v] = colour[v];
   o[9] = ispa;
   o[10] = 0x000000f0; /* ISP word B: colour mask RGBA */
   o[11] = 0x46124612;
   o[12] = 0x42;
   o[13] = 0x40000000;
   for (int v = 0; v < 3; v++)
      o[14 + 2 * v] = vtx[v], o[15 + 2 * v] = fui(z[v]);
}

int
sgxws_ht_build(struct sgxws_ctx *c, struct sgxws_ht_job *j)
{
   struct sgxws_ht *h = c->ht;
   const struct sgxws_rt *s = c->rt;
   const struct sgxws_target *t = &c->target;
   unsigned nx = (s->w + HT_TILE_W - 1) / HT_TILE_W;
   unsigned ny = (s->h + HT_TILE_H - 1) / HT_TILE_H;
   unsigned tiles = nx * ny, n_entries = 0;
   uint32_t sec[4 * 1 + 4], sec_rows, sec_va, *w, base;
   uint32_t argbs[HT_MAX_COLOURS], prims[HT_MAX_COLOURS], iter_prim = 0;
   unsigned n_colours = 0;
   int e;

   if (!h->clear) {
      mesa_logw("sgx: a frame without a clear: not rendered on this core yet");
      return -ENOTSUP;
   }
   { /* EXP: SGX_HT_REPLAY=file replaces the frame's triangles (one a line);
      * SGX_HT_DUMP=dir writes each frame's to dir/<frame> */
      static unsigned frame;
      const char *rp = getenv("SGX_HT_REPLAY"), *dd = getenv("SGX_HT_DUMP");
      FILE *f;

      if (rp && h->n_tris && (f = fopen(rp, "r"))) {
         struct ht_tri t;

         h->n_tris = 0;
         while (fscanf(f, "%x %x %x %f %f %f %x %x %x %hu %hu %hu %hu", &t.v[0], &t.v[1],
                       &t.v[2], &t.z[0], &t.z[1], &t.z[2], &t.argb[0], &t.argb[1],
                       &t.argb[2], &t.tx0, &t.ty0, &t.tx1, &t.ty1) == 13) {
            if (h->n_tris == h->max_tris) {
               unsigned n = MAX2(64, 2 * h->max_tris);
               void *q = realloc(h->tris, n * sizeof(*h->tris));

               if (!q)
                  break;
               h->tris = q;
               h->max_tris = n;
            }
            h->tris[h->n_tris++] = t;
         }
         fclose(f);
         c->draws = h->n_tris;
      }
      if (dd) {
         char path[256];

         snprintf(path, sizeof(path), "%s/%u", dd, frame);
         if ((f = fopen(path, "w"))) {
            for (unsigned i = 0; i < h->n_tris; i++) {
               const struct ht_tri *t = &h->tris[i];

               fprintf(f, "%08x %08x %08x %.9g %.9g %.9g %08x %08x %08x %u %u %u %u\n",
                       t->v[0], t->v[1], t->v[2], t->z[0], t->z[1], t->z[2], t->argb[0],
                       t->argb[1], t->argb[2], t->tx0, t->ty0, t->tx1, t->ty1);
            }
            fclose(f);
         }
      }
      frame++;
   }
   if (c->draws != h->n_tris) {
      mesa_logw("sgx: draws the GPU would shade aren't rendered on this core");
      return -ENOTSUP;
   }
   /* the PBE writes rows here: the side word's twiddled bit changes nothing
    * (2026-12-02), so render targets are linear (sgx_tex_twiddled) */
   if (t->t1_layout == 0) {
      mesa_logw("sgx: a twiddled render target isn't written on this core");
      return -ENOTSUP;
   }

   /* the parameter buffer: the fixed blocks, the region headers, the
    * triangles' objects (page aligned, HT_OBJS_PER_PAGE a page), then each
    * tile's stream: the clear object, the tile's triangles in draw order (2
    * words an entry), and the end, in 64-byte blocks linked to the next */
   uint32_t *cnt = calloc(tiles, sizeof(*cnt)), *at = calloc(tiles, sizeof(*at));

   if (!cnt || !at) {
      free(cnt), free(at);
      return -ENOMEM;
   }
   for (unsigned i = 0; i < h->n_tris; i++) {
      const struct ht_tri *tri = &h->tris[i];

      for (unsigned y = tri->ty0; y <= tri->ty1; y++)
         for (unsigned x = tri->tx0; x <= tri->tx1; x++)
            if (ht_tile_on(x, y)) /* EXP */
               cnt[y * nx + x]++, n_entries++;
   }
   uint32_t objs = ALIGN_POT(HT_HEADERS + tiles * 12, HT_PAGE);
   uint32_t end = objs + DIV_ROUND_UP(h->n_tris, HT_OBJS_PER_PAGE) * HT_PAGE;

   for (unsigned i = 0; i < tiles; i++) {
      at[i] = end;
      end += DIV_ROUND_UP(cnt[i] + 1, HT_BLOCK_ENTRIES) * HT_BLOCK;
   }
   if ((e = pb_room(c, end))) {
      free(cnt), free(at);
      return e;
   }

   /* the programs: a nop secondary task, a primary task for each flat colour
    * (the clear's first) running `limm o0, #colour [skipinv end]`, and one
    * for triangles whose vertices differ: the iterator's packed colour
    * (DOUTI), and `or o0, pa0, pa0` once it has landed (DOUTU b19) */
   memset(sec, 0, sizeof(sec));
   sec[0] = doutu(c, h->nop_use, 0);
   sec[1] = 0x00000004;
   sec[4] = DOUTU_DS0;
   sec[5] = HALT;
   sec_va = pds_put(c, sec, 1, 2, &sec_rows);
   for (unsigned i = 0; i <= h->n_tris; i++) {
      const uint32_t *v = i ? h->tris[i - 1].argb : NULL;
      uint32_t argb = i ? v[0] : h->clear_argb;
      uint32_t prim[4 * 3 + 4], code[4], use, prim_rows, prim_va;
      unsigned k = 0;

      if (v && (v[1] != argb || v[2] != argb)) {
         if (iter_prim)
            continue;
         memset(prim, 0, sizeof(prim));
         prim[0] = doutu(c, h->iter_use, 0) | 1u << 19;
         prim[1] = 0x00000004;
         /* ds1[1]: no coordinate set, USE issue 10 (packed), four
          * components, gouraud, the last issue (2026-12-01) */
         prim[3] = 0x0ec0a00f;
         prim[12] = DOUTU_DS0;
         prim[13] = DOUTI_DS1;
         prim[14] = HALT;
         prim_va = pds_put(c, prim, 3, 3, &prim_rows);
         iter_prim = pds_state(c, prim_va, prim_rows);
         continue;
      }
      while (k < n_colours && argbs[k] != argb)
         k++;
      if (k < n_colours)
         continue;
      if (n_colours == HT_MAX_COLOURS) {
         mesa_logw("sgx: over %u colours in a frame: not rendered on this core yet",
                   HT_MAX_COLOURS);
         free(cnt), free(at);
         return -ENOTSUP;
      }
      code[0] = argb & 0x1fffff;
      code[1] = 0xfca40001 | (argb >> 21 & 0x1f) << 4 | (argb >> 26) << 12;
      unsigned li = getenv("SGX_HT_LIMM") ? strtoul(getenv("SGX_HT_LIMM"), NULL, 0) : 0; /* EXP */
      if (li == 1)
         code[1] &= ~(1u << 23);                 /* no skipinv */
      if (li == 2)                               /* limm [skipinv]; nop [end] */
         code[1] &= ~(1u << 18), code[2] = 0x00000000, code[3] = 0xf8040140;
      if (!(use = sgxws_usse_upload(c, false, code, li == 2 ? 2 : 1, NULL, 0))) {
         free(cnt), free(at);
         return -ENOMEM;
      }
      static uint32_t first_use; /* EXP */
      if (!n_colours)
         first_use = use;
      if (getenv("SGX_HT_SAMEUSE"))
         use = first_use;
      memset(prim, 0, sizeof(prim));
      prim[0] = doutu(c, use, 0);
      prim[1] = 0x00000004; /* an untextured pixel task */
      prim[12] = DOUTU_DS0;
      prim[13] = HALT;
      prim_va = pds_put(c, prim, 3, 2, &prim_rows);
      argbs[n_colours] = argb;
      prims[n_colours++] = pds_state(c, prim_va, prim_rows);
   }

   /* PDS secondary, control (PDSTASK 8, pixel size 1: the background
    * block's; objects take HT_OBJ_CTL), primary */
   const uint32_t clear_pds[3] = {pds_state(c, sec_va, sec_rows), 0x10030001, prims[0]};

   base = h->pb[c->slot].va;
   w = h->pb[c->slot].map;
   memset(w, 0, end);

   /* the background object (the stock render's form): the clear's PDS words;
    * (u, v) per vertex; vertex format 2; three vertices of x << 16 | y in
    * 16ths of a pixel from 0x4000, each with depth 1.0.  The clear object
    * hides it everywhere. */
   memcpy(w + HT_BG / 4, clear_pds, sizeof(clear_pds));
   w[HT_BG / 4 + 5] = w[HT_BG / 4 + 8] = 0x3f800000;
   w[HT_BG / 4 + 9] = 2;
   w[HT_BG / 4 + 11] = 0x40004000;
   w[HT_BG / 4 + 13] = (0x4000 + 16 * s->w) << 16 | 0x4000;
   w[HT_BG / 4 + 15] = 0x40000000 | (0x4000 + 16 * s->h);
   w[HT_BG / 4 + 12] = w[HT_BG / 4 + 14] = w[HT_BG / 4 + 16] = 0x3f800000;

   /* the PBE words, then the pitch (SGX530: the extent at 12 bits a field,
    * write enable, the pitch in the emits' third operand) */
   w[HT_PBE / 4 + 0] = 0;
   w[HT_PBE / 4 + 1] = (s->h - 1) << 12 | (s->w - 1);
   w[HT_PBE / 4 + 2] = 0x8000;
   w[HT_PBE / 4 + 3] = t->va & ~3u;
   w[HT_PBE / 4 + 4] = (t->stride - 1) >> 1;

   /* The clear as an object, as the stock driver draws it: one triangle over
    * the whole target, first in every tile's stream.  Tiles where the
    * background object shows beside another object stall the 3D; with the
    * clear object over it they don't (2026-12-03).  ISP word A: depth always,
    * no depth write. */
   {
      const uint32_t colour[3] = {h->clear_argb, h->clear_argb, h->clear_argb};
      const uint32_t vtx[3] = {(0x4000 + 32 * s->w) << 16 | 0x4000,
                               0x40000000 | (0x4000 + 32 * s->h), 0x40004000};
      const float z[3] = {h->clear_depth, h->clear_depth, h->clear_depth};
      const uint32_t pds[3] = {getenv("SGX_HT_NOSEC") && (strtoul(getenv("SGX_HT_NOSEC"), NULL, 0) & 4) ? 0 : clear_pds[0], HT_OBJ_CTL | 1, clear_pds[2]}; /* EXP */

      unsigned X = getenv("SGX_HT_X") ? strtoul(getenv("SGX_HT_X"), NULL, 0) : 0; /* EXP */

      object(w + HT_CLEAR / 4, pds, colour, X & 4 ? 0x01c00200 : 0x01d00200, vtx, z);
      if (X & 3) { /* EXP: the stock's form: no ISP word B; X&1: no programs */
         uint32_t *o = w + HT_CLEAR / 4;

         if (X & 1)
            o[0] = o[1] = o[2] = 0;
         o[9] = 0x01e00000;
         o[10] = 0x46124612;
         o[11] = 0x42;
         o[12] = 0x40000000;
         for (int v = 0; v < 3; v++)
            o[13 + 2 * v] = vtx[v], o[14 + 2 * v] = fui(z[v]);
         o[19] = 0;
      }
   }
   /* the triangles, each with its colour's program; an iterated one takes
    * two primary attributes a pixel (one never ends the render) */
   for (unsigned i = 0; i < h->n_tris; i++) {
      const struct ht_tri *tri = &h->tris[i];
      bool iter = tri->argb[1] != tri->argb[0] || tri->argb[2] != tri->argb[0];
      uint32_t pds[3] = {clear_pds[0], HT_OBJ_CTL | (iter ? 2 : 1), iter_prim};
      unsigned k = 0;

      if (!iter) {
         while (argbs[k] != tri->argb[0])
            k++;
         pds[2] = prims[k];
      }
      if (getenv("SGX_HT_ONEPROG")) /* EXP: every object on the clear's program */
         pds[2] = prims[0];
      { /* EXP: no secondary task: 1 iterated objects, 2 flat ones */
         unsigned ns = getenv("SGX_HT_NOSEC") ? strtoul(getenv("SGX_HT_NOSEC"), NULL, 0) : 0;

         if ((iter && (ns & 1)) || (!iter && (ns & 2)))
            pds[0] = 0;
      }
      if (getenv("SGX_HT_X") && (strtoul(getenv("SGX_HT_X"), NULL, 0) & 4)) { /* EXP */
         float zz = 1.0f - (float)(i + 1) / (float)(h->n_tris + 2);
         const float z3[3] = {zz, zz, zz};

         object(w + ht_obj(objs, i) / 4, pds, tri->argb, 0x00400200, tri->v, z3);
      } else
      object(w + ht_obj(objs, i) / 4, pds, tri->argb, 0x01d00200, tri->v, tri->z);
   }
   /* the streams */
   for (unsigned i = 0; i < tiles; i++) {
      w[at[i] / 4] = getenv("SGX_HT_X") && (strtoul(getenv("SGX_HT_X"), NULL, 0) & 3) ? 0x4468ffff : 0x44a8ffff; /* EXP */
      w[at[i] / 4 + 1] = HT_CLEAR / 4 + 9;
      cnt[i] = 1;
   }
   for (unsigned i = 0; i < h->n_tris; i++) {
      const struct ht_tri *tri = &h->tris[i];

      for (unsigned y = tri->ty0; y <= tri->ty1; y++)
         for (unsigned x = tri->tx0; x <= tri->tx1; x++) {
            if (!ht_tile_on(x, y)) /* EXP */
               continue;
            uint32_t *st = ht_entry(w, at[y * nx + x], cnt[y * nx + x]++);

            st[0] = 0x44a8ffff;
            st[1] = ht_obj(objs, i) / 4 + 9;
         }
   }
   /* a region header per tile, row by row at 8-pixel positions; each
    * transfer's 16 (HT_PART_TILES) end with b31 and b28 on the last */
   for (unsigned i = 0; i < tiles; i++) {
      uint32_t *r = w + HT_HEADERS / 4 + 3 * i;
      unsigned last = (cnt[i] - 1) / HT_BLOCK_ENTRIES;

      /* each full block's link (the pair 0x80000000, the next block's
       * byte offset), then the end after the last entry */
      for (unsigned b = 0; b < last; b++) {
         w[at[i] / 4 + b * (HT_BLOCK / 4) + 14] = 0x80000000;
         w[at[i] / 4 + b * (HT_BLOCK / 4) + 15] = at[i] + (b + 1) * HT_BLOCK;
      }
      w[at[i] / 4 + last * (HT_BLOCK / 4) + ((cnt[i] - 1) % HT_BLOCK_ENTRIES + 1) * 2] =
         0xc0000000;
      r[0] = (i % nx) * (HT_TILE_W / 8) << 16 | (i / nx) * (HT_TILE_H / 8);
      r[1] = at[i];
      r[2] = 0;
   }
   for (unsigned i = HT_PART_TILES - 1; i < tiles - 1; i += HT_PART_TILES)
      w[HT_HEADERS / 4 + 3 * i] |= 0x90000000;
   w[HT_HEADERS / 4 + 3 * (tiles - 1)] |= 0x90000000;
   free(cnt), free(at);
   sgxws_bo_cpu_written(&h->pb[c->slot]);
   if (c->dev->verbose)
      mesa_logi("sgx: host-tiled frame: %u triangles, %u stream entries, parameter "
                "buffer %#x bytes", h->n_tris, n_entries, end);

   j->bg_block = base + HT_BG;
   j->pixel_event = pixel_event(c, base + HT_PBE, &j->pixel_event_rows);
   j->region_headers = base + HT_HEADERS;
   j->n_parts = DIV_ROUND_UP(tiles, HT_PART_TILES);
   j->part_stride = HT_PART_TILES * 12;
   j->last_tile_x = nx - 1;
   j->last_tile_y = ny - 1;
   j->bg_depth = h->clear_depth;
   j->pb = &h->pb[c->slot];
   return 0;
}
