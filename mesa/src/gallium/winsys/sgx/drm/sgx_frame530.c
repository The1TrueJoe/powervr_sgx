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
 * color.  Triangles come shaded and clipped from the driver (the draw
 * module, on the CPU) in window coordinates with a color per vertex, and
 * go in the streams of the tiles their bounding box touches; a tile no
 * triangle touches holds one zero-area object (an empty stream hangs the
 * 3D).
 */

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util/log.h"
#include "util/macros.h"
#include "util/u_math.h"

#include "sgx_frame.h"
#include "sgx_pds.h"

/* ---- the parameter buffer: one per slot, its base 1 MiB aligned (the 3D
 * request base; streams and objects are offsets from it) */
#define HT_PB_ALIGN (1u << 20)
#define HT_BG 0x000         /* the background object block */
#define HT_PBE 0x080        /* the PBE words and the pitch, DMA'd at each tile's end */
#define HT_CLEAR 0x100      /* the clear object, first in every tile's stream */
#define HT_HEADERS 0x200    /* the region headers, 12 bytes a tile, then the
                               triangles' objects and the tiles' streams */
#define HT_MAX_COLORS 64   /* a frame's color programs */
#define HT_ITER 0xff       /* a triangle's iterated color (ht_tri.color) */
#define HT_MAX_TEXS 16      /* a frame's textures */
#define HT_MAX_PROGS 16     /* a frame's compiled programs */
#define HT_TILE_W 16
#define HT_TILE_H 16
#define HT_PAGE 4096        /* an object block crossing one stalls the 3D */
#define HT_BLOCK 64         /* a stream block: 7 entries, then the end or a
                               link; an 8th entry stalls the 3D */
#define HT_BLOCK_ENTRIES 7
/* an object's PDS control word, but its pixel size (b0-6) and PDSTASK
 * (b25-29, the core's ht_obj_pdstask).  On the SGX530 at 8, an object
 * whose vertical edge is at x = 8 (mod 16) and hides part of an earlier
 * one in its tile stalls the 3D; at 16 none does, over 16 nothing renders
 * (2026-12-03).  b15 on the SGX530: without it on
 * every object, the clear's included, a tile where objects split 4x4
 * blocks stalls the 3D (2026-12-04). */
#define HT_PDSTASK(n) ((uint32_t)(n) << 25)
/* the control word of an object with pixel size 0 */
static uint32_t
ht_obj_base(const struct sgxws_ctx *c)
{
   return c->dev->core->ht_obj_ctl | HT_PDSTASK(c->dev->core->ht_obj_pdstask);
}
/* the same on the TA route, where a core may take another PDSTASK */
static uint32_t
ta_obj_base(const struct sgxws_ctx *c)
{
   const struct sgx_core *core = c->dev->core;

   return core->ht_obj_ctl |
          HT_PDSTASK(core->ht_ta_obj_pdstask ? core->ht_ta_obj_pdstask : core->ht_obj_pdstask);
}
/* the PDSTASK a pixel size takes: the size in fours times PDSTASK at most
 * 256.  Programs over that reset the GPU from about 290 (36 x 8; 20 x 16
 * now and then); PDSTASK over 16 always does (2026-12-07) */
static uint32_t
ht_obj_ctl(const struct sgxws_ctx *c, unsigned psize)
{
   return c->dev->core->ht_obj_ctl |
          HT_PDSTASK(MIN2(c->dev->core->ht_obj_pdstask, 256u / align(psize, 4))) | psize;
}

/* Probe hooks for a core's unmeasured words, read once: SGX_HT_DOUTD_OR
 * (bits ORed into a secondary program's DOUTD control words),
 * SGX_HT_PROG_CTL_OR (into a compiled program object's PDS control word),
 * SGX_HT_PROG_PDSTASK (that word's PDSTASK, replacing the core's), and
 * SGX_HT_DOUTU1_OR, SGX_HT_DOUTU2 (into DOUTU word 1, and word 2, of a flat
 * or compiled object's primary program), SGX_HT_TEMPS_ADD (the temporaries
 * granted: a program's own count and this many) and SGX_HT_PSIZE_ADD (as
 * many more registers in a compiled object's pixel size). */
enum {
   HT_HOOK_DOUTD_OR,
   HT_HOOK_PROG_CTL_OR,
   HT_HOOK_PROG_PDSTASK,
   HT_HOOK_DOUTU1_OR,
   HT_HOOK_DOUTU2,
   HT_HOOK_TEMPS_ADD,
   HT_HOOK_PSIZE_ADD,
   HT_HOOKS
};

static uint32_t
ht_hook(unsigned k)
{
   static const char *const names[HT_HOOKS] = {
      "SGX_HT_DOUTD_OR", "SGX_HT_PROG_CTL_OR", "SGX_HT_PROG_PDSTASK", "SGX_HT_DOUTU1_OR",
      "SGX_HT_DOUTU2", "SGX_HT_TEMPS_ADD", "SGX_HT_PSIZE_ADD"};
   static uint32_t val[HT_HOOKS];
   static bool set[HT_HOOKS], read;

   if (!read) {
      for (unsigned i = 0; i < HT_HOOKS; i++) {
         const char *e = getenv(names[i]);

         set[i] = e && *e;
         val[i] = set[i] ? strtoul(e, NULL, 0) : 0;
      }
      read = true;
   }
   return set[k] ? val[k] : k == HT_HOOK_PROG_PDSTASK || k == HT_HOOK_TEMPS_ADD ? UINT32_MAX : 0;
}

/* DOUTU words 1 and 2's grant of a pixel task's temporaries, on a core
 * that grants them there (ht_doutu1_temps).  On the SGX535 a compiled
 * program needs more than its own count (5 temporaries drew a quarter of
 * their pixels wrong with 8 or 9 granted, right with 10; 2026-12-26) for a
 * reason not yet known, so at least 31, else twice the count in fours.
 * dEQP-GLES2 passes with 31 granted to every task. */
static void
doutu_temps(const struct sgxws_ctx *c, unsigned temps, uint32_t prim[3])
{
   if (!c->dev->core->ht_doutu1_temps)
      return;
   if (ht_hook(HT_HOOK_TEMPS_ADD) != UINT32_MAX)
      temps = MIN2(temps + ht_hook(HT_HOOK_TEMPS_ADD), 63);
   else
      temps = MIN2(MAX2(ALIGN_POT(2 * temps, 4), 31), 63);
   prim[1] |= (temps & 31u) << 27;
   prim[2] |= temps >> 5;
}

/* a compiled program object's control word */
static uint32_t
ht_prog_ctl(const struct sgxws_ctx *c, unsigned psize)
{
   uint32_t ctl = ht_obj_ctl(c, psize + ht_hook(HT_HOOK_PSIZE_ADD));
   uint32_t task = ht_hook(HT_HOOK_PROG_PDSTASK);

   if (task != UINT32_MAX)
      ctl = (ctl & ~HT_PDSTASK(0x1f)) | HT_PDSTASK(task & 0x1f);
   return ctl | ht_hook(HT_HOOK_PROG_CTL_OR);
}
/* ISP word A: depth always, no depth write, ISPB follows; B: RGBA written */
#define HT_ISPA_DEFAULT 0x01d00200u
#define HT_ISPB_DEFAULT 0x000000f0u
/* the clear's: depth always, written (the depth the later triangles test) */
#define HT_ISPA_CLEAR 0x01c00200u
#define HT_ISP 9 /* the ISP words' dword in a color object */
#define HT_ISPA_ISPC (1u << 8) /* ISP word C follows B */
/* the clear's ISPC: always, zpass replace (its reference, ISPA b0-7) */
#define HT_ISPC_CLEAR 0x0e0200ffu
/* a stream entry's object word: b22-23 count the ISP words (the stock
 * streams: 0x4468ffff for A alone, 0x44a8ffff for A and B) */
#define HT_STREAM_OBJ(isp) ((isp)->a & HT_ISPA_ISPC ? 0x44e8ffffu : 0x44a8ffffu)

/* entry e of the stream at byte offset `at`, in its blocks */
static uint32_t *
ht_entry(uint32_t *w, uint32_t at, unsigned e)
{
   return w + at / 4 + e / HT_BLOCK_ENTRIES * (HT_BLOCK / 4) + e % HT_BLOCK_ENTRIES * 2;
}

/* where DS0[k] / DS1[k] (reg 0x40 + k) lie in the PDS data: rows of DS0 DS0
 * DS1 DS1, or blocks of eight words of each (pds_interleave_2dwords) */
static uint32_t
ds_word(const struct sgx_core *core, unsigned reg)
{
   unsigned k = reg & 0x3f, ds1 = reg >= 0x40;

   if (core->pds_interleave_2dwords)
      return (k >> 1) * 4 + ds1 * 2 + (k & 1);
   return (k >> 3) * 16 + ds1 * 8 + (k & 7);
}

static uint32_t
pds_rows(const struct sgx_core *core, unsigned rows)
{
   return rows ? ds_word(core, 0x40 + rows * 2 - 1) / 4 + 1 : 0;
}

/* a program of `rows` rows of DS0 DS0 DS1 DS1, then its code, into the PDS
 * pixel ring; its address, its data rows in *rows_out */
