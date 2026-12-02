/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Host-tiled frames, for a core whose TA isn't driven (sgx_core.host_tiled):
 * the CPU writes the parameter buffer the TA would have (region headers,
 * control streams, object blocks) and the frame runs as a 3D-only transfer
 * job with DRM_POWERVR_SGX_EXT_SGX530_TRANSFER (docs/porting/cores/
 * sgx530-host-tiling.md).  So far the frame is its clear: the background
 * object carries the clear colour, and every tile's stream holds one
 * zero-area object (an empty stream hangs the 3D).
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "util/log.h"

#include "sgx_frame.h"

/* ---- the parameter buffer: one per slot, its base 1 MiB aligned (the 3D
 * request base; streams and objects are offsets from it) */
#define HT_PB_ALIGN (1u << 20)
#define HT_BG 0x000         /* the background object block */
#define HT_PBE 0x080        /* the PBE words and the pitch, DMA'd at each tile's end */
#define HT_OBJ 0x100        /* the zero-area object */
#define HT_STREAM 0x180     /* the stream every tile shares */
#define HT_HEADERS 0x200    /* the region headers, 12 bytes a tile */
#define HT_TILE_W 16
#define HT_TILE_H 16
#define HT_MAX_TILES 16     /* region headers a transfer takes (2026-12-02) */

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

