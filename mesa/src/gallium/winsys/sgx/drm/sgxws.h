/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * sgxws: the interface between the gallium driver and the SGX545 winsys.
 *
 * Everything here is GL-level state and the hardware's own words as docs/
 * describes them (STATE.md, PDS.md, ISA.md): nothing from the kernel's
 * services headers.  How a buffer, a context or a submission reaches the
 * kernel is the winsys's business (sgx_frame.h: the powervr_sgx DRM
 * driver); the driver sees opaque handles.
 */

#ifndef SGXWS_H
#define SGXWS_H

#include <stdbool.h>
#include <stdint.h>

#include "sgx_pds.h"

#ifdef __cplusplus
extern "C" {
#endif

struct sgxws_dev;     /* the connection to the GPU's kernel driver */
struct sgxws_ctx;     /* a hardware render context and its rings */
struct sgxws_rt;      /* the TA/3D structures of one target size */
struct sgxws_bo_impl; /* the winsys's side of a buffer */

/* one device allocation, mapped */
struct sgxws_bo {
   uint32_t va;                /* GPU address */
   uint32_t *map;              /* CPU mapping */
   struct sgxws_bo_impl *impl; /* NULL: not allocated */
};

/* what a buffer is for: where it lives and how it is mapped */
enum sgxws_mem {
   SGXWS_MEM_RENDER_TARGET, /* a color buffer the GPU renders to and the CPU
                               may read */
   SGXWS_MEM_TEXTURE,       /* the texture heap (twiddled or strided texels) */
   SGXWS_MEM_VERTEX,        /* vertices and indices the VDM reads */
   SGXWS_MEM_ZLS,           /* depth and stencil a render stores and loads */
   SGXWS_MEM_SCANOUT,       /* a render target a display may scan out: contiguous memory
                               when the kernel has it */
};

/* GL enums the state takes */
#define SGXWS_NEVER    0x200
#define SGXWS_LESS     0x201
#define SGXWS_EQUAL    0x202
#define SGXWS_LEQUAL   0x203
#define SGXWS_GREATER  0x204
#define SGXWS_NOTEQUAL 0x205
#define SGXWS_GEQUAL   0x206
#define SGXWS_ALWAYS   0x207
#define SGXWS_FRONT    0x404
#define SGXWS_BACK     0x405

/* VDM primitive types */
#define SGXWS_TRIANGLES      0
#define SGXWS_LINES          1
#define SGXWS_POINTS         2
#define SGXWS_TRIANGLE_STRIP 3
/* or'd into the VDM's primitive only (sgxws_draw.adjacency) */
#define SGXWS_ADJACENCY      0x10

/*
 * The tiles of a render that may change (SGX544 partial renders): a bit per
 * SGXWS_TILE_MASK_TILE_PX square, in rows of SGXWS_TILE_MASK_ROW_TILES, the
 * top row first (the target's memory order).  A render walks only the tiles
 * set, so the others keep what the target held (EGL_KHR_partial_update's
 * damage, and the extent of what the frame draws).
 */
#define SGXWS_TILE_MASK_TILE_PX   32u
#define SGXWS_TILE_MASK_ROW_TILES 64u /* 2048 pixels, the largest target */
#define SGXWS_TILE_MASK_ROWS      64u
#define SGXWS_TILE_MASK_WORD_BITS 32u
#define SGXWS_TILE_MASK_WORDS \
   (SGXWS_TILE_MASK_ROW_TILES * SGXWS_TILE_MASK_ROWS / SGXWS_TILE_MASK_WORD_BITS)

struct sgxws_tile_mask {
   uint32_t words[SGXWS_TILE_MASK_WORDS];
};

static inline unsigned
sgxws_tile_mask_bit(unsigned tx, unsigned ty)
{
   return ty * SGXWS_TILE_MASK_ROW_TILES + tx;
}

static inline bool
sgxws_tile_mask_test(const struct sgxws_tile_mask *m, unsigned tx, unsigned ty)
{
   unsigned b = sgxws_tile_mask_bit(tx, ty);

   if (tx >= SGXWS_TILE_MASK_ROW_TILES || ty >= SGXWS_TILE_MASK_ROWS)
      return false;
   return (m->words[b / SGXWS_TILE_MASK_WORD_BITS] >> (b % SGXWS_TILE_MASK_WORD_BITS)) & 1u;
}

/* set the tiles that pixels x0 <= x < x1, y0 <= y < y1 touch (clipped to the mask) */
static inline void
sgxws_tile_mask_add_rect(struct sgxws_tile_mask *m, uint32_t x0, uint32_t y0, uint32_t x1,
                         uint32_t y1)
{
   const uint32_t max_x = SGXWS_TILE_MASK_ROW_TILES * SGXWS_TILE_MASK_TILE_PX,
                  max_y = SGXWS_TILE_MASK_ROWS * SGXWS_TILE_MASK_TILE_PX;

   x1 = x1 < max_x ? x1 : max_x;
   y1 = y1 < max_y ? y1 : max_y;
   if (x0 >= x1 || y0 >= y1)
      return;
   for (unsigned ty = y0 / SGXWS_TILE_MASK_TILE_PX; ty <= (y1 - 1) / SGXWS_TILE_MASK_TILE_PX;
        ty++)
      for (unsigned tx = x0 / SGXWS_TILE_MASK_TILE_PX; tx <= (x1 - 1) / SGXWS_TILE_MASK_TILE_PX;
           tx++) {
         unsigned b = sgxws_tile_mask_bit(tx, ty);

         m->words[b / SGXWS_TILE_MASK_WORD_BITS] |= 1u << (b % SGXWS_TILE_MASK_WORD_BITS);
      }
}

/* where a frame's pixels go */
/* A depth/stencil buffer that holds one depth all over and stencil 0, which no render stored into
 * its memory (on): the SGX544's render whose draws wrote neither sets it instead of storing, and
 * one that would load the buffer starts at that depth instead. */
struct sgxws_zls_flat {
   bool on;
   float depth;
};

/* the targets past the first one render may store to (sgxws_target.also_va): the SGX544's end-of-tile
 * task ran five PBE emits a tile, so four targets and the pad emit */
#define SGXWS_TARGETS_ALSO_MAX 3u

struct sgxws_target {
   uint32_t va;     /* BGRA8888, top row first */
   uint32_t stride; /* in pixels; even, or 1 */
   const struct sgxws_bo
      *bo;       /* the buffer (its renders are waited for through it) */
   bool scanout; /* the scanout buffer (stats only) */
   /* the color buffer is the driver's own, for a framebuffer with a depth buffer alone
    * (a shadow map): nothing reads it, so the SGX544's background needn't load it and
    * its end-of-tile task needn't store it (SGX_DEPTH_ONLY) */
   bool no_color;
   /* its format and layout (TEX.md sections 4, 11): the PBE's format code, and
    * how every tile's load samples it, T1's format and layout (6 strided,
    * 3 linear with the pitch rounded up to 8 texels, 0 twiddled, which the
    * PBE then writes twiddled too) */
   uint8_t pbe_format, t1_format, t1_layout;
   /* the program's word is stored unchanged: no dither (integer formats) */
   bool raw;
   /* Depth and stencil kept across renders (ZLS, TEX.md section 7): a buffer
    * of float32 depth for every pixel of the render's tile-padded size, then
    * a stencil byte each: 5 bytes per sgxws_zls_pixels.  The render stores both
    * at its end, and with zls_load starts from them instead of depth 1.0.  0:
    * depth and stencil live only within the render. */
   uint32_t zls_va;
   bool zls_load;
   /* no ZLS load (zls_load false) and no store: depth and stencil live only
    * within the render (sgxws_zls_nostore) */
   bool zls_nostore;
   /* the zls_va buffer's, kept by the winsys across its renders, or NULL: always stored */
   struct sgxws_zls_flat *zls_flat;
   /* 4: the render target is 4x multisampled (its rt made with 4 samples):
    * the PBE resolves each pixel's 2x2 samples (PBE word 2 downscale), and
    * zls_va is then required, a buffer of 4x the bytes, a depth and a
    * stencil per sample (STATE.md "Multisampling (4x)").  0 or 1: one. */
   uint8_t samples;
   /* SGX544: the target's texture words (T0-T3, sgx_tex544.h) for the background load of a
    * render that doesn't clear its color: its memory at va, nearest and clamped, 1:1. T2 (the
    * base) 0: none, and such a render starts from color 0 */
   uint32_t tex544[4];
   /* the words are there for a frame split in two (its second render loads what the first drew)
    * and this render needn't load: its color isn't kept */
   bool split_load_only;
   /* SGX_DEBUG=fprint: the target's content hash (or GPU/imported marker),
    * folded into the job hash in place of T2 */
   uint64_t tex_fprint;
   /* SGX544: partial: only damage's tiles may change (the buffer's
    * EGL_KHR_partial_update region), the others keep the target's contents;
    * false: any tile may */
   bool partial;
   struct sgxws_tile_mask damage;
   /* SGX544: more targets each tile's pixels are stored to as well, one PBE emit each
    * (sgx544_eot_task_targets): of the render's size and the target's format, at also_va[k] with
    * rows also_stride[k] pixels apart (even). One sample only. For a clear of several color
    * attachments to one color in one render: the pixel program's o0 is the one color each emit
    * stores. The caller names their buffers (sgxws_use_bo). */
   uint32_t also_va[SGXWS_TARGETS_ALSO_MAX], also_stride[SGXWS_TARGETS_ALSO_MAX];
   uint8_t n_also;
};

/* A GPU reset since sgxws_reset_status last asked: this context's job
 * hung or faulted (guilty), another's did (innocent), or the device was
 * lost.  The context goes on with a new kernel context: the frames in flight
 * at the reset are lost. */
enum sgxws_reset {
   SGXWS_RESET_NONE,
   SGXWS_RESET_GUILTY,
   SGXWS_RESET_INNOCENT,
   SGXWS_RESET_LOST,
};

/* the pixels of a w x h render's tile-padded size: 32 x 16 tiles, or the
 * 32 x 32 blocks of a host-tiled core's ZLS (ht, sgx_frame530.c) */
static inline uint32_t
sgxws_zls_pixels(uint32_t w, uint32_t h, bool ht)
{
   return ((w + 31) & ~31u) * (ht ? (h + 31) & ~31u : (h + 15) & ~15u);
}

/* ZLS control (render details +0x2c, STATE.md section 6) without the tile
 * count: the base word, store depth and stencil, and load them */
#define SGXWS_ZLS_BASE  0x00111000u
#define SGXWS_ZLS_STORE 0x00060004u
#define SGXWS_ZLS_LOAD  0x00006002u

/* One iteration of an SGX544 fragment program (sgx_frame544.h): coordinate
 * set `set` (the vertex program's outputs from o4 on, set by set), comps
 * F32 components into the next comps pa registers */
#define SGXWS_544_ITERS_MAX 8u
#define SGXWS_544_SA_MAX    23u /* sa values a pixel secondary writes (SGX544_SECONDARY_SA_MAX) */
/*
 * A spilling pixel program's scratch (docs/porting/sgx2-spilling.md): each instance's slot
 * is picked by a key from the special registers (SGX_SPILL_KEY); a draw whose keys times slot
 * bytes pass it is refused. 2 MiB holds the 4-part key 23:9,24:4,18:0,45:0 (16384 keys) with
 * slots up to 128 bytes.
 */
#define SGXWS_544_SPILL_DWORD_BYTES   4u
#define SGXWS_544_SPILL_BYTES         0x200000u
#define SGXWS_544_SPILL_ALIGN_BYTES   SGXWS_544_SPILL_BYTES /* to its size: a keyed base is base | offset */
#define SGXWS_544_SA_READ_WORDS 4u /* T0-T3 of a dependent read's texture state */
#define SGXWS_544_SA_READS_MAX (SGXWS_544_SA_MAX / SGXWS_544_SA_READ_WORDS)
/* the sets a pixel task iterates, one DOUTI each (SGX544_PRIMARY_ITER_DOUTIS_MAX), and the plain
 * sets beside a sample merged after them (SGX544_PRIMARY_DOUTIS_MAX: the texture's words follow) */
#define SGXWS_544_PIXEL_ITERS_MAX  8u
#define SGXWS_544_MERGED_ITERS_MAX 4u
/* a pixel task's list with two samples beside one varying (pds_two_samples): the varying, then
 * the two samples */
#define SGXWS_544_TWO_SAMPLE_ITERS 3u
/* the textures a pixel task samples, one DOUTI and DOUTT each (SGX544_PDS_SAMPLES_MAX) */
#define SGXWS_544_SAMPLES_MAX 2u
struct sgxws_sample544 {
   uint8_t set;  /* the iterated set its coordinate comes from */
   uint8_t unit; /* the texture unit: its words are tex[k] of the draw */
   bool proj;    /* a projective read */
   bool cube;    /* a cube map: a vec3 coordinate */
   uint8_t regs; /* the pa registers its texel takes: 1 packed U8, 2 F16 pairs, 4 F32 */
};
struct sgxws_iter544 {
   uint8_t set;
   uint8_t comps;
   bool f16; /* iterated as F16: two components a register */
};

/* A shader as the hardware runs it: USSE code plus what the PDS programs
 * need to know about it. */
/* The pixel program's DOUTIs (sgxws_prog.douti): one per varying set,
 * gl_FragCoord, non-dependent sample that can't share one, and a discard's
 * depth plane.  Ten is what has been run; past it is unmeasured */
#define SGXWS_MAX_DOUTI 12
/* The pixel program's primary attribute registers (sgxws_prog.pa_dwords):
 * 47 drew, 49 timed the job out (docs/ISA.md "How many DOUTIs").  A
 * measured bound, not the hardware's.  (At 49 the PDS size word's b25-28,
 * 12 over the 4-register units, is 0, sgxws_draw; a 4x target's
 * sample word makes 47 48, 12 units) */
#define SGXWS_MAX_PA 47

struct sgxws_prog {
   bool vertex;
   uint32_t code;      /* USSE main program (device address) */
   /* SGX_DEBUG=fprint: FNV-1a 64 of the final USSE words the SGX544 uploads
    * (the wrapped vertex task or fragment program with its tail); 0 none */
   uint64_t code_fprint;
   uint32_t sec;       /* USSE secondary program (fragment), or 0 */
   uint32_t sec_temps; /* its temporaries */
   uint32_t temps;     /* temporary registers */
   /* vertex: */
   uint32_t in_dwords;   /* primary attribute registers the program uses */
   uint32_t out_dwords;  /* outputs per vertex */
   uint32_t attr_dwords; /* dwords fetched per vertex into pa0.. */
   uint32_t tsp_sizes;   /* TA state: texcoord sizes, 3 bits per set */
   uint32_t tsp_prec;    /* TA state: sets with precision value <= 2 */
   bool point_size;      /* vertex: the last output dword is the point size */
   uint32_t clip_planes; /* vertex: user clip planes, output select b0-7 */
   bool color; /* vertex: set 0 is the vertex color (output select b11) */
   /* fragment: */
   uint32_t sec_dwords; /* constant dwords DMA'd for the secondary program */
   /* DOUTIs, one per iterated input or sample (and the depth plane) */
   struct sgx_pds_douti douti[SGXWS_MAX_DOUTI];
   uint8_t douti_tex[SGXWS_MAX_DOUTI]; /* 0, or the sampler unit + 1 whose DOUTT follows it */
   /* that DOUTT's T3 for this sample: the unit's word with these bits
    * cleared, then these set (an F16 return, sgx_program.c) */
   uint32_t douti_t3_clr[SGXWS_MAX_DOUTI], douti_t3_set[SGXWS_MAX_DOUTI];
   uint32_t n_douti;
   uint32_t pds_middle; /* TA state PDS middle word (0: the default) */
   uint32_t
      pa_dwords; /* fragment: primary attribute registers the program uses */
   /* SGX544 fragment: the sets the PDS iterates into pa, in pa order */
   struct sgxws_iter544 iter544[SGXWS_544_ITERS_MAX];
   uint32_t n_iter544;
   /* SGX544 fragment: the samples the PDS performs, which iterate nothing else
    * (n_iter544 is 0): the texel of sample k lands in pa k, packed U8 */
   struct sgxws_sample544 sample544[SGXWS_544_SAMPLES_MAX];
   uint32_t n_sample544;
   /* SGX544 fragment: the pa registers the program uses, when more than its iterations fill (a
    * dependent read's coordinate pairs and texels; 0: the iterations' own) */
   uint32_t pa544;
   /* SGX544 fragment: values the draw's secondary program writes to sa registers sa544_base..
    * (a dependent read's texture words), n_sa544 of them, 0: no secondary of its own */
   uint32_t sa544[SGXWS_544_SA_MAX];
   /* SGX544: the sampler unit each 4-word sa544 group came from */
   uint8_t sa544_unit[SGXWS_544_SA_READS_MAX];
   uint32_t n_sa544, sa544_base;
   /* SGX544 fragment: the program's own values its draw's secondary writes besides sa544
    * (literals the pair classes read from bank 3 and hoisted uniform expressions,
    * sgx_shader.sec_sa): value k to sa<xsa544_reg[k]>, n_xsa544 of them */
   uint32_t xsa544[SGXWS_544_SA_MAX];
   uint8_t xsa544_reg[SGXWS_544_SA_MAX];
   uint32_t n_xsa544;
   /* SGX544 fragment: a program that spills (docs/porting/sgx2-spilling.md): the sa register
    * its scratch base goes in, and the scratch dwords one instance needs (0: no spilling). The
    * draw's secondary writes the context's scratch buffer's address there */
   uint32_t spill_sa544, spill_dwords544;
   /* with a slot key: each key's bytes and how many keys there can be (the scratch must hold
    * their product) */
   uint32_t spill_slot_bytes544, spill_keys544;
   /* SGX544 fragment that discards (docs/porting/cores/usse2-isa.md "discard"): a two-phase
    * program whose atst8 kills, drawn punch-through; the draw's secondary writes the kill's two
    * test words to sa<kill_sa544> and sa<kill_sa544 + 1> */
   bool kill544;
   uint32_t kill_sa544;
   /* SGX544 fragment that writes its depth: depthf in the kill's place (kill544 set too, its two
    * sa words the same), drawn in SGXWS_PASS_TYPE_VAL_DEPTH_FEEDBACK */
   bool depth544;
   /* SGX544 vertex: each set's components (o4 on, set by set), 0 past the last */
   uint8_t set_comps544[SGXWS_544_ITERS_MAX];
   /* both: */
   uint32_t const_dwords; /* vertex: constants DMA'd after the driver block */
};

/* Blending is fragment code (STATE.md section 3): in a translucent pass o0
 * holds the tile's color, and the color epilogue is
 *    sop2 o0, pa<c>, o0 [skipinv end c1 c2 cop a1 a2 aop]
 * dst.rgb = (s1 * c1) cop (s2 * c2), dst.a = (s1.a * a1) aop (s2.a * a2),
 * s1 the shader's color, s2 the tile's; with swap the sources trade places
 * (sop2 o0, o0, pa<c>), for a reverse subtract.  SRC_ALPHA,
 * ONE_MINUS_SRC_ALPHA is c1=a1=s1a, c2=a2=1-s1a, add. */
enum sgxws_bsel {
   SGXWS_BS_ZERO,
   SGXWS_BS_S1,
   SGXWS_BS_S2,
   SGXWS_BS_S1A,
   SGXWS_BS_S2A,
   SGXWS_BS_ASAT,    /* color only: min(s1.a, 1 - s2.a) */
   SGXWS_BS_INV = 8, /* or'd in: 1 - the selection */
};
enum sgxws_bop { SGXWS_BOP_ADD, SGXWS_BOP_SUB, SGXWS_BOP_MIN, SGXWS_BOP_MAX };

/* The color epilogue: blend (sop2), then the color mask.  A color mask is
 *    sopwm o0, pa<c>, pa<c> [skipinv end mask=wmask c1=zero c2=zero cop=max
 * aop=max] after the color, a bit per byte of the packed BGRA8 (B b0, G b1, R
 * b2, A b3); with a blend before it, the
 * sop2 writes pa<c> back and doesn't end the program. */
struct sgxws_blend {
   uint8_t blend;          /* the sop2 below */
   uint8_t c1, c2, a1, a2; /* sgxws_bsel; a1/a2 only zero, s1a, s2a (+ inv) */
   uint8_t cop, aop;       /* sgxws_bop */
   uint8_t swap;
   uint8_t wmask; /* bytes written; 0xf: no sopwm */
   /* With a constant factor sop2's selectors can't name it (STATE.md
    * "Constant-color blending"): each side is multiplied out with sopwm into
    * r0, r1 and the two added, in place of the sop2 above.  Factors as
    * enum sgxws_bfactor; the blend color, packed BGRA8, in sa2. */
   uint8_t constant;
   uint8_t fs, fd, fsa, fda;
   /* the alpha side's products trade r0 and r1, so its subtract runs the
    * other way from the color's (SUBTRACT against REVERSE_SUBTRACT) */
   uint8_t atrade;
   /* every pixel shaded (past a discard's feedback) stores 1 at
    * sa[SGXWS_VISIBLE_SA] + 4: occlusion queries */
   uint8_t visible;
};
#define SGXWS_VISIBLE_SA 6

/* a constant-color blend's factors, in glBlendFunc's order */
enum sgxws_bfactor {
   SGXWS_BF_ZERO,
   SGXWS_BF_ONE,
   SGXWS_BF_SRC_COLOR,
   SGXWS_BF_ONE_MINUS_SRC_COLOR,
   SGXWS_BF_SRC_ALPHA,
   SGXWS_BF_ONE_MINUS_SRC_ALPHA,
   SGXWS_BF_DST_ALPHA,
   SGXWS_BF_ONE_MINUS_DST_ALPHA,
   SGXWS_BF_DST_COLOR,
   SGXWS_BF_ONE_MINUS_DST_COLOR,
   SGXWS_BF_SRC_ALPHA_SATURATE,
   SGXWS_BF_CONSTANT_COLOR,
   SGXWS_BF_ONE_MINUS_CONSTANT_COLOR,
   SGXWS_BF_CONSTANT_ALPHA,
   SGXWS_BF_ONE_MINUS_CONSTANT_ALPHA,
};
#define SGXWS_BLEND_CONST_SA 2

/* A pixel rectangle of the target in memory order (the first row on top):
 * x0 <= x < x1, y0 <= y < y1 */
struct sgxws_rect {
   uint32_t x0, y0, x1, y1;
};

/* sgxws_state.pass_type values (ISPA b25-27) */
#define SGXWS_PASS_TYPE_VAL_OPAQUE      0u
#define SGXWS_PASS_TYPE_VAL_TRANSLUCENT 1u
#define SGXWS_PASS_TYPE_VAL_PUNCH_THROUGH 4u /* a discarding program's (the stock driver's) */
/* a program that writes its depth with depthf (usse2-isa.md "Writing pixel depth": 5 and 4 both
 * write it on the A31, 0 does not; 5 is the SGX545's for gl_FragDepth) */
#define SGXWS_PASS_TYPE_VAL_DEPTH_FEEDBACK 5u

struct sgxws_state {
   uint32_t depth_func; /* 0 = depth test off */
   bool depth_write;
   uint32_t cull;       /* 0, SGXWS_FRONT or SGXWS_BACK */
   bool front_ccw;      /* front faces wind CCW in the target's memory
                         * (gallium's sense: y down) */
   uint32_t color_mask; /* ISPB color mask: R8 G4 B2 A1 */
   uint32_t pass_type;  /* ISPA b25-27: 0 opaque, 1 translucent (o0
                         * starts as the tile's color: blending),
                         * 2 translucent with discard, 4 punch-through
                         * (discard) */
   /* the viewport transform, as gallium gives it */
   float vp_scale[3], vp_translate[3];
   /* draws reach only these pixels: the scissor and the viewport's rectangle
    * (STATE.md "Scissor and partial viewports"); never empty */
   struct sgxws_rect clip;
   float line_width;
   bool sprite; /* points that generate gl_PointCoord: ISPA object type 4 */
   /* stencil (STATE.md "ISPC"): ISPC words and references, face 0 the block's
    * first group and 1 its second, which two_sided sends */
   bool stencil, two_sided;
   uint32_t ispc[2];
   uint8_t stencil_ref[2];
   /* glPolygonOffset (STATE.md "polyoff"): on per object (ISPB b23), its
    * units and factor the render's, so a draw with others ends the render; on the
    * SGX544 whole numbers of the draw's own (sgx544_ispb) */
   bool depth_bias;
   int32_t bias_units;
   float bias_factor;
   /* SGX544: bias_unit set, the render's polygon-offset unit, 2^(bias_unit_log2 + 23) float32
    * steps at the depth (0x0424, DRM_POWERVR_SGX_EXT_SGX544_DEPTH_BIAS); a draw with another
    * ends the render. Unset: the kernel's default unit. sgxws_bias_unit_ok: whether it is taken */
   bool bias_unit;
   int8_t bias_unit_log2;
   /* occlusion queries: 0, or 1 + the ISP visibility register (0-7) the
    * draw's visible samples are counted in (ISPB VISTEST and VISREG); the
    * frame's counters reach sgxws_vis_counts(sgxws_vis_slot()) */
   uint16_t vis;
};

#define SGXWS_MAX_INDICES 0xffff

/* One vertex DMA (PDS DOUTD, PDS.md, program forms): dwords (1-16)
 * of a vertex from va + index * stride into attribute register reg; with
 * defaults, the components past dwords up to 4 read 0, 0, 0, 1.  block > 0:
 * va is an offset into the draw's copy block block - 1.  idx_op: the index
 * as it is, or index & idx_arg, or index >> idx_arg (a batched draw's
 * instances: the vertex in an instance, and the instance) */
enum sgxws_idx_op {
   SGXWS_IDX = 0,
   SGXWS_IDX_AND,
   SGXWS_IDX_SHR,
};

struct sgxws_fetch {
   uint32_t va, stride;
   uint8_t dwords, reg, block;
   bool defaults;
   uint8_t idx_op;
   uint16_t idx_arg;
};

/* the DMAs a draw may have, its defaults counted */
#define SGXWS_MAX_FETCH 30
/* and on the SGX544 (its vertex streams), a fetch of fewer than 4 dwords with defaults taking two */
#define SGXWS_544_FETCHES_MAX 8

/* CPU memory the draw copies into its frame as is (a client array's bytes) */
struct sgxws_block {
   const void *cpu;
   uint32_t bytes;
};

struct sgxws_draw {
   uint32_t prim;         /* SGXWS_* */
   /* the indices in GL's adjacency form of prim (lists and the strip):
    * the VDM draws without the adjacent ones (VDM draw word 0 b24) */
   bool adjacency;
   /* TSP word 1 bits besides the vertex program's: the sets the fragment
    * program iterates as F16 and doesn't sample from (SGX_DEBUG=tspf16) */
   uint32_t tsp_f16;
   uint32_t count;        /* vertices */
   const uint32_t *verts; /* count x vs->attr_dwords dwords */
   /* NULL: the vertices in order; else n_indices 16-bit indices into them
    * (at most SGXWS_MAX_INDICES) */
   const uint16_t *indices;
   uint32_t n_indices;
   /* or both already in device memory (the driver's vertex cache): their
    * addresses, nothing copied (verts_va 16-byte aligned, idx_va even) */
   uint32_t verts_va, idx_va;
   /* or n_fetch DMAs (the vertex buffers where they are, or copies of client
    * arrays): no vertices copied, verts and verts_va unused; the indices
    * copied from indices, or where they are at idx_va (even) */
   const struct sgxws_fetch *fetch;
   unsigned n_fetch;
   const struct sgxws_block *blocks;
   unsigned n_blocks;
   const struct sgxws_prog *vs, *fs;
   const struct sgxws_state *state;
   const uint32_t *fs_consts; /* fs->sec_dwords dwords */
   /* an SGX544 pixel program's own sa values for this draw (fs->n_xsa544 of them: its hoisted uniform
    * expressions worked out from the draw's values, a program drawn with other values); NULL:
    * fs->xsa544, those it was made with */
   const uint32_t *fs_xsa;
   const uint32_t *vs_consts; /* vs->const_dwords dwords */
   const uint32_t (*tex)[4];  /* per sampler unit: the DOUTT words T0-T3; on an SGX544
                                 * per sample (fs->sample544[k]): the words of its texture */
   /* SGX_DEBUG=fprint: content hashes of those textures (or markers), folded
    * into the job hash in place of each T2 address; NULL: zeros */
   const uint64_t *tex_fprint; /* fs->n_sample544 entries */
   const uint64_t *sa_fprint;  /* fs->n_sa544 / SGXWS_544_SA_READ_WORDS entries */
   /* A program's constants that don't fit in SA (the compiler's ld.a.d from
    * a memory block): copied to frame memory, a new block each draw, whose
    * address + 512 * j goes in the program's SA register base[j] (an index
    * into fs_consts, or into vs_consts) */
   struct sgxws_const_mem {
      const uint32_t *words;
      uint32_t dwords; /* 0: none */
      uint8_t n_bases, base[16]; /* SGX_MAX_MEM_BASES */
   } vs_mem, fs_mem;
   /* Uniform blocks (the compiler's ld.a.d from a block's address): each
    * copied to frame memory, the copy's address written into the program's
    * SA register sa (an index into fs_consts or vs_consts, -1 none) and into
    * word mem of its memory block (0 none). A block with a key the frame
    * has copied already (the same key, bytes and contents' source) is
    * copied once a frame; key 0: copied every draw */
   const struct sgxws_ubo *ubos;
   unsigned n_ubos;
   /* SGX_TSKIP (sgx_tskip.h): the draw's change-tracking signature (NULL: none), and the
    * driver's ns making it */
   const uint32_t *tskip_sig;
   unsigned tskip_words;
   uint64_t tskip_ns;
};

struct sgxws_ubo {
   const void *data;
   uint32_t bytes;
   uint64_t key;
   bool fs; /* the fragment program's, else the vertex program's */
   /* room the programs write, nothing copied (data only names it) */
   bool scratch;
   int16_t sa;
   uint16_t mem;
};
#define SGXWS_MAX_UBOS 32

/* where the winsys's time goes (SGX_STATS) */
struct sgxws_stats {
   uint64_t ns_flush, ns_cmd,
      ns_kick; /* all of sgxws_flush; the TA command; the kick */
   uint64_t ns_target_wait,
      ns_slot_wait; /* a target's or ring slot's last render */
   uint64_t ns_sync_wait, ns_fence_wait;    /* a synchronous flush; fences */
   uint64_t ns_latency, ns_latency_scanout; /* kick to done (renders a wait
                                               saw end); of those, into the
                                               scanout buffer */
   unsigned n_latency, n_latency_scanout;
   unsigned room_flushes; /* frames submitted early because a ring filled */
   uint64_t gpu_indices, gpu_verts; /* what the VDM was given: indices, and the
                                       vertices they index */
   unsigned state_sent, state_skipped; /* draws' TA state blocks */
   /* USSE programs copied into the code heaps, and their bytes ([0] pixel, [1] vertex) */
   unsigned usse_uploads[2];
   uint64_t usse_upload_bytes[2];
   unsigned bo_allocs, bo_cached, bo_busy; /* buffers allocated; from the
                                              cache; cached ones still in use */
   uint64_t bo_new_bytes; /* the bytes of those made anew, the largest */
   uint32_t bo_new_max;
   unsigned gem_live, gem_made, gem_closed, code_resets; /* GEM objects: live;
                                              made, closed, code chunks emptied */
   uint64_t gem_bytes;                     /* the live ones' bytes */
   unsigned zombies, cached;               /* freed, held: for the GPU; cached */
   uint64_t zombie_bytes, cached_bytes;
};

/* SGX_DEBUG=hosttime: where a frame's host time goes, phase by phase (sgxws_host_time_add),
 * summed and printed as one "sgx hosttime:" line every SGXWS_HOST_TIME_REPORT_FRAMES frames */
enum sgxws_host_phase {
   /* the driver's: draw_vbo, of it the winsys's recording (sgxws_draw), clears, the flush
    * (sgx_flush_frame), the waits for renders (sgx_finish, fences), maps for reading */
   SGXWS_HOST_PHASE_DRAW,
   SGXWS_HOST_PHASE_DRAW_RECORD,
   SGXWS_HOST_PHASE_DRAW_PROGRAMS, /* of the draw: its programs for its uniform values */
   SGXWS_HOST_PHASE_DRAW_TEXTURES, /* of it: the hoisted values and the texture words */
   SGXWS_HOST_PHASE_CLEAR,
   SGXWS_HOST_PHASE_FLUSH,
   SGXWS_HOST_PHASE_FINISH_WAIT,
   SGXWS_HOST_PHASE_MAP,
   /* the winsys's flush: the SGX544 frame build (all of it, then its parts) */
   SGXWS_HOST_PHASE_BUILD,
   SGXWS_HOST_PHASE_BUILD_CODE,   /* the background, end-of-tile and store programs */
   SGXWS_HOST_PHASE_BUILD_ROOM,   /* the frame rings' room and places */
   SGXWS_HOST_PHASE_BUILD_TA,     /* sgx544_frame_ta: the control stream */
   SGXWS_HOST_PHASE_BUILD_3D,     /* sgx544_frame_3d but its region array */
   SGXWS_HOST_PHASE_BUILD_REGION, /* the region array, its marks and kept tiles */
   SGXWS_HOST_PHASE_BUILD_STREAMS, /* sgx544_frame_clear_objects: the tile streams */
   SGXWS_HOST_PHASE_PUT_REGION,   /* the region arrays to the GPU's memory */
   SGXWS_HOST_PHASE_PUT_STREAMS,  /* the tile streams to it */
   SGXWS_HOST_PHASE_PUT_OTHER,    /* the rest of the frame's words to it */
   /* the rest of the flush */
   SGXWS_HOST_PHASE_TARGET_WAIT,
   SGXWS_HOST_PHASE_CODE_SYNC,
   SGXWS_HOST_PHASE_KICK,         /* the submit, its ioctl included */
   SGXWS_HOST_PHASE_SLOT_WAIT,    /* the next ring slot's last render */
   SGXWS_HOST_PHASE_RING_RESET,
   SGXWS_HOST_PHASES
};
#define SGXWS_HOST_TIME_REPORT_FRAMES 50u

/* debugging aids the driver passes on (its SGX_DEBUG options) */
struct sgxws_dev_options {
   bool verbose;      /* print every frame submitted */
   bool flush_rt;     /* SGX_FLUSH_HW_RENDER_TARGET at a target's destruction */
   const char *trace; /* a pvrtrace log of this client (services only) */
   unsigned
      trace_kicks; /* and memory copies for its first n kicks only (0: all) */
   int dry_run;    /* frames from the n-th on are built (and traced) but never
                      sent; -1: off */
   unsigned frame_gap_us; /* idle time after each render */
   unsigned slots;        /* frames in flight, 2 to SGXWS_MAX_SLOTS (0: 4) */
   unsigned ta_split;     /* a TA kick every n objects of a frame, the scene's
                             render at its end (0: one kick a frame) */
   bool state_always;     /* every draw its own programs and TA state */
   bool grow_rings;       /* frame rings start small and grow (sgx_frame.c) */
   bool no_ring_cap;      /* SGX_DEBUG=noringcap: no cap on a ring's chunks over all slots */
   bool no_sec_reuse;     /* SGX_DEBUG=nosecreuse: secondary blocks and programs built every draw */
   unsigned pb_pages;     /* the parameter buffer's size; the device's first
                             render context sizes it for everyone (0: the
                             kernel's default) */
   bool fprint;           /* SGX_DEBUG=fprint: log one sgx: fprint line per job */
   bool nosubmit;         /* SGX_DEBUG=nosubmit: build every frame, never kick it */
   bool host_time;        /* SGX_DEBUG=hosttime: time the frame's host phases */
   bool no_region_reuse;  /* SGX_DEBUG=norgncache: an SGX544 frame builds its region array afresh */
   bool no_streams_reuse; /* SGX_DEBUG=nostreamcache: and its tile streams */
   bool no_export_fence;  /* SGX_DEBUG=noexportfence: no fence of earlier renders on a buffer's dma-buf
                             at its export (powervr_sgx) */
   bool bringup;          /* SGX_DEBUG=bringup: drive a bring-up core too */
};

/* fd: the GPU's kernel driver; opts may be NULL */
struct sgxws_dev *sgxws_dev_create(int fd,
                                   const struct sgxws_dev_options *opts);
void sgxws_dev_destroy(struct sgxws_dev *d);

/* What the GPU is and what it renders to, as its kernel driver reports it. */
struct sgxws_device_info {
   uint32_t core_id;       /* EUR_CR_CORE_ID */
   uint32_t core_revision; /* EUR_CR_CORE_REVISION */
   uint32_t num_cores;     /* cores that run jobs (an MP part's); 0: not reported */
   uint32_t rt_max_width, rt_max_height, rt_max_samples;
   uint16_t pci_vendor, pci_device; /* 0 when the GPU is not a PCI function */
   /* zero-copy draws (vertex buffers DMAed where they are) by default:
    * powervr_sgx's; services' only on request (SGX_DEBUG=zerocopy) */
   bool zero_copy;
   /* contexts can be created at low, normal or high priority */
   bool priorities;
};

const struct sgxws_device_info *sgxws_dev_info(const struct sgxws_dev *d);

int sgxws_bo_alloc(struct sgxws_dev *d, struct sgxws_bo *bo, enum sgxws_mem mem,
                   uint32_t size, uint32_t align);
/* a CPU mapping (the fbdev framebuffer) made a render target; services only
 * (-ENOTSUP) */
int sgxws_bo_wrap(struct sgxws_dev *d, struct sgxws_bo *bo, void *cpu,
                  uint32_t size);
void sgxws_bo_free(struct sgxws_dev *d, struct sgxws_bo *bo);

/* Sharing (powervr_sgx only; -ENOTSUP otherwise).  A buffer imported or
 * exported is shared: renders that read or write it are ordered against
 * other users through its dma-buf's fences (implicit sync), when the frame
 * names it (sgxws_use_bo; a frame's target is named by sgxws_begin). */
bool sgxws_dev_has_dmabuf(const struct sgxws_dev *d);
/* a dma-buf (linear; the GPU reads and writes it in place, the CPU through its
 * mapping) */
int sgxws_bo_import(struct sgxws_dev *d, struct sgxws_bo *bo, int dmabuf_fd,
                    uint32_t size);
/* a new dma-buf fd of the buffer (the caller closes it) */
int sgxws_bo_export(struct sgxws_dev *d, const struct sgxws_bo *bo,
                    int *dmabuf_fd);
/* its GEM handle on the device's fd */
int sgxws_bo_kms_handle(const struct sgxws_bo *bo, uint32_t *handle);
static inline bool
sgxws_bo_valid(const struct sgxws_bo *bo)
{
   return bo->impl != NULL;
}
/* wait for the submitted renders that write a render target (0 when done) */
/* the CPU wrote a shared buffer (through its map): the next job that uses it
 * has the kernel write the CPU's lines back first */
void sgxws_bo_cpu_written(struct sgxws_bo *bo);
/* a buffer to be rendered into: its sync data, for sgxws_bo_wait */
void sgxws_bo_prepare_target(struct sgxws_dev *d, struct sgxws_bo *bo);
/* the buffer the frame being recorded renders into, NULL when none is */
const struct sgxws_bo *sgxws_target_bo(const struct sgxws_ctx *c);
int sgxws_bo_wait(const struct sgxws_bo *bo, unsigned timeout_ms);

/* priority: -1 low, 0 normal, 1 high (the backend's scheduler; high may
 * need privileges and falls back to normal) */
struct sgxws_ctx *sgxws_ctx_create(struct sgxws_dev *d, int priority);
void sgxws_ctx_destroy(struct sgxws_ctx *c);

/* ask: also ask the kernel, for a reset that no submit has met yet (a frame
 * waited for and read back, the context then idle) */
enum sgxws_reset sgxws_reset_status(struct sgxws_ctx *c, bool ask);
struct sgxws_rt *sgxws_rt_create(struct sgxws_ctx *c, uint32_t w, uint32_t h);
/* the largest side of an SGX544's 4x target (sgx544_words.h, SGX544_TARGET_PX_MAX_4X) */
#define SGXWS_SGX544_4X_PX_MAX 1024u
/* the same with samples 1 or 4, up to sgxws_dev_info's rt_max_samples */
struct sgxws_rt *sgxws_rt_create_samples(struct sgxws_ctx *c, uint32_t w,
                                         uint32_t h, unsigned samples);
void sgxws_rt_destroy(struct sgxws_ctx *c, struct sgxws_rt *rt);

/*
 * Compiled programs (mesa/src/sgx/compiler: flat USSE words, low word
 * first), finalized into phases (docs/ISA.md "Phases, visibility feedback
 * and discard") and uploaded:
 *  - vertex: phase 0 = the prologue; phase 1 = the shader (temps
 *    temporaries), then emit the vertex; then the epilogue phase every
 *    vertex program needs (docs/GEN.md);
 *  - fragment: phas, the shader, then `mov o0, pa<color_pa> [end]` (output
 *    mode 1: the packed BGRA8 color to the PBE), or the blend and color
 *    mask epilogue (sgxws_blend; a blend draws with sgxws_state.translucent);
 *  - fragment secondary (uniform-only code): phas, the code, `nop [end]`.
 */
/* A USSE2 core's compiled program (the SGX544, sgx_frame544_rec.c): a
 * vertex program's body (writing n_out outputs) wrapped in phas.i and the
 * vertex emit, a fragment
 * program as compiled with nops after it; phase1 > 0: a discarding fragment program whose
 * word 0 is phas.i #phase1, the uploader adding the program's place in its code base
 * window (usse2-isa.md "discard"). Its device address, 0 if it
 * doesn't load. */
uint32_t sgxws_upload_usse2(struct sgxws_ctx *c, bool vertex, const uint64_t *code,
                            unsigned n, unsigned n_out, unsigned phase1, uint64_t *fprint);
uint32_t sgxws_upload_vs(struct sgxws_ctx *c, const uint64_t *code, unsigned n,
                         unsigned temps);
/* A fragment program's visibility feedback (docs/ISA.md "Phases, visibility
 * feedback and discard"); the program's last instruction (phase 0's, when
 * split) is the compiler's feedback nop.
 *  - discard_pa >= 0: it discards (p1 = keep); the PDS iterates the depth
 *    plane into pa<discard_pa>.. for pcoeff, and atst8 takes the nop's place.
 *  - depth_pa >= 0: it writes gl_FragDepth, in pa<depth_pa> at the nop;
 *    depthf takes the nop's place, predicated on p1 when it also discards.
 *    Without a discard, pcoeff's slot is a no-op (`mov pa0, pa0`), as in
 *    the vendor driver's points path. The draw's pass type is 5.
 *  - ms4: for a 4x target, where the PDS puts the sample positions word in
 *    pa<discard_pa> and the plane after it: pcoeff reads pa<discard_pa + 1>. */
struct sgxws_fs_feedback {
   int discard_pa;
   int depth_pa;
   bool ms4;
};
uint32_t sgxws_upload_fs(struct sgxws_ctx *c, const uint64_t *code, unsigned n,
                         unsigned color_pa, const struct sgxws_blend *blend,
                         const struct sgxws_fs_feedback *fb, unsigned temps);
/* a program split around its discard: code (phase 0) ends at the feedback
 * nop, code1 (phase 1, only for the pixels that pass) leaves the color in
 * pa<color_pa1> */
uint32_t sgxws_upload_fs_split(struct sgxws_ctx *c, const uint64_t *code,
                               unsigned n, const uint64_t *code1, unsigned n1,
                               unsigned color_pa1,
                               const struct sgxws_blend *blend,
                               const struct sgxws_fs_feedback *fb,
                               unsigned temps);
void sgxws_blend_words(const struct sgxws_blend *b, unsigned color_pa, bool end,
                       uint32_t w[2]);
/* a program's color out, with no phase after it: the blend (NULL: none),
 * then the color mask, or `mov o0, pa<c> [end]`; at most
 * SGXWS_EPILOGUE_MAX instructions into w, their count returned */
#define SGXWS_EPILOGUE_MAX 6
unsigned sgxws_fs_epilogue(uint32_t *w, const struct sgxws_blend *blend,
                           unsigned color_pa, bool host_tiled);
uint32_t sgxws_upload_fs_secondary(struct sgxws_ctx *c, const uint64_t *code,
                                   unsigned n);

/* a program uploaded above (any of them, each blend variant on its own) is
 * no longer drawn with: its code goes once the renders that may run it are
 * done */
void sgxws_code_free(struct sgxws_ctx *c, uint32_t va);

/* built-in shaders (src/sgx/compiler/usse1/sgx_fixed.c) */
enum sgxws_builtin {
   SGXWS_VS_XY,      /* gl_Position = vec4(a0.xy, 0, 1) */
   SGXWS_VS_XYZ,     /* gl_Position = vec4(a0.xyz, 1) */
   SGXWS_FS_UNIFORM, /* gl_FragColor = mediump uniform vec4, FP16 at
                        fs_consts[9..10] */
};
void sgxws_prog_builtin(struct sgxws_ctx *c, enum sgxws_builtin which,
                        struct sgxws_prog *p);
#define SGXWS_FS_UNIFORM_DWORDS 11
#define SGXWS_FS_UNIFORM_OFF    9
uint32_t sgxws_f16(float x);

/* Start a frame into rt / target, unless it is the one being recorded.
 * Recording into another target first flushes the current frame. */
int sgxws_begin(struct sgxws_ctx *c, struct sgxws_rt *rt,
                const struct sgxws_target *t);
/* The frame being recorded is rt's, into va (sgxws_begin would go on) */
bool sgxws_goes_on(const struct sgxws_ctx *c, const struct sgxws_rt *rt,
                   uint32_t va);
bool sgxws_recording(struct sgxws_ctx *c);
/* The frame being recorded needn't store its depth and stencil (on): their
 * contents are undefined (invalidate_resource).  Off again when something is
 * drawn into it.  Only a render that loads nothing drops its ZLS: one that
 * loaded needs it for the load (the SGX530's stores whenever it loads), and a
 * 4x render keeps it, as the kernel needs it. */
void sgxws_zls_nostore(struct sgxws_ctx *c, bool on);

/* Hardware tests only (sgx_hwt): the frames begun from now on end their
 * tiles with these words as the end-of-tile program instead of the
 * target's (docs/GL3.md, test H1); NULL goes back to the target's.  At most
 * SGXWS_EOT_OVERRIDE_WORDS. */
#define SGXWS_EOT_OVERRIDE_WORDS 64
void sgxws_hwt_eot(struct sgxws_ctx *c, const uint32_t *words, unsigned n);

/* Hardware tests only (sgx_hwt): every draw whose vertex program is at vs
 * gets its six VDM index-list words (STATE.md "VDM draw") as (w & and_mask)
 * | or_mask, and its vertex task's DOUTU words 0 and 1 ORed with doutu_or;
 * NULL stops it. */
struct sgxws_hwt_vdm {
   uint32_t vs;
   uint32_t and_mask[6], or_mask[6];
   uint32_t doutu_or[2];
};
void sgxws_hwt_vdm(struct sgxws_ctx *c, const struct sgxws_hwt_vdm *poke);

/* a shared buffer the frame being recorded reads (a texture) or writes */
void sgxws_use_bo(struct sgxws_ctx *c, const struct sgxws_bo *bo, bool write);
/* whether the frame's list has room for these buffers as well (every shared
 * buffer a render touches must be listed: the kernel keeps only those
 * coherent); if not, the caller submits the frame first */
bool sgxws_use_bo_room(const struct sgxws_ctx *c,
                       const struct sgxws_bo *const *bos, unsigned n);

/* glClear(COLOR) of the whole target: a screen-covering object (NOTES.md
 * "Clear") */
int sgxws_clear(struct sgxws_ctx *c, const float rgba[4], float depth,
                bool write_depth, unsigned wmask, int stencil);
int sgxws_draw(struct sgxws_ctx *c, const struct sgxws_draw *d);
/* A draw for the frame's pre-pass: run before every draw of the frame
 * begun (sgxws_begin), as a job of its own the flush kicks first, its stores
 * visible to them. It draws nothing (its vertices outside the clip volume);
 * its state's clip is the pre-pass target's. -ENOTSUP with no frame begun or
 * on a host-tiled core. */
int sgxws_pre_draw(struct sgxws_ctx *c, const struct sgxws_draw *d);
/* a core that bins frames on the CPU (sgx_core.host_tiled): a triangle the
 * driver shaded and clipped, in window coordinates (x and y in pixels from
 * the target's top left, z 0 to 1, then 1/w), with a color per vertex
 * (blended across it), over what the frame drew before it */
int sgxws_ht_tri(struct sgxws_ctx *c, const float xyzw[3][4], const float rgba[3][4]);
/* a vertex of host-tiled triangles: its x, y, z and 1/w (xyzw), its
 * attributes (a texture's u and v, or a program's coordinate sets), and the
 * words its x and y and its color (rgba, or none) take, made once
 * (sgxws_ht_vert) for all the triangles that share it */
struct sgxws_ht_vert {
   const float *xyzw, *attr;
   uint32_t xy, argb;
};
void sgxws_ht_vert(struct sgxws_ht_vert *v, const float *xyzw, const float *attr,
                   const float *rgba);
/* sgxws_ht_tri over such vertices, each its color */
int sgxws_ht_tri_v(struct sgxws_ctx *c, const struct sgxws_ht_vert *const v[3]);
int sgxws_ht_clear_tris(struct sgxws_ctx *c, uint32_t argb, float depth, bool color,
                        bool write_depth, int stencil);
/* a texture a host-tiled triangle samples (level 0): its address, size, the
 * T1 format (sgx_tex_format), twiddled or linear rows or a cube map's six
 * twiddled faces, the magnification and minification filters, and the wrap
 * of S and T (T0's: 0 repeat, 1 mirrored, 2 clamped) */
struct sgxws_ht_tex {
   uint32_t va, w, h;
   uint8_t t1_format;
   bool twiddled, linear, min_linear, cube;
   /* a twiddled chain sampled with mipmaps (its levels after T2), the
    * levels blended */
   bool mips, mip_linear;
   uint8_t wrap_s, wrap_t;
   uint8_t lod_down; /* eighths of a level below the TPU's LOD (T0 b21-26) */
};
/* its three texture words (T0, T1, T2): a DOUTT's, or an smp's in SA */
void sgxws_ht_tex_words(const struct sgxws_ht_tex *x, uint32_t t[3]);
/* the same, its pixels the texture sampled at each vertex's (u, v) (attr),
 * times its color (blended) when modulate is set */
int sgxws_ht_tri_tex(struct sgxws_ctx *c, const struct sgxws_ht_vert *const v[3],
                     const struct sgxws_ht_tex *tex, bool modulate);
/* a compiled pixel program for host-tiled triangles (sgxws_ht_upload_fs):
 * its code, the object's pixel size (registers a pixel, temporaries and
 * primary attributes), the 2D coordinate sets a vertex carries, and the
 * PDS's iterations (DOUTI words, in pa order) */
#define SGXWS_HT_MAX_SETS 10
#define SGXWS_HT_MAX_SAMPLES 4
struct sgxws_ht_prog {
   uint32_t code;
   uint8_t psize, n_sets, n_iters;
   /* its temporaries (r0 on), the color out's included */
   uint8_t temps;
   /* the secondary attributes' first register: SGXWS_HT_SA_BASE, or
    * SGXWS_BLEND_CONST_SA for a constant-color blend (the color, then the
    * program's constants from SGXWS_HT_SA_BASE) */
   uint8_t sa_base;
   uint32_t douti[SGXWS_HT_MAX_SETS + SGXWS_HT_MAX_SAMPLES];
   /* a sampling DOUTI's texture: k + 1 for tex[k], else 0 */
   uint8_t douti_tex[SGXWS_HT_MAX_SETS + SGXWS_HT_MAX_SAMPLES];
   uint8_t n_tex;
   struct sgxws_ht_tex tex[SGXWS_HT_MAX_SAMPLES];
   /* a program that discards: its DOUTU word 1 (punch-through phase one,
    * phase 1's entry); 0 for the others */
   uint32_t doutu1;
};
/* the compiler's code, then its color out (sgxws_fs_epilogue): its address.
 * With plane_pa >= 0 the code discards (its last instruction the feedback
 * nop): it runs as two phases, the visibility test on the depth plane the
 * PDS iterates into pa<plane_pa>.. ending phase 0, and *doutu1 is set */
uint32_t sgxws_ht_upload_fs(struct sgxws_ctx *c, const uint64_t *code, unsigned n,
                            unsigned color_pa, const struct sgxws_blend *blend,
                            int plane_pa, uint32_t *doutu1);
/* the ISP words the triangles from here take (STATE.md "ISPA", "ISPB",
 * "ISPC"): the depth compare and write, the pass type, the color mask, and
 * the stencil (c, when a's b8 is set).  face[0] for the triangles wound
 * counterclockwise in the target's memory, row 0 at the bottom (as the
 * SGX545's first group, STATE.md "ISPA"), face[1] for the others */
struct sgxws_ht_isp {
   uint32_t a, b, c;
};
void sgxws_ht_state(struct sgxws_ctx *c, const struct sgxws_ht_isp face[2]);
/* bin the next triangles only to tiles win[0]..win[2] across and win[1]..win[3]
 * down (16x16 pixels, inclusive), the rest of each left out; NULL: every
 * tile it covers */
void sgxws_ht_tile_window(struct sgxws_ctx *c, const unsigned win[4]);
/* set (or reset) the ISP's visible bit over pixels [r[0], r[2]) x [r[1], r[3]),
 * in the tiles the window allows: later triangles draw only where it is set */
int sgxws_ht_visible(struct sgxws_ctx *c, const unsigned r[4], bool set);
/* the frame has room for a triangle of this program or texture (either
 * may be NULL): a frame holds 16 of each */
bool sgxws_ht_fits(const struct sgxws_ctx *c, const struct sgxws_ht_prog *p,
                   const struct sgxws_ht_tex *tex);
/* a host-tiled triangle running a compiled program: each vertex's attr is
 * its 2 * p->n_sets floats; sa, n_sa words for its secondary attributes from
 * p->sa_base (the program's constants from SGXWS_HT_SA_BASE) */
#define SGXWS_HT_SA_BASE 9
int sgxws_ht_tri_prog(struct sgxws_ctx *c, const struct sgxws_ht_vert *const v[3],
                      const struct sgxws_ht_prog *p, const uint32_t *sa, unsigned n_sa);
/* the next host-tiled program triangles' constants in memory (NULL: none,
 * once the draw is done): copied into the frame once, and its address (512
 * bytes on for each further base) in each of m->base[] (SA registers, of the
 * blocks from sa_base) */
void sgxws_ht_const_mem(struct sgxws_ctx *c, const struct sgxws_const_mem *m,
                        unsigned sa_base);
/* Submit the frame; with timeout_ms, wait up to that long for its render (0
 * when done), else return once it is submitted.  A no-op when nothing is
 * recorded. */
int sgxws_flush(struct sgxws_ctx *c, unsigned timeout_ms);
/* drop the frame being recorded without submitting it (a replay that failed part way): its
 * draws go, so the programs freed since the last kick are free once that kick is done */
void sgxws_drop_frame(struct sgxws_ctx *c);
/* wait for every submitted render.  On a core that isn't host-tiled the
 * waits go on past timeout_ms while jobs finish (frame_wait) */
int sgxws_wait_idle(struct sgxws_ctx *c, unsigned timeout_ms);
/* the context's next kick waits for the sync file fd on the GPU (a dependency
 * of its job in the kernel), not the CPU: fd is merged with any given since the
 * last kick, and stays the caller's. Until a kick takes it, sgxws_wait_idle
 * waits for it on the CPU (a CPU command after the wait, or a submit with
 * nothing to kick). 0, or a negative errno (the caller waits on the CPU) */
int sgxws_ctx_wait_fence(struct sgxws_ctx *c, int fd);
/* the dependencies no kick has taken yet, waited for on the CPU with no
 * timeout, as the waits they stand for (0, or a negative errno) */
int sgxws_ctx_fence_wait(struct sgxws_ctx *c);
/* wait for the renders up to kick number seq (0 when done; timeout 0 polls) */
int sgxws_wait_seq(struct sgxws_ctx *c, uint32_t seq, unsigned timeout_ms);
/* the syncobj (on the device's fd) and its timeline point that kick seq signals, for a client's
 * own fences (a Vulkan fence or semaphore made to follow the render): 0 with both set; -ENOENT
 * when seq is done already or was never kicked (nothing to follow), -ENOTSUP when the kernel
 * interface has no syncobjs. Valid until seq's slot is kicked again (c->slots kicks on). */
int sgxws_seq_syncobj(struct sgxws_ctx *c, uint32_t seq, uint32_t *syncobj, uint64_t *point);
/* the last kick known done, looking without waiting; the kick number the
 * frame being recorded will get (renders finish in kick order) */
uint32_t sgxws_done_seq(struct sgxws_ctx *c);
uint32_t sgxws_next_seq(const struct sgxws_ctx *c);
/* whether kick seq is done, looking without waiting: polls only when it
 * isn't known done yet, and only the kicks up to it */
bool sgxws_seq_done(struct sgxws_ctx *c, uint32_t seq);
/* whether kick seq is known done, from what earlier polls saw: never polls */
bool sgxws_seq_known_done(struct sgxws_ctx *c, uint32_t seq);
/* Occlusion queries (powervr_sgx with a microkernel that collects the ISP's
 * visibility counters).  sgxws_vis_ok: whether the kernel takes them.
 * sgxws_vis_slot: the result slot of the frame being recorded, which
 * sgxws_vis_counts reads once the frame (sgxws_next_seq when it was
 * recorded) is done: eight counters, one a visibility register.  A slot is
 * used again SGXWS_VIS_SLOTS frames later.  -1: none (no memory). */
#define SGXWS_VIS_SLOTS 128
bool sgxws_vis_ok(struct sgxws_dev *d);
/* whether the kernel takes a render's polygon-offset unit (sgxws_state.bias_unit) */
bool sgxws_bias_unit_ok(struct sgxws_dev *d);

/* 1 when a render has finished since the GPU last powered up, 0 when none
 * has (an SGX545's first one interpolates its first primitives' varyings
 * wrong: sgx_context.c warm_up), -1 when the kernel doesn't say */
int sgxws_rendered(struct sgxws_dev *d);
int sgxws_vis_slot(struct sgxws_ctx *c);
const uint32_t *sgxws_vis_counts(const struct sgxws_ctx *c, unsigned slot);
/* visibility register reg's samples over the frames (kicks) lo to hi; false
 * when one of them isn't done (or its slot was used again since) */
bool sgxws_vis_sum(struct sgxws_ctx *c, uint32_t lo, uint32_t hi, unsigned reg,
                   uint64_t *sum);
static inline bool
sgxws_seq_after(uint32_t a, uint32_t b)
{
   return (int32_t)(a - b) > 0;
}
/* objects recorded in the frame being recorded */
unsigned sgxws_frame_objects(const struct sgxws_ctx *c);
/* whether a color or depth clear now ends the render and starts another, which keeps neither
 * depth nor stencil: on the SGX544, a clear after draws whose order matters (false elsewhere) */
bool sgxws_clear_ends_render(const struct sgxws_ctx *c);
/* the winsys's counters; reset: start them again */
void sgxws_get_stats(struct sgxws_ctx *c, struct sgxws_stats *s, bool reset);
/* SGX_DEBUG=hosttime: ns more in phase p (nothing when off); whether it is on */
void sgxws_host_time_add(struct sgxws_ctx *c, enum sgxws_host_phase p, uint64_t ns);
bool sgxws_host_time_on(const struct sgxws_ctx *c);

#ifdef __cplusplus
}
#endif

#endif