static uint32_t
pds_put(struct sgxws_ctx *c, const uint32_t *src, unsigned rows,
        unsigned code_words, uint32_t *rows_out)
{
   const struct sgx_core *core = c->dev->core;
   unsigned out = pds_rows(core, rows);
   uint32_t *p, va = sgxws_pds_pix_alloc(c, (out * 4 + code_words) * 4, &p);

   memset(p, 0, out * 16);
   for (unsigned i = 0; i < rows * 4; i++)
      p[ds_word(core, (i >> 2) * 2 + (i & 1) + (i & 2 ? 0x40 : 0))] = src[i];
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

struct sgxws_ht {
   struct sgxws_bo pb[SGXWS_MAX_SLOTS];
   uint32_t pb_size[SGXWS_MAX_SLOTS];
   /* the fixed programs: the background's secondary task, the end-of-tile
    * task (its PBE words by DMA, so no temporaries), the ptoff task, the
    * iterated color's pixel task */
   uint32_t nop_use, eot_use, ptoff_use, iter_use, mod_use;
   /* the TA route's vertex programs (sgxws_dev.native_ta): a state update's,
    * the stream end's and the vertices' (window position, color) */
   uint32_t ta_state_use, ta_close_use, ta_vtx_use;
   bool clear;
   uint32_t clear_argb;
   float clear_depth;
   bool clear_z;      /* the depth is cleared */
   int clear_stencil; /* -1: not cleared */
   /* the ISP words the next triangles take, by face (sgxws_ht_state) */
   struct sgxws_ht_isp isp[2];
   /* the tiles the next triangles may be binned to (sgxws_ht_tile_window) */
   bool win_on;
   uint16_t win[4];
   bool win_used; /* a triangle of this frame was binned to a window */
   /* the frame's triangles, in draw order (sgxws_ht_tri): the vertex words
    * (x << 16 | y in 16ths of a pixel from 0x4000), depths, colors or the
    * texture (an index into texs, else -1) and its coordinates, and the
    * tiles the bounding box touches */
   struct ht_tri {
      uint32_t v[3];
      float z[3];
      float rhw[3]; /* 1/w, the TSP's first word */
      uint32_t argb[3];
      float uv[3][2];
      int tex;
      int prog;      /* a compiled program's (progs), else -1 */
      uint32_t obj;  /* its object block's byte offset (sgxws_ht_build) */
      unsigned sets; /* prog: its vertices' coordinate sets, in set_data */
      unsigned sa, n_sa; /* prog: its secondary attributes' words, in sa_data */
      bool modulate; /* textured: the texel times argb */
      uint8_t color; /* flat: its color's program (sgxws_ht_build), else HT_ITER */
      struct sgxws_ht_isp isp;
      uint16_t tx0, ty0, tx1, ty1;
      unsigned n_bins; /* its tiles, in bins (sgxws_ht_build) */
   } *tris;
   unsigned n_tris, max_tris;
   uint32_t *bins; /* the frame's triangles' tiles, in draw order */
   unsigned max_bins;
   struct sgxws_ht_tex texs[HT_MAX_TEXS];
   unsigned n_texs;
   struct sgxws_ht_prog progs[HT_MAX_PROGS];
   unsigned n_progs;
   unsigned last_tex, last_prog; /* the last triangle's, checked first */
   float *set_data; /* the compiled programs' triangles' coordinate sets */
   unsigned n_set_data, max_set_data;
   /* and their secondary attributes, a block a draw (16-byte aligned) */
   uint32_t *sa_data;
   /* the last two blocks, reused (a program reading gl_FrontFacing
    * alternates two, sgx_draw530.c) */
   unsigned n_sa_data, max_sa_data, last_sa[2], last_n_sa[2];
   /* the draw's constants in memory (sgxws_ht_const_mem), copied into
    * sa_data once (mem_at, -1 not yet) for the SA blocks that read it, and
    * those blocks' base words, patched at build with its address */
   const struct sgxws_const_mem *mem;
   int mem_at;
   unsigned mem_sa_base;
   struct ht_reloc {
      unsigned at;  /* the SA word, in sa_data */
      unsigned off; /* its address's byte offset in sa_data */
   } *relocs;
   unsigned n_relocs, max_relocs;
};

static const uint32_t nop_shader[4] = {0x00000000, 0xfa440700, 0x00000000, 0xf8040140};
static const uint32_t ptoff_shader[2] = {0x00000000, 0xf8348000};
/* or o0, pa0, pa0 [skipinv end]: the iterated color (mov hangs on this core) */
static const uint32_t iter_shader[2] = {0xa0000000, 0x50841009};
/* sop2 o0, pa0, pa1 [skipinv end c1=s2 c2=zero a1=s2a a2=zero]: a texel times
 * a color, byte by byte (ISA.md "sop2") */
static const uint32_t mod_shader[2] = {0xa0000001, 0x80a40081};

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
   eot_program(eot, c->dev->core->ht_pbe_side);
   h->nop_use = sgxws_usse_upload(c, false, nop_shader, 2, NULL, 0);
   h->eot_use = sgxws_usse_upload(c, false, eot, 7, NULL, 0);
   h->ptoff_use = sgxws_usse_upload(c, false, ptoff_shader, 1, NULL, 0);
   h->iter_use = sgxws_usse_upload(c, false, iter_shader, 1, NULL, 0);
   h->mod_use = sgxws_usse_upload(c, false, mod_shader, 1, NULL, 0);
   if (!h->nop_use || !h->eot_use || !h->ptoff_use || !h->iter_use || !h->mod_use) {
      free(h);
      return -ENOMEM;
   }
   if (c->dev->native_ta) {
      const struct sgx_fixed_prog *pr[] = {&c->fixed.state_531, &c->fixed.close_531,
                                           &c->fixed.vertex_531};
      uint32_t *use[] = {&h->ta_state_use, &h->ta_close_use, &h->ta_vtx_use};

      sgx_fixed_progs_load(&c->fixed);
      for (unsigned i = 0; i < 3; i++) {
         *use[i] = sgxws_usse_upload(c, true, pr[i]->w, pr[i]->n, NULL, 0);
         if (!*use[i]) {
            free(h);
            return -ENOMEM;
         }
      }
   }
   c->ht = h;
   c->dev->ht_ctx = c;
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
   free(h->bins);
   free(h->set_data);
   free(h->sa_data);
   free(h->relocs);
   free(h);
   c->ht = NULL;
   c->dev->ht_ctx = NULL;
}

void
sgxws_ht_begin(struct sgxws_ctx *c)
{
   c->ht->clear = false;
   c->ht->clear_argb = 0;
   c->ht->clear_depth = 1.0f;
   c->ht->clear_z = false;
   c->ht->clear_stencil = -1;
   c->ht->n_tris = 0;
   c->ht->win_used = false;
   c->ht->n_texs = 0;
   c->ht->n_progs = 0;
   c->ht->n_set_data = 0;
   c->ht->n_sa_data = 0;
   c->ht->last_n_sa[0] = c->ht->last_n_sa[1] = 0;
   c->ht->mem = NULL;
   c->ht->n_relocs = 0;
   c->ht->isp[0] = c->ht->isp[1] = (struct sgxws_ht_isp){HT_ISPA_DEFAULT, HT_ISPB_DEFAULT};
}

void
sgxws_ht_const_mem(struct sgxws_ctx *c, const struct sgxws_const_mem *m, unsigned sa_base)
{
   struct sgxws_ht *h = c->ht;

   h->mem = m && m->dwords ? m : NULL;
   h->mem_at = -1;
   h->mem_sa_base = sa_base;
   /* (no block reused across it: a block's base words are patched) */
   h->last_n_sa[0] = h->last_n_sa[1] = 0;
}

void
sgxws_ht_state(struct sgxws_ctx *c, const struct sgxws_ht_isp face[2])
{
   c->ht->isp[0] = face[0];
   c->ht->isp[1] = face[1];
}

void
sgxws_ht_tile_window(struct sgxws_ctx *c, const unsigned win[4])
{
   c->ht->win_on = win != NULL;
   for (unsigned i = 0; win && i < 4; i++)
      c->ht->win[i] = MIN2(win[i], 0xffff);
}