/* LIMM o0, #v [skipinv end] (ISA.md) */
static void
limm_o0_end(uint32_t *w, uint32_t v)
{
   w[0] = v & 0x1fffff;
   w[1] = 0xfca40001 | (v >> 21 & 0x1f) << 4 | (v >> 26) << 12;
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

/* the PBE's words for the target: BGRA8888 rows (TEX.md section 4) */
#define PBE_SIDE_ALWAYS 0x200
#define PBE_SIDE_TWIDDLED 0x2000

struct sgxws_ht {
   struct sgxws_bo pb[SGXWS_MAX_SLOTS];
   uint32_t pb_size[SGXWS_MAX_SLOTS];
   /* the fixed programs: the background's secondary task, the end-of-tile
    * task (its PBE words by DMA, so no temporaries), the ptoff task */
   uint32_t nop_use, eot_use, ptoff_use;
   bool clear;
   uint32_t clear_argb;
   float clear_depth;
};

static const uint32_t nop_shader[4] = {0x00000000, 0xfa440700, 0x00000000, 0xf8040140};
static const uint32_t ptoff_shader[2] = {0x00000000, 0xf8348000};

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
   if (!h->nop_use || !h->eot_use || !h->ptoff_use) {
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
   free(h);
   c->ht = NULL;
}

void
sgxws_ht_begin(struct sgxws_ctx *c)
{
   c->ht->clear = false;
}

void
sgxws_ht_clear(struct sgxws_ctx *c, uint32_t argb, float depth)
{
   c->ht->clear = true;
   c->ht->clear_argb = argb;
   c->ht->clear_depth = depth;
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

int
sgxws_ht_build(struct sgxws_ctx *c, struct sgxws_ht_job *j)
{
   struct sgxws_ht *h = c->ht;
   const struct sgxws_rt *s = c->rt;
   const struct sgxws_target *t = &c->target;
   unsigned nx = (s->w + HT_TILE_W - 1) / HT_TILE_W;
   unsigned ny = (s->h + HT_TILE_H - 1) / HT_TILE_H;
   uint32_t sec[4 * 1 + 4], prim[4 * 3 + 4], clr[2];
   uint32_t sec_rows, prim_rows, sec_va, prim_va, clear_use, *w, base;
   int e;

   if (!h->clear) {
      mesa_logw("sgx: a frame without a clear: not rendered on this core yet");
      return -ENOTSUP;
   }
   if (c->draws) {
      mesa_logw("sgx: draws aren't rendered on this core yet");
      return -ENOTSUP;
   }
   /* a 17th region header stalls the 3D: any 16 render, more never finish */
   if (nx * ny > HT_MAX_TILES) {
      mesa_logw("sgx: a %ux%u target is over %u tiles: not rendered on this core yet",
                s->w, s->h, HT_MAX_TILES);
      return -ENOTSUP;
   }
   if ((e = pb_room(c, HT_HEADERS + nx * ny * 12)))
      return e;

   /* the background's programs: a nop secondary task, a primary task running
    * `limm o0, #clear [skipinv end]` */
   limm_o0_end(clr, h->clear_argb);
   if (!(clear_use = sgxws_usse_upload(c, false, clr, 1, NULL, 0)))
      return -ENOMEM;
   memset(sec, 0, sizeof(sec));
   sec[0] = doutu(c, h->nop_use, 0);
   sec[1] = 0x00000004;
   sec[4] = DOUTU_DS0;
   sec[5] = HALT;
   sec_va = pds_put(c, sec, 1, 2, &sec_rows);
   memset(prim, 0, sizeof(prim));
   prim[0] = doutu(c, clear_use, 0);
   prim[1] = 0x00000004; /* an untextured pixel task */
   prim[12] = DOUTU_DS0;
   prim[13] = HALT;
   prim_va = pds_put(c, prim, 3, 2, &prim_rows);

   base = h->pb[c->slot].va;
   w = h->pb[c->slot].map;
   memset(w, 0, HT_HEADERS);

   /* the background object (the stock render's form): PDS secondary, control
    * (PDSTASK 8, pixel size 1), primary; (u, v) per vertex; vertex format 2;
    * three vertices of x << 16 | y in 16ths of a pixel from 0x4000 */
   w[HT_BG / 4 + 0] = pds_state(c, sec_va, sec_rows);
   w[HT_BG / 4 + 1] = 0x10030001;
   w[HT_BG / 4 + 2] = pds_state(c, prim_va, prim_rows);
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

   /* the zero-area object: the background's programs, (1.0, colour) per
    * vertex, ISP words, vertex format 0x42, three vertices at (0, 0) */
   {
      uint32_t *o = w + HT_OBJ / 4;
      static const uint32_t isp[5] = {0x01d00200, 0x000000f0, 0x46124612, 0x00000042,
                                      0x40000000};

      o[0] = w[HT_BG / 4 + 0];
      o[1] = w[HT_BG / 4 + 1];
      o[2] = w[HT_BG / 4 + 2];
      for (int i = 0; i < 3; i++)
         o[3 + 2 * i] = 0x3f800000;
      memcpy(o + 9, isp, sizeof(isp));
      for (int i = 0; i < 3; i++) {
         o[14 + 2 * i] = 0x40004000;
         o[15 + 2 * i] = 0x3f800000;
      }
   }
   /* the stream: the object (its ISP word A, in dwords), then the end */
   w[HT_STREAM / 4 + 0] = 0x44a8ffff;
   w[HT_STREAM / 4 + 1] = HT_OBJ / 4 + 9;
   w[HT_STREAM / 4 + 2] = 0xc0000000;
   /* a region header per tile, row by row at 8-pixel positions, all on the
    * one stream; the last with b31 and b28 */
   for (unsigned i = 0; i < nx * ny; i++) {
      uint32_t *r = w + HT_HEADERS / 4 + 3 * i;

      r[0] = (i % nx) * (HT_TILE_W / 8) << 16 | (i / nx) * (HT_TILE_H / 8);
      r[1] = HT_STREAM;
      r[2] = 0;
   }
   w[HT_HEADERS / 4 + 3 * (nx * ny - 1)] |= 0x90000000;
   sgxws_bo_cpu_written(&h->pb[c->slot]);

   j->bg_block = base + HT_BG;
   j->pixel_event = pixel_event(c, base + HT_PBE, &j->pixel_event_rows);
   j->region_headers = base + HT_HEADERS;
   j->last_tile_x = nx - 1;
   j->last_tile_y = ny - 1;
   j->bg_depth = h->clear_depth;
   j->pb = &h->pb[c->slot];
   return 0;
}