void
sgxws_ht_clear(struct sgxws_ctx *c, uint32_t argb, float depth, bool color, bool write_depth,
               int stencil)
{
   /* (without a color clear the frame starts from the target's pixels,
    * sgxws_ht_build) */
   if (color) {
      c->ht->clear = true;
      c->ht->clear_argb = argb;
   }
   if (write_depth) {
      c->ht->clear_depth = depth;
      c->ht->clear_z = true;
   }
   if (stencil >= 0)
      c->ht->clear_stencil = stencil;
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

void
sgxws_ht_vert(struct sgxws_ht_vert *v, const float *xyzw, const float *attr, const float *rgba)
{
   v->xyzw = xyzw;
   v->attr = attr;
   v->xy = coord16(xyzw[0]) << 16 | coord16(xyzw[1]);
   v->argb = rgba ? unorm8(rgba[3]) << 24 | unorm8(rgba[0]) << 16 | unorm8(rgba[1]) << 8 |
                       unorm8(rgba[2])
                  : 0;
}

/* gl_FragCoord is a non-perspective set. Interpolate from the same
 * positions the ISP rasterizes: using the unrounded corners shifts the
 * pixel centers by a different amount on each triangle. */
void
sgxws_ht_program_vert(struct sgxws_ht_vert *v, const float *xyzw, float *attr, int fc_set)
{
   sgxws_ht_vert(v, xyzw, attr, NULL);
   if (fc_set >= 0) {
      float *fc = attr + 4 * fc_set;

      fc[0] = ((int)(v->xy >> 16) - 0x4000) / 16.0f;
      fc[1] = ((int)(v->xy & 0xffff) - 0x4000) / 16.0f;
      fc[2] = xyzw[2];
      fc[3] = xyzw[3];
   }
}

/* A clear after draws: two triangles over the target, in the streams' order.
 * wmask: all of the color or none */
int
sgxws_ht_clear_tris(struct sgxws_ctx *c, uint32_t argb, float depth, bool color,
                    bool write_depth, int stencil)
{
   struct sgxws_ht *h = c->ht;
   const float w = c->rt->w, ht = c->rt->h, z = depth;
   const float xyz[2][3][4] = {{{0, 0, z, 1}, {w, 0, z, 1}, {0, ht, z, 1}},
                               {{w, 0, z, 1}, {w, ht, z, 1}, {0, ht, z, 1}}};
   const struct sgxws_ht_isp saved[2] = {h->isp[0], h->isp[1]};
   struct sgxws_ht_isp isp = {HT_ISPA_CLEAR | (write_depth ? 0 : 1u << 20) |
                                 (color ? 0 : 1u << 21),
                              color ? HT_ISPB_DEFAULT : 0};
   float rgba[3][4];
   int e = 0;

   for (int i = 0; i < 3; i++) {
      rgba[i][0] = ((argb >> 16) & 0xff) / 255.0f;
      rgba[i][1] = ((argb >> 8) & 0xff) / 255.0f;
      rgba[i][2] = (argb & 0xff) / 255.0f;
      rgba[i][3] = (argb >> 24) / 255.0f;
   }
   if (stencil >= 0) {
      isp.a |= HT_ISPA_ISPC | (stencil & 0xff);
      isp.c = HT_ISPC_CLEAR;
   }
   h->isp[0] = h->isp[1] = isp;
   for (int t = 0; t < 2 && !e; t++)
      e = sgxws_ht_tri(c, xyz[t], rgba);
   h->isp[0] = saved[0];
   h->isp[1] = saved[1];
   return e;
}

/* ISP word A of the visible-bit objects (STATE.md, "Scissor and partial
 * viewports"): pass type 3, depth always, no color or depth write, ISPB
 * and ISPC follow.  ISPC b25-27: 1 sets each covered pixel's bit, 0 resets
 * it; a later object draws only where it is set */
#define HT_ISPA_VISIBLE 0x07f00300u
#define HT_ISPC_VISIBLE_SET (1u << 25)

int
sgxws_ht_visible(struct sgxws_ctx *c, const unsigned r[4], bool set)
{
   struct sgxws_ht *h = c->ht;
   const float x0 = r[0], y0 = r[1], x1 = r[2], y1 = r[3];
   const float xyz[2][3][4] = {{{x0, y0, 0, 1}, {x1, y0, 0, 1}, {x0, y1, 0, 1}},
                               {{x1, y0, 0, 1}, {x1, y1, 0, 1}, {x0, y1, 0, 1}}};
   static const float rgba[3][4];
   const struct sgxws_ht_isp saved[2] = {h->isp[0], h->isp[1]};
   const struct sgxws_ht_isp isp = {HT_ISPA_VISIBLE, 0, set ? HT_ISPC_VISIBLE_SET : 0};
   int e = 0;

   h->isp[0] = h->isp[1] = isp;
   for (int t = 0; t < 2 && !e; t++)
      e = sgxws_ht_tri(c, xyz[t], rgba);
   h->isp[0] = saved[0];
   h->isp[1] = saved[1];
   return e;
}

/* a triangle's place in the frame, its vertices and tiles set; NULL with
 * *e = 0 when it can't cover a pixel */
static struct ht_tri *
add_tri(struct sgxws_ctx *c, const struct sgxws_ht_vert *const v[3], int *e)
{
   struct sgxws_ht *h = c->ht;
   const struct sgxws_rt *s = c->rt;
   float x0 = INFINITY, y0 = INFINITY, x1 = -INFINITY, y1 = -INFINITY;
   struct ht_tri *t;

   *e = 0;
   if (!h || !s) {
      *e = -ENOTSUP;
      return NULL;
   }
   for (int i = 0; i < 3; i++) {
      x0 = MIN2(x0, v[i]->xyzw[0]), x1 = MAX2(x1, v[i]->xyzw[0]);
      y0 = MIN2(y0, v[i]->xyzw[1]), y1 = MAX2(y1, v[i]->xyzw[1]);
   }
   /* off the target, or no pixel center can be inside */
   if (!(x1 > 0 && y1 > 0 && x0 < s->w && y0 < s->h) || x0 == x1 || y0 == y1)
      return NULL;
   unsigned tx0 = (unsigned)(MAX2(x0, 0.0f) / HT_TILE_W);
   unsigned ty0 = (unsigned)(MAX2(y0, 0.0f) / HT_TILE_H);
   unsigned tx1 = (unsigned)((MIN2(x1, (float)s->w) - 1e-3f) / HT_TILE_W);
   unsigned ty1 = (unsigned)((MIN2(y1, (float)s->h) - 1e-3f) / HT_TILE_H);

   if (h->win_on) {
      h->win_used = true;
      tx0 = MAX2(tx0, h->win[0]), ty0 = MAX2(ty0, h->win[1]);
      tx1 = MIN2(tx1, h->win[2]), ty1 = MIN2(ty1, h->win[3]);
      if (tx0 > tx1 || ty0 > ty1)
         return NULL;
   }
   if (h->n_tris == h->max_tris) {
      unsigned n = MAX2(64, 2 * h->max_tris);
      void *p = realloc(h->tris, n * sizeof(*h->tris));

      if (!p) {
         *e = -ENOMEM;
         return NULL;
      }
      h->tris = p;
      h->max_tris = n;
   }
   t = &h->tris[h->n_tris++];
   memset(t, 0, sizeof(*t));
   t->tex = -1;
   t->prog = -1;
   /* its face's ISP words: [0] for a positive area here (y down), which is
    * counterclockwise with row 0 at the bottom */
   const float *a = v[0]->xyzw, *b = v[1]->xyzw, *d = v[2]->xyzw;
   float area = (b[0] - a[0]) * (d[1] - a[1]) - (d[0] - a[0]) * (b[1] - a[1]);
   t->isp = h->isp[area <= 0.0f];
   for (int i = 0; i < 3; i++) {
      t->v[i] = v[i]->xy;
      t->z[i] = CLAMP(v[i]->xyzw[2], 0.0f, 1.0f);
      t->rhw[i] = v[i]->xyzw[3];
   }
   t->tx0 = tx0, t->ty0 = ty0, t->tx1 = tx1, t->ty1 = ty1;
   c->draws++;
   return t;
}

int
sgxws_ht_tri_v(struct sgxws_ctx *c, const struct sgxws_ht_vert *const v[3])
{
   int e;
   struct ht_tri *t = add_tri(c, v, &e);

   if (!t)
      return e;
   for (int i = 0; i < 3; i++)
      t->argb[i] = v[i]->argb;
   return 0;
}

int
sgxws_ht_tri(struct sgxws_ctx *c, const float xyzw[3][4], const float rgba[3][4])
{
   struct sgxws_ht_vert hv[3];
   const struct sgxws_ht_vert *v[3] = {&hv[0], &hv[1], &hv[2]};

   for (int i = 0; i < 3; i++)
      sgxws_ht_vert(&hv[i], xyzw[i], NULL, rgba[i]);
   return sgxws_ht_tri_v(c, v);
}

static bool
tex_eq(const struct sgxws_ht_tex *a, const struct sgxws_ht_tex *b)
{
   return a->va == b->va && a->w == b->w && a->h == b->h &&
          a->t1_format == b->t1_format && a->twiddled == b->twiddled &&
          a->linear == b->linear && a->min_linear == b->min_linear &&
          a->wrap_s == b->wrap_s && a->wrap_t == b->wrap_t && a->cube == b->cube &&
          a->mips == b->mips && a->mip_linear == b->mip_linear;
}

int
sgxws_ht_tri_tex(struct sgxws_ctx *c, const struct sgxws_ht_vert *const v[3],
                 const struct sgxws_ht_tex *tex, bool modulate)
{
   struct sgxws_ht *h = c->ht;
   unsigned k = 0;
   int e;

   if (!h)
      return -ENOTSUP;
   if (h->last_tex < h->n_texs && tex_eq(&h->texs[h->last_tex], tex))
      k = h->last_tex;
   while (k < h->n_texs && !tex_eq(&h->texs[k], tex))
      k++;
   if (k == HT_MAX_TEXS) {
      mesa_logw("sgx: over %u textures in a frame: not rendered on this core yet",
                HT_MAX_TEXS);
      return -ENOTSUP;
   }

   struct ht_tri *t = add_tri(c, v, &e);

   if (!t)
      return e;
   if (k == h->n_texs)
      h->texs[h->n_texs++] = *tex;
   h->last_tex = k;
   t->tex = k;
   for (int i = 0; i < 3; i++)
      memcpy(t->uv[i], v[i]->attr, sizeof(t->uv[i]));
   if (modulate) {
      t->modulate = true;
      for (int i = 0; i < 3; i++)
         t->argb[i] = v[i]->argb;
   }
   return 0;
}

uint32_t
sgxws_ht_upload_fs(struct sgxws_ctx *c, const uint64_t *code, unsigned n, unsigned color_pa,
                   const struct sgxws_blend *blend, int plane_pa, uint32_t *doutu1)
{
   uint32_t *w = malloc((n + SGXWS_EPILOGUE_MAX + 4) * 8), va;
   unsigned k = 0, phase1 = 0;

   if (!w)
      return 0;
   if (plane_pa >= 0) {
      /* a discard (STATE.md "SGX530 discard"): no phas, the phases are
       * the PDS's.  Phase 0 = nop, pcoeff (the depth plane the PDS
       * iterated into pa<plane>..), the code with the keep predicate in p1,
       * and atst8 [end] in place of its feedback nop; phase 1, on 16 bytes,
       * = the color out, from DOUTU word 1 */
      w[2 * k] = 0, w[2 * k + 1] = 0xf8000140u, k++; /* nop */
      w[2 * k] = 0xb0000004u | (uint32_t)plane_pa << 14 | (uint32_t)(plane_pa + 1) << 7;
      w[2 * k + 1] = 0xf8300004u, k++; /* pcoeff pa<n>, pa<n+1>, sa4 */
      for (unsigned i = 0; i + 1 < n; i++, k++)
         w[2 * k] = (uint32_t)code[i], w[2 * k + 1] = (uint32_t)(code[i] >> 32);
      w[2 * k] = 0xf0000184u | color_pa << 21 | color_pa << 14;
      w[2 * k + 1] = 0xf9340406u, k++; /* atst8 pa<c>, p0.nw, pa<c>, sa3, sa4 [end] */
      if (k & 1)
         w[2 * k] = 0, w[2 * k + 1] = 0xf8000140u, k++;
      phase1 = k;
   } else {
      for (unsigned i = 0; i < n; i++, k++)
         w[2 * k] = (uint32_t)code[i], w[2 * k + 1] = (uint32_t)(code[i] >> 32);
   }
   /* the color out (no phas: a pixel task on this core runs without one) */
   k += sgxws_fs_epilogue(w + 2 * k, blend, color_pa, true);
   va = sgxws_usse_upload(c, false, w, k, NULL, 0);
   free(w);
   if (va && plane_pa >= 0) {
      /* DOUTU word 1: b24 punch-through phase one, b1-11 phase 1's entry
       * as word 0's b8-18 (16 bytes a step, in word 0's code bank), b0 it
       * is valid */
      uint32_t w0 = doutu(c, va, 0), w1 = doutu(c, va + 8 * phase1, 0);

      if ((w0 & 0x7f) != (w1 & 0x7f) || (w1 & 0x80)) {
         sgxws_code_free(c, va);
         return 0;
      }
      *doutu1 = 1u << 24 | ((w1 >> 8) & 0x7ffu) << 1 | 1;
   }
   return va;
}

/* size more words of sa_data, zeroed, copied from w (n of them, or none);
 * their offset in it */
static int
sa_append(struct sgxws_ht *h, const uint32_t *w, unsigned n, unsigned size, unsigned *at)
{
   if (h->n_sa_data + size > h->max_sa_data) {
      unsigned m = MAX2(1024, 2 * (h->n_sa_data + size));
      uint32_t *d = realloc(h->sa_data, m * sizeof(*d));

      if (!d)
         return -ENOMEM;
      h->sa_data = d;
      h->max_sa_data = m;
   }
   memset(h->sa_data + h->n_sa_data, 0, size * 4);
   if (n)
      memcpy(h->sa_data + h->n_sa_data, w, n * 4);
   *at = h->n_sa_data;
   h->n_sa_data += size;
   return 0;
}

/* a triangle's secondary attributes: the previous triangle's block when the
 * words are the same (a draw's), else a new one; its offset in sa_data.
 * With the draw's constants in memory, the block's base words are its
 * address (relocs, sgxws_ht_build), 512 bytes a base (128 words a window) */
static int
add_sa(struct sgxws_ht *h, const uint32_t *sa, unsigned n, unsigned *at)
{
   const struct sgxws_const_mem *m = h->mem;
   unsigned mat;
   int e;

   for (unsigned i = 0; i < 2; i++) {
      if (h->last_n_sa[i] == n && !memcmp(h->sa_data + h->last_sa[i], sa, n * 4)) {
         *at = h->last_sa[i];
         return 0;
      }
   }
   if (m && h->mem_at < 0) {
      if ((e = sa_append(h, m->words, m->dwords, ALIGN_POT(m->dwords, 4), &mat)))
         return e;
      h->mem_at = mat;
   }
   if ((e = sa_append(h, sa, n, ALIGN_POT(n, 4), at)))
      return e;
   for (unsigned j = 0; m && j < m->n_bases; j++) {
      if (m->base[j] < h->mem_sa_base || m->base[j] >= h->mem_sa_base + n)
         continue;
      if (h->n_relocs == h->max_relocs) {
         unsigned k = MAX2(16, 2 * h->max_relocs);
         struct ht_reloc *r = realloc(h->relocs, k * sizeof(*r));

         if (!r)
            return -ENOMEM;
         h->relocs = r;
         h->max_relocs = k;
      }
      h->relocs[h->n_relocs++] =
         (struct ht_reloc){*at + m->base[j] - h->mem_sa_base, h->mem_at * 4 + 512 * j};
   }
   h->last_sa[1] = h->last_sa[0];
   h->last_n_sa[1] = h->last_n_sa[0];
   h->last_sa[0] = *at;
   h->last_n_sa[0] = n;
   return 0;
}

bool
sgxws_ht_fits(const struct sgxws_ctx *c, const struct sgxws_ht_prog *p,
              const struct sgxws_ht_tex *tex)
{
   const struct sgxws_ht *h = c->ht;
   unsigned k = 0;

   if (!h)
      return true;
   if (p) {
      while (k < h->n_progs && memcmp(&h->progs[k], p, sizeof(*p)))
         k++;
      if (k == HT_MAX_PROGS)
         return false;
   }
   for (k = 0; tex && k < h->n_texs && !tex_eq(&h->texs[k], tex); k++)
      ;
   return !tex || k < HT_MAX_TEXS;
}

int
sgxws_ht_tri_prog(struct sgxws_ctx *c, const struct sgxws_ht_vert *const v[3],
                  const struct sgxws_ht_prog *p, const uint32_t *sa, unsigned n_sa)
{
   struct sgxws_ht *h = c->ht;
   unsigned k = 0, n = 2 * p->n_sets;
   int e;

   if (!h)
      return -ENOTSUP;
   if (h->last_prog < h->n_progs && !memcmp(&h->progs[h->last_prog], p, sizeof(*p)))
      k = h->last_prog;
   while (k < h->n_progs && memcmp(&h->progs[k], p, sizeof(*p)))
      k++;
   if (k == HT_MAX_PROGS) {
      mesa_logw("sgx: over %u programs in a frame: not rendered on this core yet",
                HT_MAX_PROGS);
      return -ENOTSUP;
   }
   if (h->n_set_data + 3 * n > h->max_set_data) {
      unsigned m = MAX2(1024, 2 * (h->n_set_data + 3 * n));
      float *d = realloc(h->set_data, m * sizeof(*d));

      if (!d)
         return -ENOMEM;
      h->set_data = d;
      h->max_set_data = m;
   }

   unsigned sa_at = 0;

   if (n_sa && (e = add_sa(h, sa, n_sa, &sa_at)))
      return e;

   struct ht_tri *t = add_tri(c, v, &e);

   if (!t)
      return e;
   if (k == h->n_progs)
      h->progs[h->n_progs++] = *p;
   h->last_prog = k;
   t->sa = sa_at;
   t->n_sa = n_sa;
   t->prog = k;
   t->sets = h->n_set_data;
   for (int i = 0; i < 3; i++)
      memcpy(h->set_data + h->n_set_data + i * n, v[i]->attr, n * sizeof(float));
   h->n_set_data += 3 * n;
   return 0;
}

/* the transfer's pixel event program (sgxtex's, for the SGX530 with the
 * end-of-tile's words by DMA): in1 & 8 -> the ptoff task; in1 & 2 -> DMA the
 * PBE words into pa0-pa4, then the end-of-tile task with the SGX535's tile
 * word (b28, the tile from in0 << 11, in1 b2 at b27 ending the render; a
 * one-tile frame on a core whose only tile has no in1 b2 sets b27 always) */
static uint32_t
pixel_event(struct sgxws_ctx *c, uint32_t pbe_va, bool one_tile, uint32_t *rows)
{
   const struct sgx_core *core = c->dev->core;
   const uint32_t eot = doutu(c, c->ht->eot_use, 0);
   const uint32_t emit = doutu(c, c->ht->ptoff_use, 0);
   const uint32_t tile_base =
      one_tile && core->ht_one_tile_ends ? 0x18000000 : 0x10000000;
   uint32_t p[16 + 28] = {
      /* rows of DS0 DS0 DS1 DS1 */
      emit, 0x00800000, eot, 0,
      emit, 0x00c00000, 8, 2,
      core->ht_tile_mask, 0x08000000, 0, 0,
      pbe_va, 0x80000004, tile_base, 0,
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

/* A parameter buffer belongs to its slot up to the kick's completion.
 * Dense renders can leave most of the general heap in these idle buffers,
 * even after the rendering context has moved to small draws. The current
 * slot has no published addresses while its parameter buffer is growing. */
bool
sgxws_ht_trim(struct sgxws_ctx *c)
{
   if (sgxws_wait_idle(c, 2000))
      return false;

   bool freed = false;
   for (unsigned i = 0; i < SGXWS_MAX_SLOTS; i++) {
      if (c->ht->pb_size[i]) {
         sgxws_bo_free(c->dev, &c->ht->pb[i]);
         c->ht->pb_size[i] = 0;
         freed = true;
      }
   }
   return freed;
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
   e = sgxws_bo_alloc_heap(c->dev, &h->pb[s], SGX_HEAP_GENERAL, 0x1 | SGXWS_ALLOC_HIGH, size,
                           HT_PB_ALIGN);
   if (e)
      return e;
   h->pb_size[s] = size;
   return 0;
}

/* the ISP words A, B and C (with A's b8, the stencil), 0x46124612, the
 * vertex format and its sets' word, then the vertices (x << 16 | y in 16ths
 * of a pixel from 0x4000) and their depths.  Format b6: the TSP's first word
 * is 1/w, which the TSP divides the attributes by; without it, the vertices'
 * z.  The low bits count it and the attributes' floats, a packed color one.
 * The sets' word: b30 a packed color after 1/w (2026-12-08) */
#define HT_VFMT_RHW 0x40
#define HT_VSETS_COLOR 0x40000000u
static void
put_isp(uint32_t *o, const struct sgxws_ht_isp *isp, uint32_t format, uint32_t sets,
        const uint32_t vtx[3], const float z[3])
{
   *o++ = isp->a;
   *o++ = isp->b;
   if (isp->a & HT_ISPA_ISPC)
      *o++ = isp->c;
   *o++ = 0x46124612;
   *o++ = format;
   *o++ = sets;
   for (int v = 0; v < 3; v++)
      *o++ = vtx[v], *o++ = fui(z[v]);
}

/* an object block (the stock layout): the PDS words, (1/w, color) per
 * vertex, then put_isp's */
static void
object(uint32_t *o, const uint32_t pds[3], const uint32_t color[3], const struct sgxws_ht_isp *isp,
       const uint32_t vtx[3], const float z[3], const float rhw[3])
{
   memcpy(o, pds, 3 * 4);
   for (int v = 0; v < 3; v++)
      o[3 + 2 * v] = fui(rhw[v]), o[4 + 2 * v] = color[v];
   put_isp(o + HT_ISP, isp, HT_VFMT_RHW | 2, HT_VSETS_COLOR, vtx, z);
}

/* a textured object: (1/w, u, v) per vertex, or (1/w, color, u, v); its
 * ISP words follow the vertices' TSP words (tex_isp) */
static unsigned
tex_isp(bool color)
{
   return 3 + 3 * (color ? 4 : 3);
}

static void
object_tex(uint32_t *o, const uint32_t pds[3], const float uv[3][2], const uint32_t *argb,
           const struct sgxws_ht_isp *isp, const uint32_t vtx[3], const float z[3],
           const float rhw[3])
{
   const unsigned n = argb ? 4 : 3;
   uint32_t *t = o + 3;

   memcpy(o, pds, 3 * 4);
   for (int v = 0; v < 3; v++) {
      *t++ = fui(rhw[v]);
      if (argb)
         *t++ = argb[v];
      *t++ = fui(uv[v][0]), *t++ = fui(uv[v][1]);
   }
   put_isp(o + tex_isp(argb), isp, HT_VFMT_RHW | n, argb ? HT_VSETS_COLOR : 0, vtx, z);
}

/* a secondary task loading n words from va into sa<base> on, 16 a DOUTD
 * (2026-12-07: a longer one loads nothing), then running the nop task */
static uint32_t
sa_secondary(struct sgxws_ctx *c, uint32_t va, unsigned n, unsigned base)
{
   unsigned dmas = DIV_ROUND_UP(n, 16), rows = 1 + dmas, k = 0;
   uint32_t p[4 * 9 + 10], at;

   memset(p, 0, sizeof(p));
   p[0] = doutu(c, c->ht->nop_use, 0);
   p[1] = 0x00000004;
   for (unsigned d = 0; d < dmas; d++) {
      p[4 * (d + 1)] = va + 64 * d;
      p[4 * (d + 1) + 1] = ((MIN2(n - 16 * d, 16) - 1) | (base + 16 * d) << 8) |
                           ht_hook(HT_HOOK_DOUTD_OR);
   }
   for (unsigned d = 0; d < dmas; d++)
      p[4 * rows + k++] = MOVS(d + 1, 0, 0, 1, DOUTD);
   p[4 * rows + k++] = DOUTU_DS0;
   p[4 * rows + k++] = HALT;
   at = pds_put(c, p, rows, k, &rows);
   return pds_state(c, at, rows);
}

/* a compiled program's object: (1/w, the n words of its coordinate sets)
 * per vertex.  The TSP reads the words after the first in pairs, set 0
 * first, a DOUTI's issue k iterating set k (2026-12-07); the sets' word
 * is 0, every set 2D */
static void
object_sets(uint32_t *o, const uint32_t pds[3], unsigned n, const float *sets,
            const struct sgxws_ht_isp *isp, const uint32_t vtx[3], const float z[3],
            const float rhw[3])
{
   uint32_t *t = o + 3;

   memcpy(o, pds, 3 * 4);
   for (int v = 0; v < 3; v++) {
      *t++ = fui(rhw[v]);
      for (unsigned k = 0; k < n; k++)
         *t++ = fui(sets[v * n + k]);
   }
   put_isp(t, isp, HT_VFMT_RHW | (1 + n), 0, vtx, z);
}

/* A texture's DOUTT words, the SGX535 form (no T3):
 * - T0 (tex.xml WORD0): mipmaps or not, the wrap of S and T, the filters;
 *   b21-26 the LOD bias in eighths of a level, 32 for none (the SGX545's
 *   0x3f; 0 read level 0 to LOD 4 and mixed up the min and mag filters,
 *   2026-12-07), plus lod_bias;
 * - T1: twiddled, the log2 sizes, type 2 for a cube map (its faces one
 *   after the other from T2); or linear (type 3), the size less 1 at 12
 *   bits a field, rows of the width rounded up to the core's step
 *   (sgx_tex_row_align: 8, the SGX535's 32);
 * - T2: the address. */
void
sgxws_ht_tex_words(const struct sgxws_ht_tex *x, uint32_t t[3])
{
   t[0] = (uint32_t)(32 + x->lod_bias) << 21 | 0x001a0000 | (x->mips ? 0 : 0x40000) |
          (uint32_t)x->wrap_s << 6 | (uint32_t)x->wrap_t << 3 | (x->mip_linear ? 0x200 : 0) |
          (x->min_linear ? 0x400 : 0) | (x->linear ? 0x1000 : 0);
   t[1] = x->twiddled ? (x->cube ? 2u << 29 : 0) | (uint32_t)(x->t1_format & 0x1f) << 24 |
                           util_logbase2(x->w) << 16 | util_logbase2(x->h)
                      : 3u << 29 | (uint32_t)(x->t1_format & 0x1f) << 24 | (x->w - 1) << 12 |
                           (x->h - 1);
   t[2] = x->va;
}

/* a triangle's ISP words' dword offset in its object block (eleven words
 * from there: ISP A, B, the format words, the vertices) */
static unsigned
tri_isp(const struct sgxws_ht *h, const struct ht_tri *t)
{
   if (t->prog >= 0)
      return 3 + 3 * (1 + 2 * h->progs[t->prog].n_sets);
   return t->tex >= 0 ? tex_isp(t->modulate) : HT_ISP;
}

/* The tiles a triangle goes in: its bounding box's, but for one over more
 * than two tiles each way, those its edges leave out.  Edge functions on
 * its vertex words (1/16 pixel, what the ISP rasterizes), each tile grown
 * by a pixel; a tile is out when its corner farthest inside an edge is
 * still outside it */
static int
tri_bins(struct sgxws_ht *h, struct ht_tri *t, unsigned nx, unsigned *n_bins)
{
   const unsigned w = t->tx1 - t->tx0 + 1, n = w * (t->ty1 - t->ty0 + 1);
   int64_t a[3] = {0}, b[3] = {0}, c[3] = {0};
   bool edges = w > 2 && t->ty1 - t->ty0 > 1;

   if (*n_bins + n > h->max_bins) {
      unsigned m = MAX2(4096, 2 * (*n_bins + n));
      uint32_t *p = realloc(h->bins, m * sizeof(*p));

      if (!p)
         return -ENOMEM;
      h->bins = p;
      h->max_bins = m;
   }
   if (edges) {
      int32_t x[3], y[3];

      for (int i = 0; i < 3; i++)
         x[i] = (int32_t)(t->v[i] >> 16) - 0x4000, y[i] = (int32_t)(t->v[i] & 0xffff) - 0x4000;

      const int64_t area =
         (int64_t)(x[1] - x[0]) * (y[2] - y[0]) - (int64_t)(x[2] - x[0]) * (y[1] - y[0]);

      edges = area != 0;
      for (int i = 0; edges && i < 3; i++) {
         const int k = (i + 1) % 3;

         /* E = a x + b y + c, >= 0 inside */
         a[i] = y[i] - y[k], b[i] = x[k] - x[i];
         c[i] = -(a[i] * x[i] + b[i] * y[i]);
         if (area < 0)
            a[i] = -a[i], b[i] = -b[i], c[i] = -c[i];
      }
   }
   t->n_bins = 0;
   for (unsigned ty = t->ty0; ty <= t->ty1; ty++) {
      for (unsigned tx = t->tx0; tx <= t->tx1; tx++) {
         bool out = false;

         for (int i = 0; edges && i < 3 && !out; i++) {
            const int64_t px = (int64_t)tx * 256 + (a[i] > 0 ? 256 + 16 : -16);
            const int64_t py = (int64_t)ty * 256 + (b[i] > 0 ? 256 + 16 : -16);

            out = a[i] * px + b[i] * py + c[i] < 0;
         }
         if (!out)
            h->bins[(*n_bins)++] = ty * nx + tx, t->n_bins++;
      }
   }
   return 0;
}

/* ------------------------------------------------------------ the TA route
 *
 * With sgxws_dev.native_ta, a frame's triangles go through the TA on the
 * SGX531 stream, the frame tool's native frame (sgx535.md, "The hardware
 * TA"). Each run of triangles with the same ISP and PDS words gets a 12-word
 * TA state block. Their window positions, depths and colors go through
 * ta_vtx_use. Two closing updates end the stream. The TA bins them into the
 * render's parameter buffer. The objects' pixel programs are the host
 * path's. A frame this route doesn't take yet is host-tiled. */

#define TA_VTX_DWORDS 5 /* x, y, z, w, the packed color */
#define TA_DRAW_TRIS  64

/* DOUTU word 0 of a vertex program */
static uint32_t
doutu_vtx(struct sgxws_ctx *c, uint32_t use_va)
{
   uint32_t off = use_va - c->dev->heap_base[SGX_HEAP_VTXSHADER];
   unsigned win = c->dev->usse_window_log2;
   uint32_t in = off & ((1u << win) - 1);

   return ((off >> win) + c->dev->usse_base_index[1]) |
          (c->dev->doutu_offset_bytes ? (in & ~7u) << 4 : (in >> 3) << 4);
}

static uint32_t
ta_movs(unsigned r1, unsigned r2, const uint8_t sel[4], bool x2, uint8_t cc,
        enum sgx_pds_dout dest)
{
   return sgx_pds_encode(&(struct sgx_pds_instr){
      .opc = SGX_PDS_OPC_MOVS,
      .cc = cc,
      .x2 = x2,
      .s27 = x2,
      .dest = dest,
      .r1 = r1,
      .r2 = r2,
      .sel = {sel[0], sel[1], sel[2], sel[3]},
   });
}

/* a VDM-launched program (rows of DS0 DS0 DS1 DS1, then its code) into the
 * frame's PDS vertex ring, 8-word data blocks; 0 when the ring is full */
static uint32_t
pds_put_vtx(struct sgxws_ctx *c, const uint32_t *src, unsigned rows, unsigned code_words,
            uint32_t *rows_out)
{
   unsigned out = pds_rows(c->dev->core, rows);
   uint32_t *p, va = sgxws_frame_alloc(c, SGXWS_FRAME_PDS_VTX, (out * 4 + code_words) * 4,
                                       16, &p);

   if (!va)
      return 0;
   memset(p, 0, out * 16);
   for (unsigned i = 0; i < rows * 4; i++)
      p[ds_word(c->dev->core, (i >> 2) * 2 + (i & 1) + (i & 2 ? 0x40 : 0))] = src[i];
   memcpy(p + out * 4, src + rows * 4, code_words * 4);
   *rows_out = out;
   return va;
}

/* a VDM word's PDS program address */
static uint32_t
ta_pds(const struct sgxws_ctx *c, uint32_t va)
{
   if (!c->dev->core->ta_vdm_pds_abs)
      va -= c->dev->heap_base[SGX_HEAP_PDSPIXEL];
   return va >> 4;
}

struct ta_stream {
   struct sgxws_ctx *c;
   uint32_t *vdm;
   unsigned n, max;
   bool full;
   bool multi; /* triangles share a draw entry (SGX_TA_DRAW_TRIS > 1) */
};

static void
ta_word(struct ta_stream *t, uint32_t w)
{
   if (t->n == t->max) {
      t->full = true;
      return;
   }
   t->vdm[t->n++] = w;
}

/* a TA state block: the ISP words, the PDS words, the region clip (16-pixel
 * tiles), one color set after 1/w, the MTE's */
static void
ta_state(struct ta_stream *t, const struct sgxws_ht_isp *isp, const uint32_t pds[3])
{
   struct sgxws_ctx *c = t->c;
   const struct sgxws_rt *s = c->rt;
   uint32_t *b, blk_va = sgxws_frame_alloc(c, SGXWS_FRAME_GEN, 12 * 4, 16, &b);
   uint32_t prog[4 * 2 + 3], rows, va;
   static const uint8_t lohi[4] = {0, 1, 0, 0}, lohi_s2[4] = {0, 1, 2, 0};

   if (!blk_va) {
      t->full = true;
      return;
   }
   b[0] = 0xd4c3;
   b[1] = isp->a;
   b[2] = isp->b;
   b[3] = pds[0];
   b[4] = pds[1];
   b[5] = pds[2];
   b[6] = 0x80000000 | (s->w - 1) >> 4;
   b[7] = (s->h - 1) >> 4;
   b[8] = 0x08001800;
   b[9] = 0x00010000;
   b[10] = b[11] = 0;
   memset(prog, 0, sizeof(prog));
   prog[0] = blk_va;
   prog[1] = 11 << 21 | 11; /* 12 dwords to pa0 */
   prog[4] = doutu_vtx(c, c->ht->ta_state_use) | 0x200000;
   prog[8] = ta_movs(0, 0, lohi, false, SGX_PDS_CC_ALWAYS, SGX_PDS_DOUTD);
   prog[9] = ta_movs(1, 0, lohi_s2, false, SGX_PDS_CC_ALWAYS, SGX_PDS_DOUTU);
   prog[10] = HALT;
   va = pds_put_vtx(c, prog, 2, 3, &rows);
   if (!va) {
      t->full = true;
      return;
   }
   ta_word(t, 0x40000000 | ta_pds(c, va));
   ta_word(t, rows << 26 | 0x02022203);
}

/* n triangles' vertices, in order, a vertex a task: a draw entry for each
 * triangle, all on one vertex buffer and fetch program (an entry with more
 * than one triangle times the TA out on the SGX530, 2027-01-02), or one
 * entry for all with t->multi */
static void
ta_draw(struct ta_stream *t, const struct ht_tri *const *tris, unsigned n)
{
   struct sgxws_ctx *c = t->c;
   const unsigned nv = 3 * n;
   uint32_t *vb, vb_va = sgxws_frame_alloc(c, SGXWS_FRAME_GEN, nv * TA_VTX_DWORDS * 4, 16, &vb);
   uint32_t *ix, ix_va = sgxws_frame_alloc(c, SGXWS_FRAME_GEN, n * 8, 16, &ix);
   uint32_t prog[4 * 2 + 4], rows, va;
   static const uint8_t dma[4] = {0, 1, 2, 2}, task[4] = {0, 1, 3, 0};
   const bool ta_w_rhw = getenv("SGX_TA_W_RHW") != NULL;

   if (!vb_va || !ix_va) {
      t->full = true;
      return;
   }
   for (unsigned i = 0; i < n; i++)
      for (unsigned k = 0; k < 3; k++) {
         uint32_t *o = vb + (3 * i + k) * TA_VTX_DWORDS;
         uint32_t xy = tris[i]->v[k];

         o[0] = fui(((float)(xy >> 16) - 0x4000) / 16.0f);
         o[1] = fui(((float)(xy & 0xffff) - 0x4000) / 16.0f);
         o[2] = fui(tris[i]->z[k]);
         /* w, whose reciprocal the TSP interpolates with (1 for the clear) */
         /* SGX_TA_W_RHW (bring-up): 1/w itself */
         o[3] = fui(ta_w_rhw ? (tris[i]->rhw[k] != 0.0f ? tris[i]->rhw[k] : 1.0f)
                             : tris[i]->rhw[k] != 0.0f ? 1.0f / tris[i]->rhw[k] : 1.0f);
         o[4] = tris[i]->argb[k];
      }
   if (t->multi) {
      for (unsigned i = 0; i < nv; i += 2)
         ix[i / 2] = (i + 1) << 16 | i;
   } else {
      /* 4 indices a triangle, the last unused: each entry's list 8-byte aligned */
      for (unsigned i = 0; i < n; i++) {
         ix[2 * i] = (3 * i + 1) << 16 | 3 * i;
         ix[2 * i + 1] = 3 * i + 2;
      }
   }
   memset(prog, 0, sizeof(prog));
   prog[0] = vb_va;
   prog[1] = TA_VTX_DWORDS - 1; /* DOUTD: dwords - 1, to pa0 */
   prog[2] = TA_VTX_DWORDS * 4; /* ds1[0]: the stride */
   prog[4] = doutu_vtx(c, c->ht->ta_vtx_use);
   /* the vertex's address: in0 times the stride, into ds1[0x30] */
   prog[8] = sgx_pds_encode(&(struct sgx_pds_instr){.opc = SGX_PDS_OPC_MUL16,
                                                    .cc = SGX_PDS_CC_ALWAYS,
                                                    .src1 = SGX_PDS_IN(0),
                                                    .src2 = SGX_PDS_DS1(0),
                                                    .dst = SGX_PDS_DS1(0x30)});
   prog[9] = ta_movs(0, 0x18, dma, true, SGX_PDS_CC_ALWAYS, SGX_PDS_DOUTD);
   prog[10] = ta_movs(1, 0, task, false, SGX_PDS_CC_3, SGX_PDS_DOUTU);
   prog[11] = HALT;
   va = pds_put_vtx(c, prog, 2, 4, &rows);
   if (!va) {
      t->full = true;
      return;
   }
   for (unsigned i = 0; i < (t->multi ? 1 : n); i++) {
      ta_word(t, 0x81c00000 | (t->multi ? nv : 3)); /* triangles */
      ta_word(t, ix_va + 8 * i);
      ta_word(t, 7u << 28);
      ta_word(t, 0x003fffff);
      ta_word(t, ta_pds(c, va));
      ta_word(t, 2u << 25 | 3 << 23 | 2 << 7 | rows); /* 8 output dwords */
   }
}

/* the stream's end: a closing update, then the terminate's */
static void
ta_close(struct ta_stream *t, bool terminate)
{
   struct sgxws_ctx *c = t->c;
   const struct sgxws_rt *s = c->rt;
   uint32_t prog[4 * 3 + 4], rows, va;
   static const uint8_t lohi[4] = {0, 1, 0, 0}, task[4] = {0, 1, 2, 0};

   memset(prog, 0, sizeof(prog));
   prog[0] = doutu_vtx(c, c->ht->ta_close_use);
   prog[4] = terminate ? 0x2000 : 0x800;
   prog[5] = 0;
   prog[8] = terminate ? ((s->w - 1) >> 4) << 16 | (s->h - 1) >> 4 : 0;
   prog[9] = 0x100;
   prog[12] = ta_movs(1, 0, lohi, false, SGX_PDS_CC_ALWAYS, SGX_PDS_DOUTA);
   prog[13] = ta_movs(2, 0, lohi, false, SGX_PDS_CC_ALWAYS, SGX_PDS_DOUTA);
   prog[14] = ta_movs(0, 0, task, false, SGX_PDS_CC_ALWAYS, SGX_PDS_DOUTU);
   prog[15] = HALT;
   va = pds_put_vtx(c, prog, 3, 4, &rows);
   if (!va) {
      t->full = true;
      return;
   }
   ta_word(t, (terminate ? 0x60000000 : 0x40000000) | ta_pds(c, va));
   ta_word(t, rows << 26 | (terminate ? 0x02022201 : 0x02024201));
}

/* whether the TA route takes this frame: flat or gouraud colored triangles
 * after a clear, no stencil, no tile window */
static bool
ta_takes(const struct sgxws_ht *h)
{
   if (!h->clear || h->clear_stencil >= 0 || h->win_used)
      return false;
   for (unsigned i = 0; i < h->n_tris; i++) {
      const struct ht_tri *t = &h->tris[i];

      if (t->tex >= 0 || t->prog >= 0 || (t->isp.a & HT_ISPA_ISPC))
         return false;
   }
   return true;
}

/* the frame's stream: the clear as a triangle over the target, then the
 * triangles, a state block at each change of ISP or PDS words. 0, or
 * -ENOSPC when the frame's rings are full */
static int
ta_build(struct sgxws_ctx *c, struct sgxws_ht_job *j, const uint32_t clear_pds[3],
         const uint32_t *tri_pds, const struct sgxws_ht_isp *clear_isp)
{
   struct sgxws_ht *h = c->ht;
   const struct sgxws_rt *s = c->rt;
   /* SGX_TA_DRAW_TRIS (bring-up): triangles a draw entry, 1 unless set */
   const char *per_env = getenv("SGX_TA_DRAW_TRIS");
   const unsigned per = per_env ? CLAMP(atoi(per_env), 1, TA_DRAW_TRIS) : 1;
   const unsigned max = 24 + h->n_tris * 8 + (h->n_tris + 1) * 6;
   struct ta_stream t = {.c = c, .max = max, .multi = per > 1};
   uint32_t start = sgxws_frame_alloc(c, SGXWS_FRAME_VDM, max * 4, 16, &t.vdm);
   const struct ht_tri *run[TA_DRAW_TRIS];
   unsigned n_run = 0;

   if (!start)
      return -ENOSPC;
   /* the clear */
   {
      struct ht_tri clr = {
         .v = {0x40004000, (0x4000 + 32 * s->w) << 16 | 0x4000,
               0x40000000 | (0x4000 + 32 * s->h)},
         .z = {h->clear_depth, h->clear_depth, h->clear_depth},
         .argb = {h->clear_argb, h->clear_argb, h->clear_argb},
      };
      const struct ht_tri *one = &clr;
      const uint32_t pds[3] = {clear_pds[0], ta_obj_base(c) | 1, clear_pds[2]};

      ta_state(&t, clear_isp, pds);
      ta_draw(&t, &one, 1);
   }
   const uint32_t *last = NULL;
   const struct sgxws_ht_isp *last_isp = NULL;

   for (unsigned i = 0; i < h->n_tris && !t.full; i++) {
      const struct ht_tri *tri = &h->tris[i];
      const uint32_t *pds = tri_pds + 3 * i;

      if (!last || memcmp(pds, last, 12) || tri->isp.a != last_isp->a ||
          tri->isp.b != last_isp->b || n_run == (per > 1 ? per : TA_DRAW_TRIS)) {
         if (n_run)
            ta_draw(&t, run, n_run);
         n_run = 0;
         if (!last || memcmp(pds, last, 12) || tri->isp.a != last_isp->a ||
             tri->isp.b != last_isp->b)
            ta_state(&t, &tri->isp, pds);
         last = pds;
         last_isp = &tri->isp;
      }
      run[n_run++] = tri;
   }
   if (n_run)
      ta_draw(&t, run, n_run);
   ta_close(&t, false);
   ta_close(&t, true);
   ta_word(&t, 0xc0000000);
   if (t.full)
      return -ENOSPC;
   j->ta = true;
   j->vdm_base = start;
   c->bg_pds[0] = clear_pds[0];
   c->bg_pds[1] = 0;
   c->bg_pds[2] = clear_pds[2];
   if (c->dev->verbose) {
      mesa_logi("sgx: TA frame: %u triangles, %u VDM words at 0x%08x", h->n_tris, t.n, start);
      for (unsigned i = 0; i < t.n; i += 4)
         mesa_logi("sgx: TA vdm %3u: %08x %08x %08x %08x", i, t.vdm[i],
                   i + 1 < t.n ? t.vdm[i + 1] : 0, i + 2 < t.n ? t.vdm[i + 2] : 0,
                   i + 3 < t.n ? t.vdm[i + 3] : 0);
   }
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
   unsigned tiles = nx * ny, n_entries = 0;
   uint32_t sec[4 * 1 + 4], sec_rows, sec_va, *w, base;
   uint32_t argbs[HT_MAX_COLORS], prims[HT_MAX_COLORS], iter_prim = 0;
   uint32_t tex_prims[HT_MAX_TEXS], mod_prims[HT_MAX_TEXS];
   uint32_t prog_prims[HT_MAX_PROGS];
   unsigned n_colors = 0;
   int e, load = -1;
   /* the test hook below (tools/isa/hwt530.py) */
   const char *hwt = getenv("SGX_HT_HWT"), *hwt_temps = getenv("SGX_HT_HWT_TEMPS");
   const unsigned hwt_n = hwt_temps ? atoi(hwt_temps) : 16;

   j->ta = false;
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
   /* A frame without a clear starts from the target's pixels: its clear
    * object samples the target, a texture of linear rows (each tile its own
    * pixels, before the PBE stores the tile) */
   if (!h->clear) {
      /* A strided scanout can use the same linear sampler state when
       * its full pitch is representable as a texture width. The UVs below
       * address just the visible columns. */
      if ((t->t1_layout != 3 && t->t1_layout != 6) || t->stride % 8 ||
          t->stride > 4096 || h->n_texs == HT_MAX_TEXS) {
         mesa_logw("sgx: a frame without a clear of this target isn't rendered on this "
                   "core yet (layout %u, stride %u, %ux%u, %u textures)",
                   t->t1_layout, t->stride, s->w, s->h, h->n_texs);
         return -ENOTSUP;
      }
      h->texs[h->n_texs] = (struct sgxws_ht_tex){
         .va = t->va, .w = t->stride, .h = s->h, .t1_format = t->t1_format, .wrap_s = 2,
         .wrap_t = 2};
      load = h->n_texs++;
   }

   /* the parameter buffer: the fixed blocks, the region headers, the
    * triangles' objects (from a page, none crossing one), then each
    * tile's stream: the clear object, the tile's triangles in draw order (2
    * words an entry), and the end, in 64-byte blocks linked to the next */
   uint32_t *cnt = calloc(tiles, sizeof(*cnt)), *at = calloc(tiles, sizeof(*at));

   if (!cnt || !at) {
      free(cnt), free(at);
      return -ENOMEM;
   }
   for (unsigned i = 0; i < h->n_tris; i++) {
      if ((e = tri_bins(h, &h->tris[i], nx, &n_entries))) {
         free(cnt), free(at);
         return e;
      }
   }
   for (unsigned i = 0; i < n_entries; i++)
      cnt[h->bins[i]]++;
   uint32_t end = ALIGN_POT(HT_HEADERS + tiles * 12, HT_PAGE);

   for (unsigned i = 0; i < h->n_tris; i++) {
      struct ht_tri *tri = &h->tris[i];
      uint32_t size =
         ALIGN_POT((tri_isp(h, tri) + 11 + !!(tri->isp.a & HT_ISPA_ISPC)) * 4, 16);

      if (end / HT_PAGE != (end + size - 1) / HT_PAGE)
         end = ALIGN_POT(end, HT_PAGE);
      tri->obj = end;
      end += size;
   }
   end = ALIGN_POT(end, HT_PAGE);

   for (unsigned i = 0; i < tiles; i++) {
      at[i] = end;
      end += DIV_ROUND_UP(cnt[i] + 1, HT_BLOCK_ENTRIES) * HT_BLOCK;
   }
   /* then the compiled programs' secondary attributes, DMA'd from here */
   uint32_t sa_at = end;

   end += h->n_sa_data * 4;
   if ((e = pb_room(c, end))) {
      free(cnt), free(at);
      return e;
   }

   /* the programs: a nop secondary task, a primary task for each flat color
    * (the clear's first) running `limm o0, #color [skipinv end]`, and one
    * for triangles whose vertices differ: the iterator's packed color
    * (DOUTI), and `or o0, pa0, pa0` once it has landed (DOUTU b19).  Flat
    * colors past HT_MAX_COLORS take the iterated one too, the same color at
    * each vertex (2026-12-07) */
   memset(sec, 0, sizeof(sec));
   sec[0] = doutu(c, h->nop_use, 0);
   sec[1] = 0x00000004;
   sec[4] = DOUTU_DS0;
   sec[5] = HALT;
   sec_va = pds_put(c, sec, 1, 2, &sec_rows);
   for (unsigned i = 0; i <= h->n_tris; i++) {
      struct ht_tri *tri = i ? &h->tris[i - 1] : NULL;
      const uint32_t *v = tri ? tri->argb : NULL;
      uint32_t argb = i ? v[0] : h->clear_argb;
      uint32_t prim[4 * 3 + 4], code[2], use, prim_rows, prim_va;
      unsigned k = 0;

      if (tri && (tri->tex >= 0 || tri->prog >= 0))
         continue;
      while (k < n_colors && argbs[k] != argb)
         k++;
      if (tri)
         tri->color = k;
      if (k < n_colors && !(v && (v[1] != argb || v[2] != argb)))
         continue;
      if (v && (v[1] != argb || v[2] != argb || n_colors == HT_MAX_COLORS)) {
         tri->color = HT_ITER;
         if (iter_prim)
            continue;
         memset(prim, 0, sizeof(prim));
         prim[0] = doutu(c, h->iter_use, 0) | 1u << 19;
         prim[1] = 0x00000004;
         /* ds1[1]: no coordinate set, USE issue 10 (packed), four
          * components, perspective-correct (b24), gouraud, the last issue
          * (2026-12-01) */
         prim[3] = 0x0fc0a00f;
         prim[12] = DOUTU_DS0;
         prim[13] = DOUTI_DS1;
         prim[14] = HALT;
         prim_va = pds_put(c, prim, 3, 3, &prim_rows);
         iter_prim = pds_state(c, prim_va, prim_rows);
         continue;
      }
      code[0] = argb & 0x1fffff;
      code[1] = 0xfca40001 | (argb >> 21 & 0x1f) << 4 | (argb >> 26) << 12;
      unsigned temps = 0;
      { /* a test hook (tools/isa/hwt530.py): SGX_HT_HWT=file of hex USE
         * words makes every flat object but the clear run that program,
         * with SGX_HT_HWT_TEMPS (16) registers (its pixel size, below) */
         const char *hp = n_colors ? hwt : NULL;
         static uint32_t hw[512];
         static unsigned hn;
         FILE *f;

         if (hp && !hn && (f = fopen(hp, "r"))) {
            while (hn < 512 && fscanf(f, "%x", &hw[hn]) == 1)
               hn++;
            fclose(f);
         }
         if (hp && hn >= 2) {
            use = sgxws_usse_upload(c, false, hw, hn / 2, NULL, 0);
            temps = hwt_n;
         } else {
            use = sgxws_usse_upload(c, false, code, 1, NULL, 0);
         }
      }
      if (!use) {
         free(cnt), free(at);
         return -ENOMEM;
      }
      /* this frame's: reused once its render is done (each frame uploads
       * its colors anew; kept, they filled the code windows) */
      sgxws_code_free(c, use);
      memset(prim, 0, sizeof(prim));
      prim[0] = doutu(c, use, temps);
      prim[1] = 0x00000004 | ht_hook(HT_HOOK_DOUTU1_OR); /* an untextured pixel task */
      prim[2] = ht_hook(HT_HOOK_DOUTU2);
      if (temps)
         doutu_temps(c, temps, prim);
      prim[12] = DOUTU_DS0;
      prim[13] = HALT;
      prim_va = pds_put(c, prim, 3, 2, &prim_rows);
      argbs[n_colors] = argb;
      prims[n_colors++] = pds_state(c, prim_va, prim_rows);
   }

   /* a primary task for each texture: DOUTU waiting on the texture (w0
    * b20), DOUTI ds1[1] sampling coordinate set 0 (2D, gouraud, the last
    * issue; nothing to the USE), DOUTT of the texture words, then
    * `or o0, pa0, pa0` (the copy's program, 2026-12-01-1600) */
   for (unsigned k = 0; k < h->n_texs; k++) {
      const struct sgxws_ht_tex *x = &h->texs[k];
      uint32_t prim[4 * 3 + 5], prim_rows, prim_va, tw[3];

      memset(prim, 0, sizeof(prim));
      prim[0] = doutu(c, h->iter_use, 0) | 1u << 20;
      prim[1] = 0x00000004;
      prim[3] = 0x0c00f900;
      sgxws_ht_tex_words(x, tw);
      prim[4] = tw[0], prim[5] = tw[1], prim[6] = tw[2];
      prim[12] = 0x07000345; /* DOUTU ds0[0], ds0[1], ds1[0] */
      prim[13] = DOUTI_DS1;
      prim[14] = 0x07042364; /* DOUTT ds0[2], ds0[3], ds1[2] */
      prim[15] = HALT;
      prim_va = pds_put(c, prim, 3, 4, &prim_rows);
      tex_prims[k] = pds_state(c, prim_va, prim_rows);

      /* times the iterated color: DOUTU waiting on the iterator too (b19),
       * DOUTI ds1[1] the packed color (as the iterated color's), DOUTI
       * ds1[4] the sample, DOUTT, then `sop2 o0, pa0, pa1` (a byte by byte
       * multiply); two primary attributes a pixel */
      prim[0] = doutu(c, h->mod_use, 0) | 1u << 19 | 1u << 20;
      prim[3] = 0x0fc0a00f;
      prim[10] = 0x0c00f900;
      prim[12] = 0x07000345; /* DOUTU ds0[0], ds0[1], ds1[0] */
      prim[13] = 0x070818a2; /* DOUTI ds1[1], ds0[4] (0) */
      prim[14] = 0x07045002; /* DOUTI ds1[4], ds0[2] */
      prim[15] = 0x07042364; /* DOUTT ds0[2], ds0[3], ds1[2], ds1[3] */
      prim[16] = HALT;
      prim_va = pds_put(c, prim, 3, 5, &prim_rows);
      mod_prims[k] = pds_state(c, prim_va, prim_rows);
   }

   /* a primary task for each compiled program: DOUTU (waiting on the
    * iterator when a DOUTI iterates, b19, and on the texture when one
    * samples, b20), a DOUTI a 2D set or a sample, each one's word in
    * ds1[2k + 1] with ds0[2] (0) after it, after a sampling one the DOUTT of
    * its texture's words (ds0 and ds1[0] of a row of their own), then HALT */
   for (unsigned k = 0; k < h->n_progs; k++) {
      const struct sgxws_ht_prog *p = &h->progs[k];
      const unsigned tex_row = MAX2(p->n_iters, 2), rows = tex_row + p->n_tex;
      uint32_t prim[4 * (SGXWS_HT_MAX_SETS + 2 * SGXWS_HT_MAX_SAMPLES) + 2 * SGXWS_HT_MAX_SETS +
                    2 * SGXWS_HT_MAX_SAMPLES + 2],
         prim_rows, prim_va;
      bool iterates = false;
      unsigned n = 0;

      memset(prim, 0, sizeof(prim));
      for (unsigned i = 0; i < p->n_iters; i++) {
         prim[4 * i + 3] = p->douti[i];
         iterates |= !p->douti_tex[i];
      }
      prim[0] = doutu(c, p->code, 0) | (iterates ? 1u << 19 : 0) | (p->n_tex ? 1u << 20 : 0);
      prim[1] = (p->doutu1 ? p->doutu1 : 0x00000004) | ht_hook(HT_HOOK_DOUTU1_OR);
      prim[2] = ht_hook(HT_HOOK_DOUTU2);
      doutu_temps(c, p->temps, prim);
      for (unsigned i = 0; i < p->n_tex; i++)
         sgxws_ht_tex_words(&p->tex[i], prim + 4 * (tex_row + i));
      prim[4 * rows + n++] = DOUTU_DS0;
      for (unsigned i = 0; i < p->n_iters; i++) {
         prim[4 * rows + n++] = DOUTI_DS1 | i << 13; /* src2 row i */
         if (p->douti_tex[i]) {
            /* DOUTT ds0[2r], ds0[2r + 1], ds1[2r] */
            unsigned r = tex_row + p->douti_tex[i] - 1;

            prim[4 * rows + n++] = 0x07000364 | r << 18 | r << 13;
         }
      }
      prim[4 * rows + n++] = HALT;
      prim_va = pds_put(c, prim, rows, n, &prim_rows);
      prog_prims[k] = pds_state(c, prim_va, prim_rows);
   }

   /* PDS secondary, control (the core's background PDSTASK, pixel size 1:
    * the background block's; objects take ht_obj_base), primary */
   const uint32_t obj_ctl = ht_obj_base(c);
   const uint32_t clear_pds[3] = {pds_state(c, sec_va, sec_rows),
                                  HT_PDSTASK(c->dev->core->ht_bg_pdstask) | 0x00030001,
                                  prims[0]};

   base = h->pb[c->slot].va;
   w = h->pb[c->slot].map;
   /* write-combined: zero only the fixed blocks (the core reads words in
    * them nothing sets) and the padding between what's written: after the
    * region headers, each object's tail to 16 bytes or to the page it
    * skips to, before the streams (and each stream's last block, below).
    * The core reads none of the padding, but a frame's buffer then holds
    * the same words whatever the last frame left there */
   memset(w, 0, HT_HEADERS);
   uint32_t pad = HT_HEADERS + tiles * 12;

   for (unsigned i = 0; i < h->n_tris; i++) {
      const struct ht_tri *tri = &h->tris[i];

      memset((char *)w + pad, 0, tri->obj - pad);
      pad = tri->obj + (tri_isp(h, tri) + 11 + !!(tri->isp.a & HT_ISPA_ISPC)) * 4;
   }
   memset((char *)w + pad, 0, at[0] - pad);
   if (h->n_sa_data)
      memcpy(w + sa_at / 4, h->sa_data, h->n_sa_data * 4);
   for (unsigned i = 0; i < h->n_relocs; i++)
      w[sa_at / 4 + h->relocs[i].at] = base + sa_at + h->relocs[i].off;

   /* the background object (the stock render's form): the clear's PDS words;
    * (u, v) per vertex; vertex format 2; three vertices of x << 16 | y in
    * 16ths of a pixel from 0x4000, each with depth 1.0.  The clear object
    * hides it everywhere.  Both reach the bottom of the last tile row, not
    * the target's: rows of a tile below every object, in a frame with a
    * program's secondary attributes, time the 3D out (#360) */
   const unsigned bottom = ny * HT_TILE_H;

   memcpy(w + HT_BG / 4, clear_pds, sizeof(clear_pds));
   w[HT_BG / 4 + 5] = w[HT_BG / 4 + 8] = 0x3f800000;
   w[HT_BG / 4 + 9] = 2;
   w[HT_BG / 4 + 11] = 0x40004000;
   w[HT_BG / 4 + 13] = (0x4000 + 16 * s->w) << 16 | 0x4000;
   w[HT_BG / 4 + 15] = 0x40000000 | (0x4000 + 16 * bottom);
   w[HT_BG / 4 + 12] = w[HT_BG / 4 + 14] = w[HT_BG / 4 + 16] = 0x3f800000;

   /* the PBE words, then the pitch (SGX530: the extent at 12 bits a field,
    * write enable, the pitch in the emits' third operand; SGX535: the
    * SGX545's form, the pitch in word 2, the fifth word unused) */
   w[HT_PBE / 4 + 0] = 0;
   if (c->dev->core->pbe_words_545) {
      w[HT_PBE / 4 + 1] = (s->h - 1) << 16 | (s->w - 1);
      w[HT_PBE / 4 + 2] = ((t->stride - 1) >> 1) << 16 | 0x8000;
   } else {
      w[HT_PBE / 4 + 1] = (s->h - 1) << 12 | (s->w - 1);
      w[HT_PBE / 4 + 2] = 0x8000;
   }
   w[HT_PBE / 4 + 3] = t->va & ~3u;
   w[HT_PBE / 4 + 4] = (t->stride - 1) >> 1;

   /* the TA route (sgxws_dev.native_ta): the PBE words above, the programs,
    * and a VDM stream in place of the objects, streams and headers */
   if (c->dev->native_ta && ta_takes(h)) {
      struct sgxws_ht_isp clear_isp = {HT_ISPA_CLEAR, HT_ISPB_DEFAULT};
      uint32_t *tri_pds = malloc(MAX2(h->n_tris, 1) * 3 * sizeof(uint32_t));

      if (!h->clear_z && t->zls_load)
         clear_isp.a |= 1u << 20;
      for (unsigned i = 0; tri_pds && i < h->n_tris; i++) {
         const struct ht_tri *tri = &h->tris[i];
         bool iter = tri->argb[1] != tri->argb[0] || tri->argb[2] != tri->argb[0];
         unsigned k = 0;

         if (!iter) {
            while (k < n_colors && argbs[k] != tri->argb[0])
               k++;
            iter = k == n_colors;
         }
         tri_pds[3 * i + 0] = clear_pds[0];
         tri_pds[3 * i + 1] = ta_obj_base(c) | (iter ? 2 : 1);
         tri_pds[3 * i + 2] = iter ? iter_prim : prims[k];
      }
      e = tri_pds ? ta_build(c, j, clear_pds, tri_pds, &clear_isp) : -ENOMEM;
      free(tri_pds);
      if (!e) {
         free(cnt), free(at);
         sgxws_bo_cpu_written(&h->pb[c->slot]);
         c->pixev = pixel_event(c, base + HT_PBE, tiles == 1, &c->pixev_rows);
         j->pixel_event = c->pixev;
         j->pixel_event_rows = c->pixev_rows;
         j->pb = &h->pb[c->slot];
         return 0;
      }
      /* (a full ring: host-tiled, as the rest of this frame has it) */
      j->ta = false;
   }

   /* The clear as an object, as the stock driver draws it: one triangle over
    * the whole target, first in every tile's stream.  Tiles where the
    * background object shows beside another object stall the 3D; with the
    * clear object over it they don't (2026-12-03).  It writes the clear's
    * depth unless the frame loads it, and the stencil when it's cleared. */
   uint32_t clear_obj, clear_at = HT_CLEAR / 4 + HT_ISP;
   {
      const uint32_t color[3] = {h->clear_argb, h->clear_argb, h->clear_argb};
      const uint32_t vtx[3] = {(0x4000 + 32 * s->w) << 16 | 0x4000,
                               0x40000000 | (0x4000 + 32 * bottom), 0x40004000};
      const float z[3] = {h->clear_depth, h->clear_depth, h->clear_depth};
      const float one[3] = {1, 1, 1};
      uint32_t pds[3] = {clear_pds[0], obj_ctl | 1, clear_pds[2]};
      struct sgxws_ht_isp clear_isp = {HT_ISPA_CLEAR, HT_ISPB_DEFAULT};

      if (h->clear_stencil >= 0) {
         clear_isp.a |= HT_ISPA_ISPC | (h->clear_stencil & 0xff);
         clear_isp.c = HT_ISPC_CLEAR;
      }
      /* the depth the ZLS loaded stays: no depth write (b20) */
      if (!h->clear_z && t->zls_load)
         clear_isp.a |= 1u << 20;

      if (load >= 0) {
         /* The triangle extends through the last tile. Keep a texel per
          * pixel also when the last row of tiles is only partly covered. */
         const float uv[3][2] = {
            {2.0f * s->w / t->stride, 0}, {0, 2.0f * bottom / s->h}, {0, 0}};

         pds[2] = tex_prims[load];
         object_tex(w + HT_CLEAR / 4, pds, uv, NULL, &clear_isp, vtx, z, one);
         clear_at = HT_CLEAR / 4 + tex_isp(false);
      } else {
         object(w + HT_CLEAR / 4, pds, color, &clear_isp, vtx, z, one);
      }
      clear_obj = HT_STREAM_OBJ(&clear_isp);
   }
   /* the triangles, each with its color's program; an iterated one takes
    * two primary attributes a pixel (one never ends the render) */
   uint32_t last_sec = 0;
   unsigned last_sa = 0, last_base = 0;

   for (unsigned i = 0; i < h->n_tris; i++) {
      const struct ht_tri *tri = &h->tris[i];
      bool iter = tri->argb[1] != tri->argb[0] || tri->argb[2] != tri->argb[0];
      unsigned k = 0;

      if (!iter && tri->prog < 0 && tri->tex < 0) {
         k = tri->color;
         iter = k == HT_ITER;
      }
      uint32_t pds[3] = {clear_pds[0], obj_ctl | (iter ? 2 : 1), iter ? iter_prim : prims[k]};

      /* (the test hook's program: its registers, r0 up, come from the
       * object's pixel size on the SGX530, in fours; the DOUTU word's count
       * doesn't grant them, 2026-12-06) */
      if (!iter && hwt)
         pds[1] = (pds[1] & ~0x7fu) | hwt_n;

      if (tri->prog >= 0) {
         const struct sgxws_ht_prog *p = &h->progs[tri->prog];

         if (tri->n_sa && (!last_sec || tri->sa != last_sa || p->sa_base != last_base)) {
            last_sec = sa_secondary(c, base + sa_at + tri->sa * 4, tri->n_sa, p->sa_base);
            last_sa = tri->sa;
            last_base = p->sa_base;
         }
         if (tri->n_sa)
            pds[0] = last_sec;
         /* b18-21: the secondary attributes, sa0 on, in 32s (1 the stock
          * triangles'; 2026-12-07); 1 doesn't reach sa31 (2026-12-07) */
         pds[1] = ht_prog_ctl(c, p->psize) | ((p->sa_base + tri->n_sa) / 32 + 1) << 18;
         pds[2] = prog_prims[tri->prog];
         object_sets(w + tri->obj / 4, pds, 2 * p->n_sets, h->set_data + tri->sets,
                     &tri->isp, tri->v, tri->z, tri->rhw);
         continue;
      }
      if (tri->tex >= 0) {
         pds[1] = obj_ctl | (tri->modulate ? 2 : 1);
         pds[2] = tri->modulate ? mod_prims[tri->tex] : tex_prims[tri->tex];
         object_tex(w + tri->obj / 4, pds, tri->uv, tri->modulate ? tri->argb : NULL,
                    &tri->isp, tri->v, tri->z, tri->rhw);
         continue;
      }

      object(w + tri->obj / 4, pds, tri->argb, &tri->isp, tri->v, tri->z, tri->rhw);
   }
   /* the streams */
   for (unsigned i = 0; i < tiles; i++) {
      w[at[i] / 4] = clear_obj;
      w[at[i] / 4 + 1] = clear_at;
      cnt[i] = 1;
   }
   for (unsigned i = 0, b = 0; i < h->n_tris; i++) {
      const struct ht_tri *tri = &h->tris[i];
      const uint32_t word = HT_STREAM_OBJ(&tri->isp), isp_at = tri->obj / 4 + tri_isp(h, tri);

      for (unsigned k = 0; k < tri->n_bins; k++, b++) {
         uint32_t *st = ht_entry(w, at[h->bins[b]], cnt[h->bins[b]]++);

         st[0] = word;
         st[1] = isp_at;
      }
   }
   /* a region header per tile, at 8-pixel positions, grouped by macrotile
    * as the stock's render is (sgx530-3d-setup-cleanroom.md): the columns
    * and rows split at half the tiles rounded up to 4, the number in
    * b12-15, b28 on each macrotile's last header and b31 on the frame's.
    * One transfer takes them all */
   const unsigned mx = align(DIV_ROUND_UP(nx, 2), 4), my = align(DIV_ROUND_UP(ny, 2), 4);
   unsigned k = 0;

   for (unsigned m = 0; m < 4; m++) {
      const unsigned x0 = m & 1 ? mx : 0, x1 = m & 1 ? nx : MIN2(mx, nx);
      const unsigned y0 = m & 2 ? my : 0, y1 = m & 2 ? ny : MIN2(my, ny);

      for (unsigned y = y0; y < y1; y++)
         for (unsigned x = x0; x < x1; x++) {
            const unsigned i = y * nx + x;
            const unsigned last = (cnt[i] - 1) / HT_BLOCK_ENTRIES;

            /* each full block's link (the pair 0x80000000, the next
             * block's byte offset), then the end after the last entry */
            for (unsigned b = 0; b < last; b++) {
               w[at[i] / 4 + b * (HT_BLOCK / 4) + 14] = 0x80000000;
               w[at[i] / 4 + b * (HT_BLOCK / 4) + 15] = at[i] + (b + 1) * HT_BLOCK;
            }
            uint32_t *end_entry = w + at[i] / 4 + last * (HT_BLOCK / 4) +
                                  ((cnt[i] - 1) % HT_BLOCK_ENTRIES + 1) * 2;

            /* (the PB isn't zeroed first: the end's second word too, and
             * the rest of its block) */
            end_entry[0] = 0xc0000000;
            memset(end_entry + 1, 0,
                   at[i] + (last + 1) * HT_BLOCK - ((char *)(end_entry + 1) - (char *)w));
            uint32_t *r = w + HT_HEADERS / 4 + 3 * k++;

            /* (macrotile m is the 4x4 grid's 0, 3, 12 or 15; the flags
             * set as written, no read back: the buffer is write-combined) */
            r[0] = x * (HT_TILE_W / 8) << 16 | y * (HT_TILE_H / 8) |
                   ((m & 2) * 6 + (m & 1) * 3) << 12 |
                   (y == y1 - 1 && x == x1 - 1 ? 0x10000000 : 0) |
                   (k == tiles ? 0x80000000 : 0);
            r[1] = at[i];
            r[2] = 0;
         }
   }
   free(cnt), free(at);
   sgxws_bo_cpu_written(&h->pb[c->slot]);
   if (c->dev->verbose)
      mesa_logi("sgx: host-tiled frame: %u triangles, %u stream entries, parameter "
                "buffer %#x bytes", h->n_tris, n_entries, end);

   j->bg_block = base + HT_BG;
   j->pixel_event = pixel_event(c, base + HT_PBE, tiles == 1, &j->pixel_event_rows);
   j->region_headers = base + HT_HEADERS;
   j->n_parts = 1;
   j->part_stride = 0;
   j->last_tile_x = nx - 1;
   j->last_tile_y = ny - 1;
   j->bg_depth = h->clear_depth;
   j->pb = &h->pb[c->slot];
   return 0;
}
