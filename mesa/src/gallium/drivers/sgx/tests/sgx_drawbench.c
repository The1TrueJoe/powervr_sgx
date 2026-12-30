/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_drawbench: the CPU a draw costs in the gallium driver on an SGX544,
 * with no GPU.  The real screen and context run over a fake device (every
 * buffer host memory, every kick done at once), and the draws replay the
 * shapes of glmark2's CPU-bound scenes through the pipe_context:
 *
 *   pulsar  five small quads a frame, each with its own matrix uniform
 *   build   one non-indexed draw of a big mesh (position and normal), a new
 *           matrix every frame
 *   shading the same mesh drawn indexed, a new matrix every frame
 *   static  the build draw with the same matrix every frame
 *
 *   sgx_drawbench [-f FRAMES] [-v VERTICES] [-s SCENE] [-q]
 *
 *   sgx_drawbench -t 2d|2darray|cube|3d [-u UNITS]
 *
 * times the first draw instead, its compiles in it, of a pixel program that adds up UNITS mipmapped LINEAR
 * textures of a kind.
 *
 * Prints, per scene, the microseconds of CPU a frame and a draw.  With -q
 * (the meson test) it runs a few frames of each scene and only checks that
 * every draw was recorded.  Run it under callgrind for the breakdown:
 *
 *   valgrind --tool=callgrind sgx_drawbench -s build -f 20
 */

#include "compiler/glsl_types.h"
#include "gallium/drivers/sgx/sgx_context.h"
#include "gallium/drivers/sgx/sgx_disk_cache.h"
#include "gallium/drivers/sgx/sgx_program.h"
#include "gallium/drivers/sgx/sgx_public.h"
#include "gallium/drivers/sgx/sgx_resource.h"
#include "gallium/drivers/sgx/sgx_screen.h"
#include "gallium/winsys/sgx/drm/sgx_fprint.h"
#include "gallium/winsys/sgx/drm/sgx_frame.h"
#include "nir.h"
#include "nir_builder.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "sgx_core.h"
#include "sgx_tex544.h"
#include "util/format/u_format.h"
#include "util/box.h"
#include "util/disk_cache.h"
#include "util/u_inlines.h"

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>

#define BENCH_TARGET_W        800u
#define BENCH_TARGET_H        600u
#define BENCH_FRAMES_DEFAULT  200u
#define BENCH_FRAMES_QUICK    4u
/* glmark2's horse is about 21,000 vertices as a triangle list */
#define BENCH_MESH_VERTS      21000u
#define BENCH_PULSAR_QUADS    5u
#define BENCH_QUAD_VERTS      6u
#define BENCH_MAT4_DWORDS     16u
#define BENCH_VEC4_DWORDS     4u
#define BENCH_POS_DWORDS      3u
#define BENCH_NORMAL_DWORDS   3u
#define BENCH_COLOR_DWORDS    4u
#define BENCH_TEXCOORD_DWORDS 2u
/* uniform slots (vec4 slots as st hands them over; rescale_uniform makes them dwords) */
#define BENCH_UBO_MATRIX_SLOT 0u
#define BENCH_UBO_COLOR_SLOT 4u
#define BENCH_UBO_TIME_SLOT   5u
#define BENCH_UBO_COLOR_OFFSET (BENCH_UBO_COLOR_SLOT * BENCH_VEC4_DWORDS)
#define BENCH_UBO_TIME_OFFSET   (BENCH_UBO_TIME_SLOT * BENCH_VEC4_DWORDS)
#define BENCH_UBO_DWORDS        24u
#define BENCH_COLOR_R          0u
#define BENCH_COLOR_G          1u
#define BENCH_COLOR_B          2u
#define BENCH_COLOR_A          3u
#define BENCH_MAT4_C0           0u
#define BENCH_MAT4_C1           4u
#define BENCH_MAT4_C2           8u
#define BENCH_MAT4_C3           12u
#define BENCH_MAT4_ROW_X        0u
#define BENCH_MAT4_ROW_Y        1u
#define BENCH_MAT4_ROW_Z        2u
#define BENCH_MAT4_ROW_W        3u
#define BENCH_US_PER_MS       1000.0
#define BENCH_NS_PER_US       1000.0
#define BENCH_ANGLE_STEP      0.01f
#define BENCH_FAKE_BOS_MAX    4096u
#define BENCH_FAKE_PAGE       0x1000u
#define BENCH_FAKE_FD         1000
/* the A31's SGX544MP2 as its kernel reports it */
#define BENCH_CORE_ID         0x01191201u
#define BENCH_CORE_REVISION   0x00010105u
#define BENCH_WINDOW_LOG2     19u
#define BENCH_VTX_BASE_INDEX  10u
#define BENCH_SLOTS           2u
#define BENCH_DRM_NAME        "powervr_sgx"
#define BENCH_REC_FIRST_CAP   256u
/* the check's frames of each scene it runs */
#define BENCH_CHECK_FRAMES    6u
/* the vertex task's attribute registers the input check reads, and its FNV-1a hash */
#define BENCH_INPUT_REGS_MAX  32u
#define BENCH_INPUT_HASH_START 0xcbf29ce484222325ull
#define BENCH_INPUT_HASH_PRIME 0x100000001b3ull

/* ---- the fake device ---- */

struct fake_dev {
   struct sgxws_dev base;
   uint32_t next_va[16];
};

static struct fake_dev fake;
static unsigned fake_kicks;
/* the draws the winsys recorded */
static unsigned bench_recorded;
/* with bench_rec: the content hashes of each draw's programs, vertex then pixel */
static bool bench_rec;
static uint64_t *rec_words;
static unsigned rec_n, rec_cap;
static const struct sgxws_kif fake_kif;
/* the fake's buffers, to read the GPU's view of memory (a vertex DMA, an index read) */
struct fake_bo_rec {
   uint32_t va, size;
   uint8_t *map;
};
static struct fake_bo_rec *fake_bos;
static unsigned fake_n_bos, fake_bos_cap;

static uint32_t
align_up(uint32_t v, uint32_t a)
{
   return (v + a - 1) & ~(a - 1);
}

static int
fake_bo_alloc(struct sgxws_dev *d, struct sgxws_bo *bo, enum sgx_heap heap, uint32_t attribs,
              uint32_t size, uint32_t align)
{
   struct fake_dev *fd = (struct fake_dev *)d;
   struct sgxws_bo_impl *impl = calloc(1, sizeof(*impl));
   uint32_t a = align < BENCH_FAKE_PAGE ? BENCH_FAKE_PAGE : align;
   uint32_t sz = align_up(size ? size : 4, BENCH_FAKE_PAGE);
   uint32_t va = align_up(fd->next_va[heap], a);

   (void)attribs;
   if (!impl)
      return -ENOMEM;
   bo->map = aligned_alloc(BENCH_FAKE_PAGE, sz);
   if (!bo->map) {
      free(impl);
      return -ENOMEM;
   }
   memset(bo->map, 0, sz);
   fd->next_va[heap] = va + sz;
   impl->kif = &fake_kif;
   impl->size = sz;
   bo->va = va;
   bo->impl = impl;
   if (fake_n_bos == fake_bos_cap) {
      fake_bos_cap = fake_bos_cap ? fake_bos_cap * 2 : BENCH_REC_FIRST_CAP;
      fake_bos = realloc(fake_bos, fake_bos_cap * sizeof(*fake_bos));
   }
   if (fake_bos)
      fake_bos[fake_n_bos++] = (struct fake_bo_rec){va, sz, (uint8_t *)bo->map};
   return 0;
}

/* the CPU address of GPU address va, n bytes from it in one buffer; NULL past them */
static const void *
fake_cpu(uint32_t va, uint32_t n)
{
   for (unsigned i = 0; i < fake_n_bos; i++)
      if (va >= fake_bos[i].va && (uint64_t)va + n <= (uint64_t)fake_bos[i].va + fake_bos[i].size)
         return fake_bos[i].map + (va - fake_bos[i].va);
   return NULL;
}

static void
fake_bo_free(struct sgxws_dev *d, struct sgxws_bo *bo)
{
   (void)d;
   if (!bo->impl)
      return;
   for (unsigned i = 0; i < fake_n_bos; i++)
      if (fake_bos[i].map == (uint8_t *)bo->map) {
         fake_bos[i] = fake_bos[--fake_n_bos];
         break;
      }
   free(bo->map);
   free(bo->impl);
   bo->impl = NULL;
   bo->map = NULL;
}

static int
fake_bo_wait(const struct sgxws_bo *bo, unsigned timeout_ms)
{
   (void)bo;
   (void)timeout_ms;
   return 0;
}

static int
fake_ctx_init(struct sgxws_ctx *c)
{
   (void)c;
   return 0;
}

static void
fake_ctx_fini(struct sgxws_ctx *c)
{
   (void)c;
}

static int
fake_rt_init(struct sgxws_ctx *c, struct sgxws_rt *rt)
{
   (void)c;
   (void)rt;
   return 0;
}

static void
fake_rt_fini(struct sgxws_ctx *c, struct sgxws_rt *rt)
{
   (void)c;
   (void)rt;
}

static int
fake_kick(struct sgxws_ctx *c, uint32_t seq)
{
   (void)c;
   (void)seq;
   fake_kicks++;
   return 0;
}

static int
fake_wait_seq(struct sgxws_ctx *c, uint32_t seq, unsigned timeout_ms)
{
   (void)c;
   (void)seq;
   (void)timeout_ms;
   return 0;
}

static void
fake_dev_destroy(struct sgxws_dev *d)
{
   (void)d;
}

static const struct sgxws_kif fake_kif = {
   .name = "drawbench",
   .dev_destroy = fake_dev_destroy,
   .bo_alloc = fake_bo_alloc,
   .bo_free = fake_bo_free,
   .bo_wait = fake_bo_wait,
   .ctx_init = fake_ctx_init,
   .ctx_fini = fake_ctx_fini,
   .rt_init = fake_rt_init,
   .rt_fini = fake_rt_fini,
   .kick = fake_kick,
   .wait_seq = fake_wait_seq,
};

/* the backend sgxws_dev_create calls for a powervr_sgx fd: the fake device */
int
sgxws_powervr_sgx_dev_create(int fd, const struct sgxws_dev_options *opts, struct sgxws_dev **d)
{
   static const uint32_t bases[16] = {
      [SGX_HEAP_GENERAL] = 0x30000000u,  [SGX_HEAP_TADATA] = 0x50000000u,
      [SGX_HEAP_KDATA] = 0x58000000u,    [SGX_HEAP_PIXSHADER] = 0x37000000u,
      [SGX_HEAP_VTXSHADER] = 0x38000000u, [SGX_HEAP_PDSPIXEL] = 0x2e000000u,
      [SGX_HEAP_PDSVERTEX] = 0x2e800000u, [SGX_HEAP_SYNC] = 0x5c000000u,
      [SGX_HEAP_3DPARAMS] = 0x60000000u, [SGX_HEAP_TEXTURE] = 0xf0000000u,
   };

   (void)fd;
   memset(&fake, 0, sizeof(fake));
   fake.base.kif = &fake_kif;
   fake.base.info.core_id = BENCH_CORE_ID;
   fake.base.info.core_revision = BENCH_CORE_REVISION;
   fake.base.info.zero_copy = true;
   fake.base.usse_window_log2 = BENCH_WINDOW_LOG2;
   fake.base.usse_base_index[1] = BENCH_VTX_BASE_INDEX;
   fake.base.nosubmit = opts && opts->nosubmit;
   for (unsigned h = 0; h < 16; h++) {
      fake.base.heap_base[h] = bases[h];
      fake.next_va[h] = bases[h] + BENCH_FAKE_PAGE;
   }
   *d = &fake.base;
   return 0;
}

/* the fd is the powervr_sgx driver's */
drmVersionPtr
drmGetVersion(int fd)
{
   drmVersionPtr v = calloc(1, sizeof(*v));

   (void)fd;
   if (v) {
      v->name = strdup(BENCH_DRM_NAME);
      v->name_len = strlen(BENCH_DRM_NAME);
   }
   return v;
}

void
drmFreeVersion(drmVersionPtr v)
{
   if (!v)
      return;
   free(v->name);
   free(v);
}

/* ---- the shaders, as the state tracker hands them over ---- */

static nir_variable *
in_var(nir_builder *b, const struct glsl_type *t, const char *name, unsigned slot)
{
   nir_variable *v = nir_variable_create(b->shader, nir_var_shader_in, t, name);

   v->data.location = VERT_ATTRIB_GENERIC0 + slot;
   v->data.driver_location = slot;
   return v;
}

/* gl_Position = M * vec4(position, 1.0) from the vec4 slots of uniform 0,
 * plus the time uniform; Color = the second input (a color, or the normal as
 * vec4(n, 1.0)) times the color uniform */
static nir_shader *
make_vs(bool normal)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX,
                                                  sgx_get_nir_options(false), "bench_vs");
   nir_variable *pos = in_var(&b, glsl_vec_type(BENCH_POS_DWORDS), "position", 0);
   nir_variable *second = in_var(&b, normal ? glsl_vec_type(BENCH_NORMAL_DWORDS) : glsl_vec4_type(),
                                 normal ? "normal" : "vtxcolor", 1);
   nir_variable *out_pos =
      nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "gl_Position");
   nir_variable *out_col =
      nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "Color");
   nir_def *col[BENCH_VEC4_DWORDS], *p, *acc, *ucol, *utime, *vcol;

   out_pos->data.location = VARYING_SLOT_POS;
   out_col->data.location = VARYING_SLOT_VAR0;
   for (unsigned i = 0; i < BENCH_VEC4_DWORDS; i++)
      col[i] = nir_load_uniform(&b, BENCH_VEC4_DWORDS, 32, nir_imm_int(&b, 0),
                                .base = BENCH_UBO_MATRIX_SLOT + i, .range = 1,
                                .dest_type = nir_type_float32);
   ucol = nir_load_uniform(&b, BENCH_VEC4_DWORDS, 32, nir_imm_int(&b, 0),
                           .base = BENCH_UBO_COLOR_SLOT, .range = 1,
                           .dest_type = nir_type_float32);
   utime = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0),
                            .base = BENCH_UBO_TIME_SLOT, .range = 1,
                            .dest_type = nir_type_float32);
   b.shader->num_uniforms = BENCH_UBO_DWORDS;
   p = nir_load_var(&b, pos);
   acc = nir_fadd(&b, nir_fmul(&b, col[0], nir_channel(&b, p, 0)), col[3]);
   acc = nir_fadd(&b, nir_fmul(&b, col[1], nir_channel(&b, p, 1)), acc);
   acc = nir_fadd(&b, nir_fmul(&b, col[2], nir_channel(&b, p, 2)), acc);
   acc = nir_fadd(&b, acc, utime);
   nir_store_var(&b, out_pos, acc, 0xf);
   if (normal)
      vcol = nir_vec4(&b, nir_channel(&b, nir_load_var(&b, second), 0),
                      nir_channel(&b, nir_load_var(&b, second), 1),
                      nir_channel(&b, nir_load_var(&b, second), 2),
                      nir_imm_float(&b, 1.0f));
   else
      vcol = nir_load_var(&b, second);
   nir_store_var(&b, out_col, nir_fmul(&b, vcol, ucol), 0xf);
   nir_shader_gather_info(b.shader, nir_shader_get_entrypoint(b.shader));
   return b.shader;
}

static nir_shader *
make_fs(void)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                  sgx_get_nir_options(false), "bench_fs");
   nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "Color");
   nir_variable *out =
      nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "gl_FragColor");

   in->data.location = VARYING_SLOT_VAR0;
   in->data.interpolation = INTERP_MODE_SMOOTH;
   in->data.precision = GLSL_PRECISION_MEDIUM;
   out->data.location = FRAG_RESULT_COLOR;
   nir_store_var(&b, out, nir_load_var(&b, in), 0xf);
   nir_shader_gather_info(b.shader, nir_shader_get_entrypoint(b.shader));
   return b.shader;
}

/* ---- the scenes ---- */

enum bench_scene {
   BENCH_PULSAR,
   BENCH_BUILD,
   BENCH_SHADING,
   BENCH_STATIC,
   BENCH_VALUES, /* pulsar's quads, their matrices of zeros, ones, signs, extremes */
   BENCH_REAL,   /* pulsar's quads, a real affine rotation matrix, equal-channel color, time */
   BENCH_MAT01,  /* pulsar's quads, matrices of zeros and ones, equal-channel color, time */
   BENCH_FLAP,   /* pulsar's quads, a rotation with entries equal in some draws only */
   BENCH_SCENES,
};

static const char *const scene_names[BENCH_SCENES] = {"pulsar", "build", "shading", "static",
                                                             "values", "real", "mat01", "flap"};

struct bench {
   struct pipe_screen *screen;
   struct pipe_context *pipe;
   struct pipe_resource *target;
   struct pipe_resource *qbuf, *vbuf, *ibuf;
   void *vs, *vs_normal, *fs, *velems, *velems_normal, *rast, *dsa, *blend;
   unsigned mesh_verts;
   float mvp[BENCH_UBO_DWORDS];
};

static double
cpu_ns(void)
{
   struct timespec t;

   clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
   return t.tv_sec * 1e9 + t.tv_nsec;
}

static struct pipe_resource *
make_buffer(struct pipe_screen *s, unsigned bind, const void *data, unsigned bytes)
{
   struct pipe_resource t = {
      .target = PIPE_BUFFER, .format = PIPE_FORMAT_R8_UNORM, .bind = bind,
      .width0 = bytes, .height0 = 1, .depth0 = 1, .array_size = 1,
   };
   struct pipe_resource *r = s->resource_create(s, &t);

   if (r)
      memcpy(sgx_resource(r)->data, data, bytes);
   return r;
}

/* a matrix entry in [1, 2): a generic positive value, never 1.0, distinct per entry and
 * angle (the generic class of sgx_spec_patch.h) */
#define BENCH_MATRIX_EXP_BITS       0x3f800000u
#define BENCH_MATRIX_MANTISSA_MASK  0x007fffffu
#define BENCH_MATRIX_MIX_A          0x9e3779b9u
#define BENCH_MATRIX_MIX_B          0x85ebca6bu
#define BENCH_MATRIX_MIX_BITS       16u

static void
rotation(float a, float m[BENCH_MAT4_DWORDS])
{
   uint32_t ab, seed;

   memcpy(&ab, &a, sizeof(ab));
   seed = (ab ^ (ab >> BENCH_MATRIX_MIX_BITS)) * BENCH_MATRIX_MIX_A;
   for (unsigned k = 0; k < BENCH_MAT4_DWORDS; k++) {
      uint32_t mant = (seed + (k + 1u) * BENCH_MATRIX_MIX_B) & BENCH_MATRIX_MANTISSA_MASK;
      bool dup;

      do {
         uint32_t bits;

         if (!mant)
            mant = k + 1u;
         bits = BENCH_MATRIX_EXP_BITS | mant;
         memcpy(&m[k], &bits, sizeof(bits));
         dup = false;
         for (unsigned j = 0; j < k && !dup; j++)
            dup = m[j] == m[k];
         if (dup)
            mant = (mant + 1u) & BENCH_MATRIX_MANTISSA_MASK;
      } while (dup);
   }
}

/* the scenes' programs, made again (their specializations and templates start afresh) */
static bool
make_shaders(struct bench *bb)
{
   struct pipe_context *p = bb->pipe;
   struct pipe_shader_state vs = {.type = PIPE_SHADER_IR_NIR, .ir.nir = make_vs(false)};
   struct pipe_shader_state vsn = {.type = PIPE_SHADER_IR_NIR, .ir.nir = make_vs(true)};
   struct pipe_shader_state fs = {.type = PIPE_SHADER_IR_NIR, .ir.nir = make_fs()};

   if (bb->vs) {
      p->bind_vs_state(p, NULL);
      p->bind_fs_state(p, NULL);
      p->delete_vs_state(p, bb->vs);
      p->delete_vs_state(p, bb->vs_normal);
      p->delete_fs_state(p, bb->fs);
   }
   bb->fs = p->create_fs_state(p, &fs);
   p->bind_fs_state(p, bb->fs);
   bb->vs = p->create_vs_state(p, &vs);
   bb->vs_normal = p->create_vs_state(p, &vsn);
   return bb->vs && bb->vs_normal && bb->fs;
}

static bool
bench_init(struct bench *bb, unsigned mesh_verts)
{
   struct pipe_screen *s;
   struct pipe_context *p;

   memset(bb, 0, sizeof(*bb));
   bb->mesh_verts = mesh_verts;
   bb->screen = s = sgx_screen_create(BENCH_FAKE_FD, NULL, NULL);
   if (!s)
      return false;
   bb->pipe = p = s->context_create(s, NULL, 0);
   if (!p)
      return false;

   struct pipe_resource rt = {
      .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_B8G8R8A8_UNORM,
      .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW,
      .width0 = BENCH_TARGET_W, .height0 = BENCH_TARGET_H, .depth0 = 1, .array_size = 1,
   };
   bb->target = s->resource_create(s, &rt);
   if (!bb->target)
      return false;
   struct pipe_framebuffer_state fb = {
      .width = BENCH_TARGET_W, .height = BENCH_TARGET_H, .nr_cbufs = 1, .layers = 1,
   };
   fb.cbufs[0].texture = bb->target;
   fb.cbufs[0].format = rt.format;
   p->set_framebuffer_state(p, &fb);
   struct pipe_viewport_state vp = {
      .scale = {BENCH_TARGET_W / 2.0f, BENCH_TARGET_H / 2.0f, 0.5f},
      .translate = {BENCH_TARGET_W / 2.0f, BENCH_TARGET_H / 2.0f, 0.5f},
   };
   p->set_viewport_states(p, 0, 1, &vp);

   struct pipe_rasterizer_state rs = {.half_pixel_center = 1, .depth_clip_near = 1,
                                      .depth_clip_far = 1};
   struct pipe_depth_stencil_alpha_state dsa = {0};
   struct pipe_blend_state bl = {0};

   bl.rt[0].colormask = PIPE_MASK_RGBA;
   bb->rast = p->create_rasterizer_state(p, &rs);
   bb->dsa = p->create_depth_stencil_alpha_state(p, &dsa);
   bb->blend = p->create_blend_state(p, &bl);
   p->bind_rasterizer_state(p, bb->rast);
   p->bind_depth_stencil_alpha_state(p, bb->dsa);
   p->bind_blend_state(p, bb->blend);

   if (!make_shaders(bb))
      return false;

   /* pulsar: position and color interleaved; the mesh: position and
    * normal interleaved (glmark2's interleaved VBO) */
   const unsigned qstride = (BENCH_POS_DWORDS + BENCH_COLOR_DWORDS) * 4;
   const unsigned mstride = (BENCH_POS_DWORDS + BENCH_NORMAL_DWORDS) * 4;
   struct pipe_vertex_element ve[2] = {
      {.src_offset = 0, .src_format = PIPE_FORMAT_R32G32B32_FLOAT, .src_stride = qstride},
      {.src_offset = BENCH_POS_DWORDS * 4, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT,
       .src_stride = qstride},
   };
   struct pipe_vertex_element ven[2] = {
      {.src_offset = 0, .src_format = PIPE_FORMAT_R32G32B32_FLOAT, .src_stride = mstride},
      {.src_offset = BENCH_POS_DWORDS * 4, .src_format = PIPE_FORMAT_R32G32B32_FLOAT,
       .src_stride = mstride},
   };
   bb->velems = p->create_vertex_elements_state(p, 2, ve);
   bb->velems_normal = p->create_vertex_elements_state(p, 2, ven);

   /* the quads, then the mesh (separate buffers) */
   unsigned qbytes = BENCH_QUAD_VERTS * qstride, mbytes = mesh_verts * mstride;
   float *q = calloc(1, qbytes), *m = calloc(1, mbytes);
   uint16_t *ix = calloc(mesh_verts, sizeof(*ix));
   static const float quad[BENCH_QUAD_VERTS][2] = {{-1, -1}, {1, -1}, {1, 1},
                                                    {-1, -1}, {1, 1}, {-1, 1}};

   if (!q || !m || !ix)
      return false;
   for (unsigned v = 0; v < BENCH_QUAD_VERTS; v++) {
      float *o = q + v * (BENCH_POS_DWORDS + BENCH_COLOR_DWORDS);

      o[0] = quad[v][0] * 0.2f, o[1] = quad[v][1] * 0.2f, o[2] = 0.5f;
      o[3] = 1.0f, o[4] = v / 6.0f, o[5] = 0.5f, o[6] = 1.0f;
   }
   for (unsigned v = 0; v < mesh_verts; v++) {
      float *o = m + v * (BENCH_POS_DWORDS + BENCH_NORMAL_DWORDS);
      float a = v * 0.001f;

      o[0] = cosf(a) * 0.8f, o[1] = sinf(a * 3.0f) * 0.8f, o[2] = 0.5f;
      o[3] = cosf(a), o[4] = sinf(a), o[5] = 0.0f;
      /* the indexed mesh visits the same vertices in another order */
      ix[v] = (uint16_t)((v * 7u) % mesh_verts);
   }
   bb->qbuf = make_buffer(s, PIPE_BIND_VERTEX_BUFFER, q, qbytes);
   bb->vbuf = make_buffer(s, PIPE_BIND_VERTEX_BUFFER, m, mbytes);
   bb->ibuf = make_buffer(s, PIPE_BIND_INDEX_BUFFER, ix, mesh_verts * sizeof(*ix));
   free(q);
   free(m);
   free(ix);
   return bb->qbuf && bb->vbuf && bb->ibuf;
}

static void
upload_uniforms(struct bench *bb)
{
   /* the constant buffer's storage outlives the call, as the state tracker's
    * parameters do: the driver reads it at the draw */
   struct pipe_constant_buffer cb = {
      .buffer_size = sizeof(bb->mvp), .user_buffer = bb->mvp,
   };

   bb->pipe->set_constant_buffer(bb->pipe, MESA_SHADER_VERTEX, 0, &cb);
}

/* typical app values: a color whose green and blue channels are equal, and a time */
#define BENCH_APP_COLOR_R_BASE 0.3f
#define BENCH_APP_COLOR_G_BASE 0.6f
#define BENCH_APP_COLOR_STEP  0.0001f
#define BENCH_APP_TIME_BASE     0.05f
#define BENCH_APP_TIME_STEP     0.00005f
#define BENCH_APP_TX_BASE       0.8f
#define BENCH_APP_TX_STEP       0.0001f
#define BENCH_APP_TY_BASE       (-0.1f)
#define BENCH_APP_TY_STEP       0.0001f

static void
set_color_time(struct bench *bb, float r, float g, float b, float a, float t)
{
   bb->mvp[BENCH_UBO_COLOR_OFFSET + BENCH_COLOR_R] = r;
   bb->mvp[BENCH_UBO_COLOR_OFFSET + BENCH_COLOR_G] = g;
   bb->mvp[BENCH_UBO_COLOR_OFFSET + BENCH_COLOR_B] = b;
   bb->mvp[BENCH_UBO_COLOR_OFFSET + BENCH_COLOR_A] = a;
   bb->mvp[BENCH_UBO_TIME_OFFSET] = t;
   upload_uniforms(bb);
}

static void
set_app_color_time(struct bench *bb, unsigned n)
{
   float r = BENCH_APP_COLOR_R_BASE + BENCH_APP_COLOR_STEP * n;
   float g = BENCH_APP_COLOR_G_BASE + BENCH_APP_COLOR_STEP * n;
   float t = BENCH_APP_TIME_BASE + BENCH_APP_TIME_STEP * n;

   set_color_time(bb, r, g, g, 1.0f, t);
}

static void
set_matrix(struct bench *bb, float angle)
{
   rotation(angle, bb->mvp);
   upload_uniforms(bb);
}

/* a real affine rotation matrix: 0 and 1 entries, equal cosines, opposite sines, a
 * changing translation */
static void
set_real_matrix(struct bench *bb, unsigned n, float angle)
{
   float *m = bb->mvp;
   float c = cosf(angle), s = sinf(angle);
   float tx = BENCH_APP_TX_BASE + BENCH_APP_TX_STEP * n;
   float ty = BENCH_APP_TY_BASE - BENCH_APP_TY_STEP * n;

   m[BENCH_MAT4_C0 + BENCH_MAT4_ROW_X] = c;
   m[BENCH_MAT4_C0 + BENCH_MAT4_ROW_Y] = s;
   m[BENCH_MAT4_C0 + BENCH_MAT4_ROW_Z] = 0.0f;
   m[BENCH_MAT4_C0 + BENCH_MAT4_ROW_W] = 0.0f;
   m[BENCH_MAT4_C1 + BENCH_MAT4_ROW_X] = -s;
   m[BENCH_MAT4_C1 + BENCH_MAT4_ROW_Y] = c;
   m[BENCH_MAT4_C1 + BENCH_MAT4_ROW_Z] = 0.0f;
   m[BENCH_MAT4_C1 + BENCH_MAT4_ROW_W] = 0.0f;
   m[BENCH_MAT4_C2 + BENCH_MAT4_ROW_X] = 0.0f;
   m[BENCH_MAT4_C2 + BENCH_MAT4_ROW_Y] = 0.0f;
   m[BENCH_MAT4_C2 + BENCH_MAT4_ROW_Z] = 1.0f;
   m[BENCH_MAT4_C2 + BENCH_MAT4_ROW_W] = 0.0f;
   m[BENCH_MAT4_C3 + BENCH_MAT4_ROW_X] = tx;
   m[BENCH_MAT4_C3 + BENCH_MAT4_ROW_Y] = ty;
   m[BENCH_MAT4_C3 + BENCH_MAT4_ROW_Z] = 0.0f;
   m[BENCH_MAT4_C3 + BENCH_MAT4_ROW_W] = 1.0f;
}

/* the bits of the draw number that make each flapping entry equal to the one it copies */
#define BENCH_FLAP_ENTRIES 4u

/* set_real_matrix's matrix with four entries that equal another entry's value when a bit of n
 * is set, and are an ulp away from it when clear: 16 patterns of equal values, as a normal
 * matrix computed through an inverse has entries that are equal in some frames only */
static void
set_flap_matrix(struct bench *bb, unsigned n, float angle)
{
   static const struct {
      uint8_t to, from;
   } flap[BENCH_FLAP_ENTRIES] = {
      {BENCH_MAT4_C1 + BENCH_MAT4_ROW_Z, BENCH_MAT4_C0 + BENCH_MAT4_ROW_X},
      {BENCH_MAT4_C2 + BENCH_MAT4_ROW_X, BENCH_MAT4_C0 + BENCH_MAT4_ROW_Y},
      {BENCH_MAT4_C2 + BENCH_MAT4_ROW_Y, BENCH_MAT4_C1 + BENCH_MAT4_ROW_Y},
      {BENCH_MAT4_C0 + BENCH_MAT4_ROW_Z, BENCH_MAT4_C3 + BENCH_MAT4_ROW_X},
   };
   float *m = bb->mvp;

   set_real_matrix(bb, n, angle);
   for (unsigned i = 0; i < BENCH_FLAP_ENTRIES; i++) {
      float v = m[flap[i].from];

      m[flap[i].to] = n & BIT(i) ? v : nextafterf(v, 0.0f);
   }
}

/* a matrix of zeros and ones (a 90-degree swap); color and time animate it */
static void
set_mat01(struct bench *bb)
{
   static const float mat[BENCH_MAT4_DWORDS] = {
      0, 1, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1,
   };

   memcpy(bb->mvp, mat, sizeof(mat));
   upload_uniforms(bb);
}

/* the matrix of special values: signed zeros, ones, halves, the extremes of the exponent,
 * a denormal, two equal lanes, a value equal to another component; a different pattern each
 * call */
#define BENCH_SPECIAL_PATTERNS  6u
#define BENCH_SPECIAL_MIX_A     7u
#define BENCH_SPECIAL_MIX_B     5u
#define BENCH_F32_ZERO_BITS     0x00000000u
#define BENCH_F32_ONE_BITS      0x3f800000u
#define BENCH_F32_NEG_ONE_BITS  0xbf800000u
/* the patterns' positions: two lanes of the first pair, 1.0, 0.0, -1.0, two components */
#define BENCH_SPECIAL_EQUAL_LANE_A 0u
#define BENCH_SPECIAL_EQUAL_LANE_B 1u
#define BENCH_SPECIAL_ONE_AT       5u
#define BENCH_SPECIAL_ZERO_AT      10u
#define BENCH_SPECIAL_NEG_ONE_AT   15u
#define BENCH_SPECIAL_EQUAL_AT_A   4u
#define BENCH_SPECIAL_EQUAL_AT_B   8u

static void
set_special(struct bench *bb, unsigned n)
{
   static const uint32_t special[] = {
      0x00000000u, 0x80000000u, 0x3f800000u, 0xbf800000u, 0x3f000000u, 0xc0000000u,
      0x0d800000u, 0xf2000000u, 0x00000001u, 0x7f7fffffu, 0xff7fffffu, 0x40490fdbu,
   };
   uint32_t m[BENCH_MAT4_DWORDS];

   if (n % BENCH_SPECIAL_PATTERNS == 0) {
      for (unsigned k = 0; k < BENCH_MAT4_DWORDS; k++)
         m[k] = special[(n * BENCH_SPECIAL_MIX_A + k * BENCH_SPECIAL_MIX_B) %
                        ARRAY_SIZE(special)];
   } else {
      float base[BENCH_MAT4_DWORDS];

      rotation(0.0f, base);
      for (unsigned k = 0; k < BENCH_MAT4_DWORDS; k++)
         memcpy(&m[k], &base[k], sizeof(m[k]));
      switch (n % BENCH_SPECIAL_PATTERNS) {
      case 1:
         /* two lanes of one pair equal */
         m[BENCH_SPECIAL_EQUAL_LANE_A] = m[BENCH_SPECIAL_EQUAL_LANE_B];
         break;
      case 2:
         m[BENCH_SPECIAL_ONE_AT] = BENCH_F32_ONE_BITS;
         break;
      case 3:
         m[BENCH_SPECIAL_ZERO_AT] = BENCH_F32_ZERO_BITS;
         break;
      case 4:
         m[BENCH_SPECIAL_NEG_ONE_AT] = BENCH_F32_NEG_ONE_BITS;
         break;
      default:
         /* two components of different pairs equal */
         m[BENCH_SPECIAL_EQUAL_AT_B] = m[BENCH_SPECIAL_EQUAL_AT_A];
         break;
      }
   }
   memcpy(bb->mvp, m, sizeof(m));
   upload_uniforms(bb);
}

/* with bench_rec_inputs: each draw's vertex task inputs as the GPU would read them (its
 * indices, then each DMA's dwords into the vertex's registers), one hash a draw; a draw
 * whose reads leave the buffers counts in rec_bad */
static bool bench_rec_inputs;
static uint64_t *rec_in;
static unsigned rec_in_n, rec_in_cap, rec_bad;

static void
rec_inputs(struct bench *bb)
{
   struct sgx544_vertex_stream st[SGX544_TA_STREAMS_MAX];
   unsigned n, n_idx;
   uint32_t idx_va;
   uint64_t h = BENCH_INPUT_HASH_START;
   struct sgxws_ctx *hw = sgx_context(bb->pipe)->hw;

   if (!hw || !sgxws_544_last_fetch(hw, st, &n, &idx_va, &n_idx))
      return;
   const uint16_t *ix = fake_cpu(idx_va, n_idx * sizeof(uint16_t));

   if (!ix) {
      rec_bad++;
      return;
   }
   for (unsigned i = 0; i < n_idx; i++) {
      uint32_t regs[BENCH_INPUT_REGS_MAX] = {0};

      for (unsigned k = 0; k < n; k++) {
         const uint32_t *src = fake_cpu(st[k].va + (uint32_t)ix[i] * st[k].stride,
                                        st[k].dwords * sizeof(uint32_t));

         if (!src || st[k].reg + st[k].dwords > BENCH_INPUT_REGS_MAX) {
            rec_bad++;
            return;
         }
         memcpy(regs + st[k].reg, src, st[k].dwords * sizeof(uint32_t));
      }
      for (unsigned r = 0; r < BENCH_INPUT_REGS_MAX; r++)
         h = (h ^ regs[r]) * BENCH_INPUT_HASH_PRIME;
   }
   if (rec_in_n == rec_in_cap) {
      rec_in_cap = rec_in_cap ? rec_in_cap * 2 : BENCH_REC_FIRST_CAP;
      rec_in = realloc(rec_in, rec_in_cap * sizeof(*rec_in));
   }
   if (rec_in)
      rec_in[rec_in_n++] = h;
}

static void
draw(struct bench *bb, struct pipe_resource *vb, struct pipe_resource *ib, unsigned count)
{
   struct pipe_vertex_buffer vbs = {.buffer.resource = vb};
   struct pipe_draw_info info = {
      .mode = MESA_PRIM_TRIANGLES, .instance_count = 1, .max_index = ~0u,
      .index_size = ib ? 2 : 0,
   };
   struct pipe_draw_start_count_bias dr = {.start = 0, .count = count};

   struct sgxws_ctx *hw = sgx_context(bb->pipe)->hw;
   unsigned before = hw ? hw->draws : 0;

   if (ib)
      info.index.resource = ib;
   bb->pipe->set_vertex_buffers(bb->pipe, 1, &vbs);
   bb->pipe->draw_vbo(bb->pipe, &info, 0, NULL, &dr, 1);
   /* (the frame's count starts again when a frame past its rings is split) */
   hw = sgx_context(bb->pipe)->hw;
   if (hw && (hw->draws > before || (hw->draws && hw->draws < before)))
      bench_recorded++;
   if (bench_rec_inputs)
      rec_inputs(bb);
   if (bench_rec) {
      struct sgx_context *ctx = sgx_context(bb->pipe);

      if (rec_n + 2 > rec_cap) {
         rec_cap = rec_cap ? rec_cap * 2 : BENCH_REC_FIRST_CAP;
         rec_words = realloc(rec_words, rec_cap * sizeof(*rec_words));
      }
      if (rec_words) {
         rec_words[rec_n++] = ctx->vs->prog.code_fprint;
         rec_words[rec_n++] = ctx->fs->prog.code_fprint;
      }
   }
}

/* one frame of a scene: its draws, then the flush that submits them */
static unsigned
frame(struct bench *bb, enum bench_scene sc, unsigned f)
{
   struct pipe_context *p = bb->pipe;
   union pipe_color_union clear = {.f = {0, 0, 0, 1}};
   unsigned draws = 0;

   p->clear(p, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0, NULL, &clear, 0, 0);
   switch (sc) {
   case BENCH_PULSAR:
      p->bind_vs_state(p, bb->vs);
      p->bind_vertex_elements_state(p, bb->velems);
      for (unsigned i = 0; i < BENCH_PULSAR_QUADS; i++) {
         unsigned n = f * BENCH_PULSAR_QUADS + i;

         set_matrix(bb, f * BENCH_ANGLE_STEP + i);
         set_app_color_time(bb, n);
         draw(bb, bb->qbuf, NULL, BENCH_QUAD_VERTS);
         draws++;
      }
      break;
   case BENCH_VALUES:
      p->bind_vs_state(p, bb->vs);
      p->bind_vertex_elements_state(p, bb->velems);
      for (unsigned i = 0; i < BENCH_PULSAR_QUADS; i++) {
         unsigned n = f * BENCH_PULSAR_QUADS + i;

         set_special(bb, n);
         set_app_color_time(bb, n);
         draw(bb, bb->qbuf, NULL, BENCH_QUAD_VERTS);
         draws++;
      }
      break;
   case BENCH_REAL:
      p->bind_vs_state(p, bb->vs);
      p->bind_vertex_elements_state(p, bb->velems);
      for (unsigned i = 0; i < BENCH_PULSAR_QUADS; i++) {
         unsigned n = f * BENCH_PULSAR_QUADS + i;

         set_real_matrix(bb, n, n * BENCH_ANGLE_STEP);
         set_app_color_time(bb, n);
         draw(bb, bb->qbuf, NULL, BENCH_QUAD_VERTS);
         draws++;
      }
      break;
   case BENCH_FLAP:
      p->bind_vs_state(p, bb->vs);
      p->bind_vertex_elements_state(p, bb->velems);
      for (unsigned i = 0; i < BENCH_PULSAR_QUADS; i++) {
         unsigned n = f * BENCH_PULSAR_QUADS + i;

         set_flap_matrix(bb, n, n * BENCH_ANGLE_STEP);
         set_app_color_time(bb, n);
         draw(bb, bb->qbuf, NULL, BENCH_QUAD_VERTS);
         draws++;
      }
      break;
   case BENCH_MAT01:
      p->bind_vs_state(p, bb->vs);
      p->bind_vertex_elements_state(p, bb->velems);
      for (unsigned i = 0; i < BENCH_PULSAR_QUADS; i++) {
         unsigned n = f * BENCH_PULSAR_QUADS + i;

         set_mat01(bb);
         set_app_color_time(bb, n);
         draw(bb, bb->qbuf, NULL, BENCH_QUAD_VERTS);
         draws++;
      }
      break;
   case BENCH_BUILD:
   case BENCH_STATIC:
   case BENCH_SHADING:
      p->bind_vs_state(p, bb->vs_normal);
      p->bind_vertex_elements_state(p, bb->velems_normal);
      set_matrix(bb, sc == BENCH_STATIC ? 0.0f : f * BENCH_ANGLE_STEP);
      set_app_color_time(bb, sc == BENCH_STATIC ? 0 : f);
      draw(bb, bb->vbuf, sc == BENCH_SHADING ? bb->ibuf : NULL, bb->mesh_verts / 3 * 3);
      draws++;
      break;
   default:
      break;
   }
   p->flush(p, NULL, 0);
   return draws;
}

/* SGX_DEBUG=specpatch against compiling: the same draws, the same programs' words (their
 * content hashes, draw by draw), and the patch path taken.  specpatchcheck compiles every
 * patched program again for its values and reports if the words differ.  The value scenes
 * cover typical app uniforms: changing rotation matrices, matrices of zeros and ones, equal
 * color channels and time uniforms; steady-state animated scenes patch nearly every draw.
 * With dyn (moving values in a class of their own, the default), a moving value at a special
 * constant is patched into a program that does not fold it, so the words are not compared with
 * the compiles': specpatchcheck compares each patched program whose moving values are none of
 * them special, and the scenes must compile no more than without dyn (*compiles_nodyn, which a
 * run without dyn sets).  0 or the failures. */
enum spec_check_scene {
   SPEC_CHECK_PULSAR,
   SPEC_CHECK_BUILD,
   SPEC_CHECK_VALUES,
   SPEC_CHECK_REAL,
   SPEC_CHECK_MAT01,
   SPEC_CHECK_FLAP,
   SPEC_CHECK_SCENES,
};

static int
check_spec_patch(struct bench *bb, bool dyn, unsigned *compiles_nodyn)
{
   static const enum bench_scene scenes[SPEC_CHECK_SCENES] = {
      BENCH_PULSAR, BENCH_BUILD, BENCH_VALUES, BENCH_REAL, BENCH_MAT01, BENCH_FLAP,
   };
   uint64_t *runs[2] = {NULL, NULL};
   unsigned n[2] = {0, 0}, patches = 0, compiles = 0;
   unsigned scene_draws[SPEC_CHECK_SCENES] = {0};
   unsigned scene_patches[SPEC_CHECK_SCENES] = {0}, scene_compiles[SPEC_CHECK_SCENES] = {0};
   unsigned scene_probes[SPEC_CHECK_SCENES] = {0};
   unsigned check_fails = 0;
   int fails = 0;

   for (unsigned mode = dyn ? 1 : 0; mode < 2; mode++) {
      struct sgx_context *ctx = sgx_context(bb->pipe);

      /* mode 0 compiles every value set (nospecpatch), mode 1 patches and checks them */
      if (mode)
         sgx_drv_debug2 = (sgx_drv_debug2 & ~SGX_DEBUG2_NO_SPEC_PATCH) | SGX_DEBUG2_SPEC_PATCH_CHECK;
      else
         sgx_drv_debug2 = (sgx_drv_debug2 & ~SGX_DEBUG2_SPEC_PATCH_CHECK) | SGX_DEBUG2_NO_SPEC_PATCH;
      if (dyn)
         sgx_drv_debug2 &= ~SGX_DEBUG2_NO_SPEC_DYN;
      else
         sgx_drv_debug2 |= SGX_DEBUG2_NO_SPEC_DYN;
      if (!make_shaders(bb))
         return 1;
      ctx->stats.spec_patches = 0;
      ctx->stats.spec_compiles = 0;
      ctx->stats.spec_probes = 0;
      ctx->stats.spec_check_fails = 0;
      rec_n = 0;
      bench_rec = true;
      for (unsigned i = 0; i < ARRAY_SIZE(scenes); i++) {
         unsigned p0 = ctx->stats.spec_patches, c0 = ctx->stats.spec_compiles;
         unsigned r0 = ctx->stats.spec_probes, d = 0;

         for (unsigned f = 0; f < BENCH_CHECK_FRAMES; f++)
            d += frame(bb, scenes[i], f);
         if (mode) {
            scene_draws[i] = d;
            scene_patches[i] = ctx->stats.spec_patches - p0;
            scene_compiles[i] = ctx->stats.spec_compiles - c0;
            scene_probes[i] = ctx->stats.spec_probes - r0;
         }
      }
      bench_rec = false;
      runs[mode] = malloc(MAX2(rec_n, 1) * sizeof(*rec_words));
      if (!runs[mode] || !rec_words)
         return 1;
      memcpy(runs[mode], rec_words, rec_n * sizeof(*rec_words));
      n[mode] = rec_n;
      if (mode) {
         patches = ctx->stats.spec_patches;
         compiles = ctx->stats.spec_compiles;
         check_fails = ctx->stats.spec_check_fails;
      }
   }
   sgx_drv_debug2 &= ~(SGX_DEBUG2_NO_SPEC_PATCH | SGX_DEBUG2_SPEC_PATCH_CHECK | SGX_DEBUG2_NO_SPEC_DYN);
   if (!dyn && (n[0] != n[1] || memcmp(runs[0], runs[1], n[0] * sizeof(*runs[0])))) {
      for (unsigned i = 0; i < MIN2(n[0], n[1]); i++)
         if (runs[0][i] != runs[1][i]) {
            fprintf(stderr, "sgx_drawbench: specpatch: draw %u's %s program differs from its "
                            "compile (%016" PRIx64 " against %016" PRIx64 ")\n",
                    i / 2, i % 2 ? "pixel" : "vertex", runs[1][i], runs[0][i]);
            break;
         }
      fails++;
   }
   if (check_fails) {
      fprintf(stderr, "sgx_drawbench: specpatchcheck: %u patched programs differed from a "
                      "fresh compile\n", check_fails);
      fails++;
   }
   if (!patches) {
      fprintf(stderr, "sgx_drawbench: specpatch: no program was patched\n");
      fails++;
   }
   for (unsigned i = 0; i < SPEC_CHECK_SCENES; i++)
      printf("specpatch %-8s: %4u draws, %4u patched, %3u compiled, %3u probes\n",
             scene_names[scenes[i]], scene_draws[i], scene_patches[i], scene_compiles[i],
             scene_probes[i]);
   /* steady-state animated scenes: nearly every draw patched */
   static const unsigned animated[] = {SPEC_CHECK_PULSAR, SPEC_CHECK_BUILD, SPEC_CHECK_REAL,
                                       SPEC_CHECK_MAT01, SPEC_CHECK_FLAP};
   for (unsigned j = 0; j < ARRAY_SIZE(animated); j++) {
      unsigned i = animated[j];

      if (scene_patches[i] + 6u < scene_draws[i]) {
         fprintf(stderr, "sgx_drawbench: specpatch: %s patched %u of %u draws\n",
                 scene_names[scenes[i]], scene_patches[i], scene_draws[i]);
         fails++;
      }
   }
   if (dyn && compiles > *compiles_nodyn) {
      fprintf(stderr, "sgx_drawbench: specpatch: %u compiles with moving values in a class of "
                      "their own, %u without\n", compiles, *compiles_nodyn);
      fails++;
   }
   if (!dyn)
      *compiles_nodyn = compiles;
   if (dyn)
      printf("specpatch dyn: %u draws, %u patched, %u compiled (%u without), %u check "
             "failures\n", n[1] / 2, patches, compiles, *compiles_nodyn, check_fails);
   else
   printf("specpatch: %u draws' programs the same as compiled, %u patched, %u compiled, %u "
          "check failures\n", n[0] / 2, patches, compiles, check_fails);
   free(runs[0]);
   free(runs[1]);
   return fails;
}

/* ---- a discarding pixel program under specpatch ---- */

/* the discarding program's uniform, a vec4 tint: Color * tint, discarded where Color.x <
 * tint.w; its values move each draw (generic positive values, tint.w about a half) */
#define BENCH_DISC_TINT_SLOT    0u
#define BENCH_DISC_UBO_DWORDS   BENCH_VEC4_DWORDS
#define BENCH_DISC_TINT_R_BASE  0.7f
#define BENCH_DISC_TINT_G_BASE  0.35f
#define BENCH_DISC_TINT_W_BASE  0.45f
#define BENCH_DISC_TINT_STEP    0.0001f
/* word 0 of a discarding program: phas.i #phase1, #temps4 [wait=1] (usse2-isa.md
 * "discard"); its high word without the temporaries, and the target's field */
#define BENCH_PHAS_HI_TEMPS_MASK 0x000000ffu
#define BENCH_PHAS_HI_PHASE0     0xfa440100u
#define BENCH_PHAS_LO_PC_MASK    0x0003ffffu

static nir_shader *
make_discard_fs(void)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                  sgx_get_nir_options(false), "bench_disc_fs");
   nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "Color");
   nir_variable *out =
      nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "gl_FragColor");
   nir_def *tint, *c;

   in->data.location = VARYING_SLOT_VAR0;
   in->data.interpolation = INTERP_MODE_SMOOTH;
   out->data.location = FRAG_RESULT_COLOR;
   tint = nir_load_uniform(&b, BENCH_VEC4_DWORDS, 32, nir_imm_int(&b, 0),
                           .base = BENCH_DISC_TINT_SLOT, .range = 1,
                           .dest_type = nir_type_float32);
   b.shader->num_uniforms = BENCH_DISC_UBO_DWORDS;
   c = nir_load_var(&b, in);
   nir_discard_if(&b, nir_flt(&b, nir_channel(&b, c, 0), nir_channel(&b, tint, 3)));
   nir_store_var(&b, out, nir_fmul(&b, c, tint), 0xf);
   nir_shader_gather_info(b.shader, nir_shader_get_entrypoint(b.shader));
   return b.shader;
}

/* the bound pixel program's word 0 names its phase 1 from the start of its code base window,
 * wherever it was uploaded (sgxws_upload_usse2): 0 or 1 failure */
static int
check_phase_pointer(struct bench *bb, unsigned draw)
{
   struct sgx_context *ctx = sgx_context(bb->pipe);
   const struct sgx_pipe_shader *fs = ctx->fs;
   const uint32_t *w = fs ? fake_cpu(fs->prog.code, 2 * sizeof(uint32_t)) : NULL;
   uint32_t window = 1u << fake.base.usse_window_log2, want;

   if (!w || !fs->discards544 || !fs->phase1_544) {
      fprintf(stderr, "sgx_drawbench: discard: draw %u's pixel program is not the two-phase "
                      "one\n", draw);
      return 1;
   }
   want = ((fs->prog.code - fake.base.heap_base[SGX_HEAP_PIXSHADER]) & (window - 1)) / 8 +
          fs->phase1_544;
   if ((w[1] & ~BENCH_PHAS_HI_TEMPS_MASK) != BENCH_PHAS_HI_PHASE0 ||
       (w[0] & BENCH_PHAS_LO_PC_MASK) != want || (w[0] & ~BENCH_PHAS_LO_PC_MASK)) {
      fprintf(stderr, "sgx_drawbench: discard: draw %u's word 0 is %08x %08x, its phase 1 at "
                      "pc %u\n", draw, w[0], w[1], want);
      return 1;
   }
   return 0;
}

/* a discarding pixel program whose uniform changes every draw: compiled (nospecpatch) and
 * patched (specpatchcheck), the same programs draw by draw, its phas.i word relocated to
 * wherever each was uploaded.  0 or the failures. */
static int
check_discard_patch(struct bench *bb)
{
   struct pipe_context *p = bb->pipe;
   struct pipe_shader_state fss = {.type = PIPE_SHADER_IR_NIR};
   uint64_t *runs[2] = {NULL, NULL};
   unsigned n[2] = {0, 0}, patches = 0, check_fails = 0;
   float tint[BENCH_DISC_UBO_DWORDS];
   struct pipe_constant_buffer cb = {.buffer_size = sizeof(tint), .user_buffer = tint};
   int fails = 0;

   /* the discard is off by default on the SGX544 (sgx_program.c) */
   setenv("SGX_DISCARD", "1", 1);
   sgx_usse2_env_reset();
   for (unsigned mode = 0; mode < 2; mode++) {
      struct sgx_context *ctx = sgx_context(p);
      void *fs;

      /* (moving values at special constants are patched unfolded: SGX_DEBUG=nospecdyn for the
       * words to match the compiles') */
      sgx_drv_debug2 |= SGX_DEBUG2_NO_SPEC_DYN;
      if (mode)
         sgx_drv_debug2 = (sgx_drv_debug2 & ~SGX_DEBUG2_NO_SPEC_PATCH) | SGX_DEBUG2_SPEC_PATCH_CHECK;
      else
         sgx_drv_debug2 = (sgx_drv_debug2 & ~SGX_DEBUG2_SPEC_PATCH_CHECK) | SGX_DEBUG2_NO_SPEC_PATCH;
      fss.ir.nir = make_discard_fs();
      if (!(fs = p->create_fs_state(p, &fss)))
         return 1;
      p->bind_fs_state(p, fs);
      p->bind_vs_state(p, bb->vs);
      p->bind_vertex_elements_state(p, bb->velems);
      ctx->stats.spec_patches = 0;
      ctx->stats.spec_check_fails = 0;
      rec_n = 0;
      bench_rec = true;
      for (unsigned f = 0; f < BENCH_CHECK_FRAMES; f++) {
         union pipe_color_union clear = {.f = {0, 0, 0, 1}};

         p->clear(p, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0, NULL, &clear, 0, 0);
         for (unsigned i = 0; i < BENCH_PULSAR_QUADS; i++) {
            unsigned k = f * BENCH_PULSAR_QUADS + i;

            set_real_matrix(bb, k, k * BENCH_ANGLE_STEP);
            set_app_color_time(bb, k);
            tint[BENCH_COLOR_R] = BENCH_DISC_TINT_R_BASE + BENCH_DISC_TINT_STEP * k;
            tint[BENCH_COLOR_G] = BENCH_DISC_TINT_G_BASE + BENCH_DISC_TINT_STEP * k;
            tint[BENCH_COLOR_B] = BENCH_DISC_TINT_G_BASE - BENCH_DISC_TINT_STEP * k;
            tint[BENCH_COLOR_A] = BENCH_DISC_TINT_W_BASE + BENCH_DISC_TINT_STEP * k;
            p->set_constant_buffer(p, MESA_SHADER_FRAGMENT, 0, &cb);
            draw(bb, bb->qbuf, NULL, BENCH_QUAD_VERTS);
            fails += check_phase_pointer(bb, k);
         }
         p->flush(p, NULL, 0);
      }
      bench_rec = false;
      runs[mode] = malloc(MAX2(rec_n, 1) * sizeof(*rec_words));
      if (!runs[mode] || !rec_words)
         return 1;
      memcpy(runs[mode], rec_words, rec_n * sizeof(*rec_words));
      n[mode] = rec_n;
      if (mode) {
         patches = ctx->stats.spec_patches;
         check_fails = ctx->stats.spec_check_fails;
      }
      p->bind_fs_state(p, bb->fs);
      p->delete_fs_state(p, fs);
   }
   sgx_drv_debug2 &= ~(SGX_DEBUG2_NO_SPEC_PATCH | SGX_DEBUG2_SPEC_PATCH_CHECK | SGX_DEBUG2_NO_SPEC_DYN);
   p->set_constant_buffer(p, MESA_SHADER_FRAGMENT, 0, NULL);
   unsetenv("SGX_DISCARD");
   sgx_usse2_env_reset();
   if (n[0] != n[1] || memcmp(runs[0], runs[1], n[0] * sizeof(*runs[0]))) {
      fprintf(stderr, "sgx_drawbench: discard: the patched programs differ from the compiled "
                      "ones\n");
      fails++;
   }
   if (check_fails) {
      fprintf(stderr, "sgx_drawbench: discard: specpatchcheck: %u patched programs differed "
                      "from a fresh compile\n", check_fails);
      fails++;
   }
   if (!patches) {
      fprintf(stderr, "sgx_drawbench: discard: no program was patched\n");
      fails++;
   }
   printf("discard: %u draws' programs the same as compiled, %u patched, %u check failures\n",
          n[0] / 2, patches, check_fails);
   free(runs[0]);
   free(runs[1]);
   return fails;
}

/* the scenes' vertex program with a point size, which st adds to every GL program */
static nir_shader *
make_point_vs(void)
{
   nir_shader *nir = make_vs(false);
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_at(nir_after_impl(impl));
   nir_variable *size = nir_variable_create(nir, nir_var_shader_out, glsl_float_type(), "gl_PointSize");

   size->data.location = VARYING_SLOT_PSIZ;
   nir_store_var(&b, size, nir_imm_float(&b, 1.0f), 0x1);
   nir_shader_gather_info(nir, impl);
   return nir;
}

/* glPolygonMode: two triangles in the line and point modes reach the winsys as a draw of lines
 * and of points, and filled as one of triangles (sgx_draw544.c draw_unfilled). 0 or the failures. */
static int
check_polygon_mode(struct bench *bb)
{
   static const struct {
      unsigned fill;
      int prim;
   } t[] = {
      {PIPE_POLYGON_MODE_LINE, SGXWS_LINES},
      {PIPE_POLYGON_MODE_POINT, SGXWS_POINTS},
      {PIPE_POLYGON_MODE_FILL, SGXWS_TRIANGLES},
   };
   struct pipe_shader_state vss = {.type = PIPE_SHADER_IR_NIR, .ir.nir = make_point_vs()};
   struct pipe_context *p = bb->pipe;
   int fails = 0;

   set_real_matrix(bb, 0, BENCH_ANGLE_STEP);
   void *vs = p->create_vs_state(p, &vss);

   p->bind_vs_state(p, vs);
   p->bind_vertex_elements_state(p, bb->velems);
   for (unsigned i = 0; i < ARRAY_SIZE(t); i++) {
      struct pipe_rasterizer_state rs = {
         .half_pixel_center = 1, .depth_clip_near = 1, .depth_clip_far = 1,
         .fill_front = t[i].fill, .fill_back = t[i].fill, .line_width = 1.0f, .point_size = 1.0f,
      };
      void *rast = p->create_rasterizer_state(p, &rs);
      unsigned before = bench_recorded;

      p->bind_rasterizer_state(p, rast);
      draw(bb, bb->qbuf, NULL, BENCH_QUAD_VERTS);
      if (bench_recorded != before + 1 || (int)sgx_context(p)->prim544 != t[i].prim) {
         fprintf(stderr, "sgx_drawbench: polygon mode %u: %u draws recorded, of primitive %d\n",
                 t[i].fill, bench_recorded - before, (int)sgx_context(p)->prim544);
         fails++;
      }
      p->flush(p, NULL, 0);
      p->bind_rasterizer_state(p, bb->rast);
      p->delete_rasterizer_state(p, rast);
   }
   p->bind_vs_state(p, bb->vs);
   p->delete_vs_state(p, vs);
   printf("polygon mode: %d failures\n", fails);
   return fails;
}

/* the color is texture unit 0 at the color input's x and y */
static nir_shader *
make_texture_dim_fs(enum glsl_sampler_dim dim, unsigned coords)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                  sgx_get_nir_options(false), "bench_texture_fs");
   nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "Coord");
   nir_variable *out =
      nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "gl_FragColor");

   in->data.location = VARYING_SLOT_VAR0;
   in->data.interpolation = INTERP_MODE_SMOOTH;
   out->data.location = FRAG_RESULT_COLOR;
   nir_store_var(&b, out, nir_tex(&b, nir_trim_vector(&b, nir_load_var(&b, in), coords),
                                 .dim = dim,
                                 .dest_type = nir_type_float32), 0xf);
   nir_shader_gather_info(b.shader, nir_shader_get_entrypoint(b.shader));
   BITSET_SET(b.shader->info.textures_used, 0);
   BITSET_SET(b.shader->info.samplers_used, 0);
   return b.shader;
}

static nir_shader *
make_texture_fs(void)
{
   return make_texture_dim_fs(GLSL_SAMPLER_DIM_2D, 2);
}

/* the sum of units textures, each at its own scale of the color input */
static nir_shader *
make_texture_sum_fs(enum glsl_sampler_dim dim, unsigned coords, bool array, unsigned units)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                  sgx_get_nir_options(false), "bench_texture_sum_fs");
   nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "Coord");
   nir_variable *out =
      nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "gl_FragColor");
   nir_def *sum = nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 0.0f);

   in->data.location = VARYING_SLOT_VAR0;
   in->data.interpolation = INTERP_MODE_SMOOTH;
   out->data.location = FRAG_RESULT_COLOR;
   nir_def *at = nir_trim_vector(&b, nir_load_var(&b, in), coords);

   for (unsigned u = 0; u < units; u++) {
      sum = nir_fadd(&b, sum,
                     nir_tex(&b, nir_fmul_imm(&b, at, 1.0f + u), .texture_index = u, .sampler_index = u, .dim = dim,
                             .is_array = array, .dest_type = nir_type_float32));
      BITSET_SET(b.shader->info.textures_used, u);
      BITSET_SET(b.shader->info.samplers_used, u);
   }
   nir_store_var(&b, out, sum, 0xf);
   nir_shader_gather_info(b.shader, nir_shader_get_entrypoint(b.shader));
   return b.shader;
}

#define BENCH_TEXTURE_SIZE 16u
#define BENCH_TEXTURE_LAST_LEVEL 4u /* of BENCH_TEXTURE_SIZE */
#define BENCH_TEXTURE_UNITS 16u
#define BENCH_CUBE_FACES 6u

/* -t: the CPU time of the first draw with units textures of a kind; 0 or the failures */
static int
bench_texture_compile(struct bench *bb, const char *kind, unsigned units)
{
   static const struct {
      const char *name;
      enum pipe_texture_target target;
      enum glsl_sampler_dim dim;
      unsigned coords, depth, layers;
      bool array;
   } kinds[] = {
      {"2d", PIPE_TEXTURE_2D, GLSL_SAMPLER_DIM_2D, 2, 1, 1, false},
      {"2darray", PIPE_TEXTURE_2D_ARRAY, GLSL_SAMPLER_DIM_2D, 3, 1, 4, true},
      {"cube", PIPE_TEXTURE_CUBE, GLSL_SAMPLER_DIM_CUBE, 3, 1, BENCH_CUBE_FACES, false},
      {"3d", PIPE_TEXTURE_3D, GLSL_SAMPLER_DIM_3D, 3, BENCH_TEXTURE_SIZE, 1, false},
   };
   struct pipe_context *p = bb->pipe;
   struct pipe_sampler_view *views[BENCH_TEXTURE_UNITS];
   void *samplers[BENCH_TEXTURE_UNITS];
   struct pipe_sampler_state ss = {
      .wrap_s = PIPE_TEX_WRAP_REPEAT, .wrap_t = PIPE_TEX_WRAP_REPEAT, .wrap_r = PIPE_TEX_WRAP_REPEAT,
      .min_img_filter = PIPE_TEX_FILTER_LINEAR, .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
      .min_mip_filter = PIPE_TEX_MIPFILTER_LINEAR, .max_lod = PIPE_MAX_TEXTURE_LEVELS,
      .seamless_cube_map = true,
   };
   unsigned k = 0;

   while (k < ARRAY_SIZE(kinds) && strcmp(kind, kinds[k].name))
      k++;
   if (k == ARRAY_SIZE(kinds) || !units || units > BENCH_TEXTURE_UNITS) {
      fprintf(stderr, "sgx_drawbench: no texture kind %s, or not 1 to %u units\n", kind, BENCH_TEXTURE_UNITS);
      return 1;
   }
   for (unsigned u = 0; u < units; u++) {
      struct pipe_resource tt = {
         .target = kinds[k].target, .format = PIPE_FORMAT_R8G8B8A8_UNORM, .bind = PIPE_BIND_SAMPLER_VIEW,
         .width0 = BENCH_TEXTURE_SIZE, .height0 = BENCH_TEXTURE_SIZE, .depth0 = kinds[k].depth,
         .array_size = kinds[k].layers, .last_level = BENCH_TEXTURE_LAST_LEVEL,
      };
      struct pipe_resource *tex = bb->screen->resource_create(bb->screen, &tt);
      struct pipe_sampler_view vt = {
         .target = tt.target, .format = tt.format, .swizzle_r = PIPE_SWIZZLE_X, .swizzle_g = PIPE_SWIZZLE_Y,
         .swizzle_b = PIPE_SWIZZLE_Z, .swizzle_a = PIPE_SWIZZLE_W, .u.tex.last_level = tt.last_level,
         .u.tex.last_layer = kinds[k].layers - 1,
      };

      views[u] = tex ? p->create_sampler_view(p, tex, &vt) : NULL;
      samplers[u] = p->create_sampler_state(p, &ss);
      if (!views[u])
         return 1;
   }
   const unsigned before = bench_recorded;
   struct pipe_shader_state fss = {
      .type = PIPE_SHADER_IR_NIR,
      .ir.nir = make_texture_sum_fs(kinds[k].dim, kinds[k].coords, kinds[k].array, units),
   };
   const double t0 = cpu_ns();
   void *fs = p->create_fs_state(p, &fss);
   const double t1 = cpu_ns();

   set_real_matrix(bb, 0, BENCH_ANGLE_STEP);
   p->bind_vs_state(p, bb->vs);
   p->bind_vertex_elements_state(p, bb->velems);
   p->bind_fs_state(p, fs);
   p->set_sampler_views(p, MESA_SHADER_FRAGMENT, 0, units, 0, views);
   p->bind_sampler_states(p, MESA_SHADER_FRAGMENT, 0, units, samplers);
   draw(bb, bb->qbuf, NULL, BENCH_QUAD_VERTS);
   printf("%s x%u: create %.1f ms, first draw %.1f ms, recorded %u\n", kind, units,
          (t1 - t0) / BENCH_NS_PER_US / BENCH_US_PER_MS, (cpu_ns() - t1) / BENCH_NS_PER_US / BENCH_US_PER_MS,
          bench_recorded - before);
   return bench_recorded != before + 1;
}

/* CLAMP_TO_BORDER: the pixel program follows the wrap, the border color and the filter, every
 * draw is recorded, and a state drawn again gets its program again (sgx_program.c sgx544_border).
 * 0 or the failures. */
static int
check_border(struct bench *bb)
{
   static const struct {
      unsigned wrap, filter;
      float green;
      int same_as; /* an earlier draw with the same state, or -1 */
   } t[] = {
      {PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_FILTER_LINEAR, 1.0f, -1},
      {PIPE_TEX_WRAP_CLAMP_TO_BORDER, PIPE_TEX_FILTER_LINEAR, 1.0f, -1},
      {PIPE_TEX_WRAP_CLAMP_TO_BORDER, PIPE_TEX_FILTER_LINEAR, 0.25f, -1},
      {PIPE_TEX_WRAP_CLAMP_TO_BORDER, PIPE_TEX_FILTER_NEAREST, 0.25f, -1},
      {PIPE_TEX_WRAP_CLAMP_TO_BORDER, PIPE_TEX_FILTER_LINEAR, 1.0f, 1},
      {PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_FILTER_LINEAR, 1.0f, 0},
   };
   struct pipe_context *p = bb->pipe;
   struct pipe_resource tt = {
      .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_R8G8B8A8_UNORM,
      .bind = PIPE_BIND_SAMPLER_VIEW, .width0 = BENCH_TEXTURE_SIZE, .height0 = BENCH_TEXTURE_SIZE,
      .depth0 = 1, .array_size = 1,
   };
   struct pipe_shader_state fss = {.type = PIPE_SHADER_IR_NIR, .ir.nir = make_texture_fs()};
   struct pipe_resource *tex = bb->screen->resource_create(bb->screen, &tt);
   void *fs = p->create_fs_state(p, &fss);
   struct pipe_sampler_view vt = {
      .target = PIPE_TEXTURE_2D, .format = tt.format, .swizzle_r = PIPE_SWIZZLE_X,
      .swizzle_g = PIPE_SWIZZLE_Y, .swizzle_b = PIPE_SWIZZLE_Z, .swizzle_a = PIPE_SWIZZLE_W,
   };
   struct pipe_sampler_view *view = tex ? p->create_sampler_view(p, tex, &vt) : NULL;
   uint64_t prog[ARRAY_SIZE(t)] = {0};
   int fails = 0;

   if (!fs || !view) {
      fprintf(stderr, "sgx_drawbench: border: no texture or program\n");
      return 1;
   }
   set_real_matrix(bb, 0, BENCH_ANGLE_STEP);
   p->bind_vs_state(p, bb->vs);
   p->bind_vertex_elements_state(p, bb->velems);
   p->bind_fs_state(p, fs);
   p->set_sampler_views(p, MESA_SHADER_FRAGMENT, 0, 1, 0, &view);
   for (unsigned i = 0; i < ARRAY_SIZE(t); i++) {
      struct pipe_sampler_state ss = {
         .wrap_s = t[i].wrap, .wrap_t = t[i].wrap, .wrap_r = t[i].wrap,
         .min_img_filter = t[i].filter, .mag_img_filter = t[i].filter,
         .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
         .border_color.f = {0.0f, t[i].green, 0.0f, 1.0f},
      };
      void *sampler = p->create_sampler_state(p, &ss);
      unsigned before = bench_recorded;

      p->bind_sampler_states(p, MESA_SHADER_FRAGMENT, 0, 1, &sampler);
      draw(bb, bb->qbuf, NULL, BENCH_QUAD_VERTS);
      /* (the draw's variant of the program, already made: the bound one is the base) */
      const struct sgx_pipe_shader *v =
         sgx_usse2_specialize_fs(sgx_context(p), sgx_context(p)->fs);

      prog[i] = v ? v->prog.code_fprint : 0;
      if (bench_recorded != before + 1) {
         fprintf(stderr, "sgx_drawbench: border: draw %u was not recorded\n", i);
         fails++;
      }
      for (int j = 0; j < (int)i; j++) {
         if ((prog[j] == prog[i]) != (j == t[i].same_as)) {
            fprintf(stderr, "sgx_drawbench: border: draws %d and %u have %s program\n", j, i,
                    prog[j] == prog[i] ? "the same" : "another");
            fails++;
         }
      }
      p->flush(p, NULL, 0);
      void *none = NULL;

      p->bind_sampler_states(p, MESA_SHADER_FRAGMENT, 0, 1, &none);
      p->delete_sampler_state(p, sampler);
   }
   p->set_sampler_views(p, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL);
   p->bind_fs_state(p, bb->fs);
   p->delete_fs_state(p, fs);
   p->sampler_view_release ? p->sampler_view_release(p, view) : (void)0;
   pipe_resource_reference(&tex, NULL);
   printf("border: %d failures\n", fails);
   return fails;
}

#define BENCH_ZS_W       64u
#define BENCH_ZS_H       40u /* padded to 64 rows on the SGX544, 48 on the SGX545 */
#define BENCH_ZS_ROWS    64u
#define BENCH_ZS_STENCIL 0x5au
#define BENCH_ZS_HALF    0.5f
#define BENCH_ZS_QUARTER 0.25f
#define BENCH_ZS_TOL     1e-6f

/* a depth/stencil buffer's CPU copy and the buffer its renders load and store (sgx_resource.c
 * zls_write, zls_read): the stencil plane follows a depth plane padded to 32 rows, a stored depth
 * comes back, and a depth texture's sampled copy is made again from it. 0 or the failures. */
static int
check_stored_depth(struct bench *bb)
{
   struct pipe_context *p = bb->pipe;
   struct pipe_resource zt = {
      .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_Z24_UNORM_S8_UINT,
      .bind = PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW,
      .width0 = BENCH_ZS_W, .height0 = BENCH_ZS_H, .depth0 = 1, .array_size = 1,
   };
   struct pipe_resource *zs = bb->screen->resource_create(bb->screen, &zt);
   struct sgx_resource *res = zs ? sgx_resource(zs) : NULL;
   const unsigned plane = BENCH_ZS_W * BENCH_ZS_ROWS;
   const float far = BENCH_ZS_HALF;
   const uint8_t sten = BENCH_ZS_STENCIL;
   struct pipe_transfer *t = NULL;
   struct pipe_box box;
   unsigned n_st = 0, n_back = 0;
   int fails = 0;

   if (!res) {
      fprintf(stderr, "sgx_drawbench: stored depth: no buffer\n");
      return 1;
   }
   u_box_2d(0, 0, BENCH_ZS_W, BENCH_ZS_H, &box);
   uint8_t *m = p->texture_map(p, zs, 0, PIPE_MAP_WRITE, &box, &t);

   for (unsigned y = 0; m && y < BENCH_ZS_H; y++)
      for (unsigned x = 0; x < BENCH_ZS_W; x++) {
         util_format_pack_z_float(zt.format, m + y * t->stride + x * 4, &far, 1);
         util_format_pack_s_8uint(zt.format, m + y * t->stride + x * 4, &sten, 1);
      }
   if (m)
      p->texture_unmap(p, t);
   if (!m || !res->zls.map || res->zls_bytes < plane * 5) {
      fprintf(stderr, "sgx_drawbench: stored depth: no buffer of two padded planes\n");
      pipe_resource_reference(&zs, NULL);
      return 1;
   }
   for (unsigned i = 0; i < plane; i++)
      n_st += ((const uint8_t *)res->zls.map)[plane * 4 + i] == BENCH_ZS_STENCIL;
   if (n_st != BENCH_ZS_W * BENCH_ZS_H) {
      fprintf(stderr, "sgx_drawbench: stored depth: %u stencils after the padded depths, not %u\n",
              n_st, BENCH_ZS_W * BENCH_ZS_H);
      fails++;
   }
   /* a render's store: every depth another value */
   for (unsigned i = 0; i < plane; i++)
      ((float *)res->zls.map)[i] = BENCH_ZS_QUARTER;
   res->zls_stored = true;
   uint32_t gen = res->write_gen544;

   sgx_resource_zls_for_sampling(sgx_context(p), res);
   if (!res->texture || res->write_gen544 == gen || (res->zls_stored && !res->zls_sampled)) {
      fprintf(stderr, "sgx_drawbench: stored depth: the sampled copy was not made again\n");
      fails++;
   }
   m = p->texture_map(p, zs, 0, PIPE_MAP_READ, &box, &t);
   for (unsigned y = 0; m && y < BENCH_ZS_H; y++)
      for (unsigned x = 0; x < BENCH_ZS_W; x++) {
         float z;
         uint8_t s;

         util_format_unpack_z_float(zt.format, &z, m + y * t->stride + x * 4, 1);
         util_format_unpack_s_8uint(zt.format, &s, m + y * t->stride + x * 4, 1);
         n_back += fabsf(z - BENCH_ZS_QUARTER) < BENCH_ZS_TOL && s == BENCH_ZS_STENCIL;
      }
   if (m)
      p->texture_unmap(p, t);
   if (n_back != BENCH_ZS_W * BENCH_ZS_H) {
      fprintf(stderr, "sgx_drawbench: stored depth: %u pixels came back, not %u\n", n_back,
              BENCH_ZS_W * BENCH_ZS_H);
      fails++;
   }
   pipe_resource_reference(&zs, NULL);
   printf("stored depth: %d failures\n", fails);
   return fails;
}

#define BENCH_ZC_STEP    0x9e3779b1u /* the pattern: a pixel's number times it */
#define BENCH_ZC_BLOCK   32u
#define BENCH_ZC_NO_S    0x00ffffffu

/* a rendered depth texture brought to its sampled copy and to its CPU copy, whichever way SGX_DEPTH_COPY
 * chooses, against a pattern written into the ZLS buffer where a render keeps each pixel: sizes with
 * padding, with and without stencil, a buffer of one value, sampled and then mapped, mapped and then
 * sampled, and a render after that. 0 or the failures. */
static int
check_depth_copies(struct bench *bb)
{
   static const struct {
      enum pipe_format format;
      unsigned w, h;
   } t[] = {
      {PIPE_FORMAT_Z24X8_UNORM, 100, 75}, {PIPE_FORMAT_Z24_UNORM_S8_UINT, 100, 75},
      {PIPE_FORMAT_Z24X8_UNORM, 33, 130}, {PIPE_FORMAT_Z24_UNORM_S8_UINT, 64, 40},
      {PIPE_FORMAT_Z24X8_UNORM, 20, 20},
   };
   struct pipe_context *p = bb->pipe;
   int fails = 0;

   for (unsigned n = 0; n < ARRAY_SIZE(t) * 4; n++) {
      const enum pipe_format f = t[n / 4].format;
      const unsigned w = t[n / 4].w, h = t[n / 4].h;
      const bool map_first = n & 1, flat = n & 2, has_s = f == PIPE_FORMAT_Z24_UNORM_S8_UINT;
      const unsigned across = align(w, BENCH_ZC_BLOCK) / BENCH_ZC_BLOCK;
      const size_t plane = (size_t)across * BENCH_ZC_BLOCK * align(h, BENCH_ZC_BLOCK);
      struct pipe_resource zt = {
         .target = PIPE_TEXTURE_2D, .format = f, .bind = PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW,
         .width0 = w, .height0 = h, .depth0 = 1, .array_size = 1,
      };
      struct pipe_resource *zs = bb->screen->resource_create(bb->screen, &zt);
      struct sgx_resource *res = zs ? sgx_resource(zs) : NULL;
      struct pipe_transfer *x = NULL;
      struct pipe_box box;
      struct sgx544_tex_fmt fmt;
      uint32_t *want = calloc((size_t)w * h, sizeof(*want));

      u_box_2d(0, 0, w, h, &box);
      void *m = res ? p->texture_map(p, zs, 0, PIPE_MAP_WRITE, &box, &x) : NULL;

      if (m) {
         memset(m, 0, (size_t)x->stride * h);
         p->texture_unmap(p, x);
      }
      if (!m || !res->zls.map || !res->bo.map || !sgx544_tex_format(f, &fmt)) {
         fprintf(stderr, "sgx_drawbench: depth copies: no buffers\n");
         free(want);
         pipe_resource_reference(&zs, NULL);
         return fails + 1;
      }
      const size_t bytes = sgx544_tex_level_bytes(&fmt, w, h);
      uint8_t *twiddled = malloc(bytes);

      for (unsigned pass = 0; pass < 2; pass++) { /* (the second: a render after both copies are made) */
         unsigned bad_sampled = 0, bad_mapped = 0;

         for (unsigned y = 0; y < h; y++)
            for (unsigned xx = 0; xx < w; xx++) {
               const size_t at = ((size_t)(y / BENCH_ZC_BLOCK) * across + xx / BENCH_ZC_BLOCK) *
                                 BENCH_ZC_BLOCK * BENCH_ZC_BLOCK + y % BENCH_ZC_BLOCK * BENCH_ZC_BLOCK +
                                 xx % BENCH_ZC_BLOCK;
               const uint32_t r = (y * w + xx + pass) * BENCH_ZC_STEP;
               const float z = flat ? BENCH_ZS_QUARTER * (pass + 1) : (float)(r >> 8) / (float)(1u << 24);
               const uint8_t s = flat ? 0 : (uint8_t)r;

               /* (one value: what lies in the buffer's memory is not it) */
               ((float *)res->zls.map)[at] = flat ? BENCH_ZS_HALF : z;
               ((uint8_t *)res->zls.map)[plane * sizeof(float) + at] = flat ? BENCH_ZS_STENCIL : s;
               util_format_pack_z_float(f, &want[y * w + xx], &z, 1);
               if (has_s)
                  util_format_pack_s_8uint(f, &want[y * w + xx], &s, 1);
            }
         res->zls_flat.on = flat;
         res->zls_flat.depth = BENCH_ZS_QUARTER * (pass + 1);
         res->zls_samples = 1;
         res->zls_stored = true; /* as begin_frame leaves them */
         res->zls_sampled = false;
         if (!map_first)
            sgx_resource_zls_for_sampling(sgx_context(p), res);
         m = p->texture_map(p, zs, 0, PIPE_MAP_READ, &box, &x);
         for (unsigned y = 0; m && y < h; y++)
            bad_mapped += !!memcmp((uint8_t *)m + (size_t)y * x->stride, want + y * w, w * sizeof(*want));
         if (m)
            p->texture_unmap(p, x);
         else
            bad_mapped = h;
         if (map_first)
            sgx_resource_zls_for_sampling(sgx_context(p), res);
         sgx544_tex_encode_box_ref(&fmt, w, h, twiddled, (const uint8_t *)want, w * sizeof(*want), 0, 0, w, h);
         for (size_t i = 0; i < bytes / sizeof(uint32_t); i++) {
            const uint32_t got = ((const uint32_t *)res->bo.map)[i];

            /* (the sampled copy's stencil byte is not looked at: made straight, it is 0) */
            bad_sampled += (got ^ ((const uint32_t *)twiddled)[i]) & BENCH_ZC_NO_S ? 1 : 0;
         }
         if (bad_sampled || bad_mapped || res->zls_unsampled) {
            fprintf(stderr, "sgx_drawbench: depth copies: %s %ux%u%s%s, render %u: %u sampled words, %u mapped rows wrong\n",
                    util_format_short_name(f), w, h, flat ? ", one value" : "", map_first ? ", mapped first" : "",
                    pass, bad_sampled, bad_mapped);
            fails++;
         }
      }
      free(twiddled);
      free(want);
      pipe_resource_reference(&zs, NULL);
   }
   printf("depth copies: %d failures\n", fails);
   return fails;
}

/* the scenes' vertex program writing four clip distances, as st lowers the user clip planes */
static nir_shader *
make_clip_vs(void)
{
   nir_shader *nir = make_vs(false);
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_at(nir_after_impl(impl));
   nir_variable *dist = nir_variable_create(nir, nir_var_shader_out, glsl_vec4_type(), "clipdist_0");

   dist->data.location = VARYING_SLOT_CLIP_DIST0;
   nir_store_var(&b, dist, nir_imm_vec4(&b, 0.5f, -0.5f, 0.0f, 0.0f), 0xf);
   nir_shader_gather_info(nir, impl);
   return nir;
}

/* user clip planes: with one enabled the pixel program discards, with none it does not, and both
 * draws are recorded; with the discard off the clipped draw is refused. 0 or the failures. */
static int
check_clip_planes(struct bench *bb)
{
   static const struct {
      unsigned planes;
      const char *discard;
      bool drawn, discards;
   } t[] = {
      {0x1, "1", true, true},
      {0x0, "1", true, false},
      {0x3, "1", true, true},
      {0x5, "0", false, false},
   };
   struct pipe_context *p = bb->pipe;
   struct pipe_shader_state vss = {.type = PIPE_SHADER_IR_NIR, .ir.nir = make_clip_vs()};
   struct pipe_shader_state fss = {.type = PIPE_SHADER_IR_NIR, .ir.nir = make_fs()};
   void *vs = p->create_vs_state(p, &vss), *fs = p->create_fs_state(p, &fss);
   int fails = 0;

   set_real_matrix(bb, 0, BENCH_ANGLE_STEP);
   p->bind_vs_state(p, vs);
   p->bind_fs_state(p, fs);
   p->bind_vertex_elements_state(p, bb->velems);
   for (unsigned i = 0; i < ARRAY_SIZE(t); i++) {
      struct pipe_rasterizer_state rs = {
         .half_pixel_center = 1, .depth_clip_near = 1, .depth_clip_far = 1,
         .clip_plane_enable = t[i].planes,
      };
      void *rast = p->create_rasterizer_state(p, &rs);
      unsigned before = bench_recorded;

      setenv("SGX_DISCARD", t[i].discard, 1);

      sgx_usse2_env_reset();
      p->bind_rasterizer_state(p, rast);
      draw(bb, bb->qbuf, NULL, BENCH_QUAD_VERTS);
      const struct sgx_pipe_shader *v =
         sgx_usse2_specialize_fs(sgx_context(p), sgx_context(p)->fs);
      const bool discards = t[i].drawn && v && v->discards544;

      if ((bench_recorded == before + 1) != t[i].drawn || discards != t[i].discards) {
         fprintf(stderr, "sgx_drawbench: clip planes %#x, discard %s: %s, its program %s\n",
                 t[i].planes, t[i].discard, bench_recorded > before ? "drawn" : "not drawn",
                 discards ? "discards" : "does not discard");
         fails++;
      }
      p->flush(p, NULL, 0);
      p->bind_rasterizer_state(p, bb->rast);
      p->delete_rasterizer_state(p, rast);
   }
   unsetenv("SGX_DISCARD");
   sgx_usse2_env_reset();
   p->bind_vs_state(p, bb->vs);
   p->bind_fs_state(p, bb->fs);
   p->delete_vs_state(p, vs);
   p->delete_fs_state(p, fs);
   printf("clip planes: %d failures\n", fails);
   return fails;
}

/* polygon stipples: a draw with one discards when the discard is on, and is drawn whole when it is
 * off; a pattern set again is the same program, another pattern another */
static int
check_stipple(struct bench *bb)
{
   static const struct {
      uint32_t row; /* every row's, shifted by its number */
      const char *discard;
      bool enable, discards;
      int same_as; /* the draw whose program this one has, or -1 */
   } t[] = {
      {0xaaaaaaaa, "1", true, true, -1},
      {0xf00ff00f, "1", true, true, -1},
      {0xaaaaaaaa, "1", true, true, 0},
      {0xaaaaaaaa, "1", false, false, -1},
      {0xaaaaaaaa, "0", true, false, 3},
   };
   struct pipe_context *p = bb->pipe;
   const struct sgx_pipe_shader *made[ARRAY_SIZE(t)];
   int fails = 0;

   for (unsigned i = 0; i < ARRAY_SIZE(t); i++) {
      struct pipe_rasterizer_state rs = {
         .half_pixel_center = 1, .depth_clip_near = 1, .depth_clip_far = 1,
         .poly_stipple_enable = t[i].enable,
      };
      struct pipe_poly_stipple st;
      void *rast = p->create_rasterizer_state(p, &rs);
      unsigned before = bench_recorded;

      for (unsigned y = 0; y < ARRAY_SIZE(st.stipple); y++)
         st.stipple[y] = t[i].row >> (y & 1);
      setenv("SGX_DISCARD", t[i].discard, 1);
      sgx_usse2_env_reset();
      p->set_polygon_stipple(p, &st);
      p->bind_rasterizer_state(p, rast);
      draw(bb, bb->qbuf, NULL, BENCH_QUAD_VERTS);
      made[i] = sgx_usse2_specialize_fs(sgx_context(p), sgx_context(p)->fs);
      const bool ok = bench_recorded == before + 1 && made[i] &&
                      made[i]->discards544 == t[i].discards &&
                      (t[i].same_as < 0 || made[i] == made[t[i].same_as]) &&
                      (i != 1 || made[1] != made[0]);

      if (!ok) {
         fprintf(stderr, "sgx_drawbench: stipple draw %u: %s, its program %s\n", i,
                 bench_recorded > before ? "drawn" : "not drawn",
                 made[i] && made[i]->discards544 ? "discards" : "does not discard");
         fails++;
      }
      p->flush(p, NULL, 0);
      p->bind_rasterizer_state(p, bb->rast);
      p->delete_rasterizer_state(p, rast);
   }
   unsetenv("SGX_DISCARD");
   sgx_usse2_env_reset();
   printf("polygon stipple: %d failures\n", fails);
   return fails;
}

#define BENCH_SLICES 4u

/* 3D textures: each draw is recorded, its program follows the size, wrap and filter, and a texture
 * of the same size and state has the same one */
static int
check_slices(struct bench *bb)
{
   static const struct {
      unsigned depth, wrap, filter;
      int same_as;
      unsigned last, mip;
   } t[] = {
      {BENCH_SLICES, PIPE_TEX_WRAP_REPEAT, PIPE_TEX_FILTER_NEAREST, -1},
      {BENCH_SLICES, PIPE_TEX_WRAP_REPEAT, PIPE_TEX_FILTER_LINEAR, -1},
      {BENCH_SLICES, PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_FILTER_LINEAR, -1},
      {2 * BENCH_SLICES, PIPE_TEX_WRAP_REPEAT, PIPE_TEX_FILTER_LINEAR, -1},
      {BENCH_SLICES, PIPE_TEX_WRAP_REPEAT, PIPE_TEX_FILTER_LINEAR, 1},
      {BENCH_SLICES, PIPE_TEX_WRAP_REPEAT, PIPE_TEX_FILTER_LINEAR, -1, 2, PIPE_TEX_MIPFILTER_NEAREST},
      {BENCH_SLICES, PIPE_TEX_WRAP_REPEAT, PIPE_TEX_FILTER_LINEAR, -1, 2, PIPE_TEX_MIPFILTER_LINEAR},
      {BENCH_SLICES, PIPE_TEX_WRAP_REPEAT, PIPE_TEX_FILTER_NEAREST, -1, 2, PIPE_TEX_MIPFILTER_LINEAR},
      {BENCH_SLICES, PIPE_TEX_WRAP_REPEAT, PIPE_TEX_FILTER_LINEAR, 6, 2, PIPE_TEX_MIPFILTER_LINEAR},
   };
   struct pipe_context *p = bb->pipe;
   struct pipe_shader_state fss = {.type = PIPE_SHADER_IR_NIR,
                                   .ir.nir = make_texture_dim_fs(GLSL_SAMPLER_DIM_3D, 3)};
   void *fs = p->create_fs_state(p, &fss);
   uint64_t prog[ARRAY_SIZE(t)] = {0};
   int fails = 0;

   set_real_matrix(bb, 0, BENCH_ANGLE_STEP);
   p->bind_vs_state(p, bb->vs);
   p->bind_vertex_elements_state(p, bb->velems);
   p->bind_fs_state(p, fs);
   for (unsigned i = 0; i < ARRAY_SIZE(t); i++) {
      struct pipe_resource tt = {
         .target = PIPE_TEXTURE_3D, .format = PIPE_FORMAT_R8G8B8A8_UNORM,
         .bind = PIPE_BIND_SAMPLER_VIEW, .width0 = BENCH_TEXTURE_SIZE,
         .height0 = BENCH_TEXTURE_SIZE, .depth0 = t[i].depth, .array_size = 1,
         .last_level = t[i].last,
      };
      struct pipe_sampler_state ss = {
         .wrap_s = t[i].wrap, .wrap_t = t[i].wrap, .wrap_r = t[i].wrap,
         .min_img_filter = t[i].filter, .mag_img_filter = t[i].filter,
         .min_mip_filter = t[i].last ? t[i].mip : PIPE_TEX_MIPFILTER_NONE, .max_lod = 1000.0f,
      };
      struct pipe_sampler_view vt = {
         .target = PIPE_TEXTURE_3D, .format = tt.format, .u.tex.last_level = t[i].last, .swizzle_r = PIPE_SWIZZLE_X,
         .swizzle_g = PIPE_SWIZZLE_Y, .swizzle_b = PIPE_SWIZZLE_Z, .swizzle_a = PIPE_SWIZZLE_W,
      };
      struct pipe_box box = {.width = BENCH_TEXTURE_SIZE, .height = BENCH_TEXTURE_SIZE,
                             .depth = t[i].depth};
      struct pipe_resource *tex = bb->screen->resource_create(bb->screen, &tt);
      struct pipe_sampler_view *view = tex ? p->create_sampler_view(p, tex, &vt) : NULL;
      struct pipe_transfer *trans = NULL;
      void *sampler = p->create_sampler_state(p, &ss), *none = NULL;
      void *map = view ? p->texture_map(p, tex, 0, PIPE_MAP_WRITE, &box, &trans) : NULL;
      unsigned before = bench_recorded;

      if (!map) {
         fprintf(stderr, "sgx_drawbench: 3D texture %u: not made\n", i);
         return fails + 1;
      }
      memset(map, 0xff, (size_t)trans->layer_stride * t[i].depth);
      p->texture_unmap(p, trans);
      p->set_sampler_views(p, MESA_SHADER_FRAGMENT, 0, 1, 0, &view);
      p->bind_sampler_states(p, MESA_SHADER_FRAGMENT, 0, 1, &sampler);
      draw(bb, bb->qbuf, NULL, BENCH_QUAD_VERTS);
      const struct sgx_pipe_shader *v =
         sgx_usse2_specialize_fs(sgx_context(p), sgx_context(p)->fs);

      prog[i] = v ? v->prog.code_fprint : 0;
      if (bench_recorded != before + 1) {
         fprintf(stderr, "sgx_drawbench: 3D texture: draw %u was not recorded\n", i);
         fails++;
      }
      for (int j = 0; j < (int)i; j++) {
         if ((prog[j] == prog[i]) != (j == t[i].same_as)) {
            fprintf(stderr, "sgx_drawbench: 3D texture: draws %d and %u have %s program\n", j, i,
                    prog[j] == prog[i] ? "the same" : "another");
            fails++;
         }
      }
      p->flush(p, NULL, 0);
      p->bind_sampler_states(p, MESA_SHADER_FRAGMENT, 0, 1, &none);
      p->delete_sampler_state(p, sampler);
      p->set_sampler_views(p, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL);
      p->sampler_view_release ? p->sampler_view_release(p, view) : (void)0;
      pipe_resource_reference(&tex, NULL);
   }
   p->bind_fs_state(p, bb->fs);
   p->delete_fs_state(p, fs);
   printf("3D textures: %d failures\n", fails);
   return fails;
}

/* the default vfetch against SGX_DEBUG=novfetch's CPU gather: each draw's vertex task reads
 * the same inputs through its DMAs and indices.  0 or the failures. */
static int
check_vfetch(struct bench *bb)
{
   static const enum bench_scene scenes[] = {BENCH_PULSAR, BENCH_BUILD, BENCH_SHADING};
   uint64_t *runs[2] = {NULL, NULL};
   unsigned n[2] = {0, 0}, zc = 0;
   int fails = 0;

   for (unsigned mode = 0; mode < 2; mode++) {
      struct sgx_context *ctx = sgx_context(bb->pipe);

      if (mode)
         sgx_drv_debug2 &= ~SGX_DEBUG2_NO_VFETCH;
      else
         sgx_drv_debug2 |= SGX_DEBUG2_NO_VFETCH;
      ctx->stats.zc_draws = 0;
      rec_in_n = rec_bad = 0;
      bench_rec_inputs = true;
      for (unsigned i = 0; i < ARRAY_SIZE(scenes); i++)
         for (unsigned f = 0; f < BENCH_CHECK_FRAMES; f++)
            frame(bb, scenes[i], f);
      bench_rec_inputs = false;
      if (rec_bad) {
         fprintf(stderr, "sgx_drawbench: vfetch %s: %u draws read past their buffers\n",
                 mode ? "on" : "off", rec_bad);
         fails++;
      }
      runs[mode] = malloc(MAX2(rec_in_n, 1) * sizeof(*rec_in));
      if (!runs[mode] || (rec_in_n && !rec_in))
         return 1;
      memcpy(runs[mode], rec_in, rec_in_n * sizeof(*rec_in));
      n[mode] = rec_in_n;
      if (mode)
         zc = ctx->stats.zc_draws;
   }
   sgx_drv_debug2 &= ~SGX_DEBUG2_NO_VFETCH;
   if (!n[0] || n[0] != n[1] || memcmp(runs[0], runs[1], n[0] * sizeof(*runs[0]))) {
      for (unsigned i = 0; i < MIN2(n[0], n[1]); i++)
         if (runs[0][i] != runs[1][i]) {
            fprintf(stderr, "sgx_drawbench: vfetch: draw %u's vertex inputs differ from the "
                            "gather's\n", i);
            break;
         }
      if (n[0] != n[1])
         fprintf(stderr, "sgx_drawbench: vfetch: %u draws against %u\n", n[1], n[0]);
      fails++;
   }
   if (zc != n[1]) {
      fprintf(stderr, "sgx_drawbench: vfetch: %u of %u draws fetched in place\n", zc, n[1]);
      fails++;
   }
   printf("vfetch: %u draws' vertex inputs the same as the gather's, %u fetched in place\n",
          n[0], zc);
   free(runs[0]);
   free(runs[1]);
   return fails;
}

/* The ways an index buffer's contents, or the part of it a draw reads, change between two draws */
enum bench_ib_change {
   BENCH_IB_SAME,         /* not at all: the kept bounds are used */
   BENCH_IB_SUBDATA,      /* glBufferSubData */
   BENCH_IB_MAP,          /* a map for writes */
   BENCH_IB_MAP_DISCARD,  /* one that discards the old contents */
   BENCH_IB_MAPPED,       /* a persistent map, written and drawn from while it stays mapped */
   BENCH_IB_MAPPED_AGAIN, /* the same map written again */
   BENCH_IB_UNMAPPED,     /* written, then unmapped */
   BENCH_IB_INVALIDATE,   /* invalidated, then written */
   BENCH_IB_COPY,         /* a copy from another buffer */
   BENCH_IB_CONTEXT,      /* a write by another context */
   BENCH_IB_FEEDBACK,     /* written outside a map, as transform feedback's capture is */
   BENCH_IB_START,        /* another first index */
   BENCH_IB_COUNT,        /* another count */
   BENCH_IB_BIAS,         /* another bias */
   BENCH_IB_CHANGES,
};
#define BENCH_IB_INDICES 12u /* in the buffer: two draws' worth */
#define BENCH_IB_DRAW    6u
#define BENCH_IB_STEP    5u  /* between two indices; each change starts higher than the last */

/* the n indices of change k: further up the mesh each time, so that older bounds leave them out */
static void
ib_indices(uint16_t ix[BENCH_IB_INDICES], unsigned k)
{
   for (unsigned i = 0; i < BENCH_IB_INDICES; i++)
      ix[i] = (uint16_t)((k * BENCH_IB_INDICES + i) * BENCH_IB_STEP);
}

/* An index buffer's kept smallest and largest index (sgx_draw544.c index_bounds): after every way
 * of changing the buffer or the draw's part of it, each draw gathers the same vertices as with
 * SGX_DEBUG=noindexbounds. With novfetch, whose gather covers only the bounds. 0 or the failures. */
static int
check_index_bounds(struct bench *bb)
{
   struct pipe_context *p = bb->pipe, *other = bb->pipe->screen->context_create(bb->pipe->screen, NULL, 0);
   const uint64_t debug = sgx_drv_debug2;
   uint64_t seen[2][BENCH_IB_CHANGES] = {0};
   unsigned n[2] = {0, 0};
   int fails = 0;

   if (!other)
      return 1;
   for (unsigned kept = 0; kept < 2; kept++) {
      union pipe_color_union clear = {.f = {0, 0, 0, 1}};
      struct pipe_vertex_buffer vbs = {.buffer.resource = bb->vbuf};
      struct pipe_draw_info info = {
         .mode = MESA_PRIM_TRIANGLES, .instance_count = 1, .max_index = ~0u, .index_size = 2,
      };
      struct pipe_draw_start_count_bias dr = {.count = BENCH_IB_DRAW};
      struct pipe_transfer *map = NULL;
      struct pipe_box box;
      uint16_t ix[BENCH_IB_INDICES], *mapped = NULL;

      sgx_drv_debug2 = debug | SGX_DEBUG2_NO_VFETCH | (kept ? 0 : SGX_DEBUG2_NO_INDEX_BOUNDS);
      ib_indices(ix, 0);
      info.index.resource = make_buffer(p->screen, PIPE_BIND_INDEX_BUFFER, ix, sizeof(ix));
      if (!info.index.resource)
         return 1;
      struct sgx_resource *res = sgx_resource(info.index.resource);

      u_box_1d(0, sizeof(ix), &box);
      p->bind_vs_state(p, bb->vs_normal);
      p->bind_fs_state(p, bb->fs);
      p->bind_vertex_elements_state(p, bb->velems_normal);
      p->set_vertex_buffers(p, 1, &vbs);
      p->clear(p, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0, NULL, &clear, 0, 0);
      p->draw_vbo(p, &info, 0, NULL, &dr, 1);
      rec_in_n = rec_bad = 0;
      bench_rec_inputs = true;
      for (unsigned k = 0; k < BENCH_IB_CHANGES; k++) {
         ib_indices(ix, k);
         switch ((enum bench_ib_change)k) {
         case BENCH_IB_SUBDATA:
            p->buffer_subdata(p, info.index.resource, PIPE_MAP_WRITE, 0, sizeof(ix), ix);
            break;
         case BENCH_IB_MAP:
         case BENCH_IB_MAP_DISCARD:
            mapped = p->buffer_map(p, info.index.resource, 0,
                                   PIPE_MAP_WRITE | (k == BENCH_IB_MAP ? 0 : PIPE_MAP_DISCARD_WHOLE_RESOURCE),
                                   &box, &map);
            memcpy(mapped, ix, sizeof(ix));
            p->buffer_unmap(p, map);
            break;
         case BENCH_IB_MAPPED:
            mapped = p->buffer_map(p, info.index.resource, 0,
                                   PIPE_MAP_WRITE | PIPE_MAP_PERSISTENT | PIPE_MAP_COHERENT, &box, &map);
            memcpy(mapped, ix, sizeof(ix));
            break;
         case BENCH_IB_MAPPED_AGAIN:
            memcpy(mapped, ix, sizeof(ix));
            break;
         case BENCH_IB_UNMAPPED:
            memcpy(mapped, ix, sizeof(ix));
            p->buffer_unmap(p, map);
            break;
         case BENCH_IB_INVALIDATE:
            p->invalidate_resource(p, info.index.resource);
            p->buffer_subdata(p, info.index.resource, PIPE_MAP_WRITE, 0, sizeof(ix), ix);
            break;
         case BENCH_IB_COPY: {
            struct pipe_resource *from = make_buffer(p->screen, PIPE_BIND_INDEX_BUFFER, ix, sizeof(ix));

            p->resource_copy_region(p, info.index.resource, 0, 0, 0, 0, from, 0, &box);
            pipe_resource_reference(&from, NULL);
            break;
         }
         case BENCH_IB_CONTEXT:
            other->buffer_subdata(other, info.index.resource, PIPE_MAP_WRITE, 0, sizeof(ix), ix);
            break;
         case BENCH_IB_FEEDBACK:
            memcpy(res->data, ix, sizeof(ix));
            sgx_buffer_written(sgx_context(p), res);
            break;
         case BENCH_IB_START:
            dr.start = BENCH_IB_DRAW;
            break;
         case BENCH_IB_COUNT:
            dr.start = 0, dr.count = BENCH_IB_INDICES;
            break;
         case BENCH_IB_BIAS:
            dr.index_bias = BENCH_IB_STEP * BENCH_IB_INDICES;
            break;
         default:
            break;
         }
         const unsigned before = rec_in_n;

         p->draw_vbo(p, &info, 0, NULL, &dr, 1);
         rec_inputs(bb);
         if (rec_in_n == before + 1 && rec_in)
            seen[kept][n[kept]++] = rec_in[before];
      }
      bench_rec_inputs = false;
      fails += rec_bad;
      if (kept && (!res->index_bounds.valid || res->index_bounds.count != BENCH_IB_INDICES)) {
         fprintf(stderr, "sgx_drawbench: index bounds: none kept\n");
         fails++;
      }
      p->flush(p, NULL, 0);
      pipe_resource_reference(&info.index.resource, NULL);
   }
   sgx_drv_debug2 = debug;
   other->destroy(other);
   for (unsigned k = 0; k < BENCH_IB_CHANGES; k++) {
      if (seen[0][k] == seen[1][k])
         continue;
      fprintf(stderr, "sgx_drawbench: index bounds: change %u: the draw's vertices differ from "
                      "those with the indices read again\n", k);
      fails++;
   }
   if (n[0] != BENCH_IB_CHANGES || n[1] != BENCH_IB_CHANGES) {
      fprintf(stderr, "sgx_drawbench: index bounds: %u and %u of %u draws recorded\n", n[0], n[1],
              BENCH_IB_CHANGES);
      fails++;
   }
   printf("index bounds: %u changes, %d failures\n", BENCH_IB_CHANGES, fails);
   return fails;
}

#define BENCH_TB_UNITS       16u
#define BENCH_TB_DRAWS       12u /* of a phase: the addresses alone change, then the tint too */
#define BENCH_TB_TINT_BASE   0.3f
#define BENCH_TB_TINT_STEP   0.01f
#define BENCH_TB_TINT_DWORDS 4u
/* the most compiles a stage's program may take over both phases: its first, one more when the
 * tint first changes, and their probes' program */
#define BENCH_TB_COMPILES_MAX 4u

/* all the units' texels added up: at the color input (fragment, then tinted), or at the position,
 * level 0, added to it (vertex) */
static nir_shader *
make_units_shader(mesa_shader_stage stage)
{
   const bool vertex = stage == MESA_SHADER_VERTEX;
   nir_builder b = nir_builder_init_simple_shader(stage, sgx_get_nir_options(false), "bench_units");
   nir_variable *in, *out;
   nir_def *sum = nir_imm_vec4(&b, 0, 0, 0, 0), *at;

   if (vertex) {
      in = in_var(&b, glsl_vec_type(BENCH_POS_DWORDS), "position", 0);
      out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "gl_Position");
      out->data.location = VARYING_SLOT_POS;
   } else {
      in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "Coord");
      in->data.location = VARYING_SLOT_VAR0;
      in->data.interpolation = INTERP_MODE_SMOOTH;
      out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "gl_FragColor");
      out->data.location = FRAG_RESULT_COLOR;
   }
   at = nir_load_var(&b, in);
   for (unsigned u = 0; u < BENCH_TB_UNITS; u++) {
      /* (a coordinate of its own for each, so that no two reads are one) */
      nir_def *co = nir_fadd_imm(&b, nir_trim_vector(&b, at, 2), u / (double)BENCH_TB_UNITS);
      nir_def *t = vertex ? nir_tex(&b, co, .lod = nir_imm_float(&b, 0.0f), .texture_index = u, .sampler_index = u,
                                    .dim = GLSL_SAMPLER_DIM_2D, .dest_type = nir_type_float32)
                          : nir_tex(&b, co, .texture_index = u, .sampler_index = u,
                                    .dim = GLSL_SAMPLER_DIM_2D, .dest_type = nir_type_float32);

      sum = nir_fadd(&b, sum, t);
   }
   b.shader->num_uniforms = BENCH_TB_TINT_DWORDS;
   sum = nir_fmul(&b, sum, nir_load_uniform(&b, BENCH_TB_TINT_DWORDS, 32, nir_imm_int(&b, 0), .base = 0,
                                            .range = 1, .dest_type = nir_type_float32));
   if (vertex) {
      nir_variable *col = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "Color");

      col->data.location = VARYING_SLOT_VAR0;
      nir_store_var(&b, col, sum, 0xf);
      sum = nir_fadd(&b, sum, nir_vec4(&b, nir_channel(&b, at, 0), nir_channel(&b, at, 1),
                                       nir_channel(&b, at, 2), nir_imm_float(&b, 1.0f)));
   }
   nir_store_var(&b, out, sum, 0xf);
   nir_shader_gather_info(b.shader, nir_shader_get_entrypoint(b.shader));
   for (unsigned u = 0; u < BENCH_TB_UNITS; u++) {
      BITSET_SET(b.shader->info.textures_used, u);
      BITSET_SET(b.shader->info.samplers_used, u);
   }
   return b.shader;
}

/* A program that reads 16 textures, each unit another one at every draw (sgx_usse2_specialize's
 * texture addresses in the words): the programs are the ones compiled for those textures
 * (SGX_DEBUG=nobasepatch, and specpatchcheck's compile of each), but not compiled. 0 or the failures. */
static int
check_tex_bases(struct bench *bb)
{
   struct pipe_context *p = bb->pipe;
   struct sgx_context *ctx = sgx_context(p);
   const uint64_t debug = sgx_drv_debug2;
   struct pipe_resource tt = {
      .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_R8G8B8A8_UNORM,
      .bind = PIPE_BIND_SAMPLER_VIEW, .width0 = BENCH_TEXTURE_SIZE, .height0 = BENCH_TEXTURE_SIZE,
      .depth0 = 1, .array_size = 1,
   };
   struct pipe_sampler_view vt = {
      .target = PIPE_TEXTURE_2D, .format = tt.format, .swizzle_r = PIPE_SWIZZLE_X,
      .swizzle_g = PIPE_SWIZZLE_Y, .swizzle_b = PIPE_SWIZZLE_Z, .swizzle_a = PIPE_SWIZZLE_W,
   };
   const struct pipe_sampler_state ss = {
      .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE, .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE, .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
   };
   struct pipe_resource *tex[BENCH_TB_UNITS];
   struct pipe_sampler_view *view[BENCH_TB_UNITS];
   void *sampler = p->create_sampler_state(p, &ss), *samplers[BENCH_TB_UNITS], *none[BENCH_TB_UNITS] = {NULL};
   int fails = 0;

   for (unsigned u = 0; u < BENCH_TB_UNITS; u++) {
      tex[u] = bb->screen->resource_create(bb->screen, &tt);
      view[u] = tex[u] ? p->create_sampler_view(p, tex[u], &vt) : NULL;
      samplers[u] = sampler;
      if (!view[u]) {
         fprintf(stderr, "sgx_drawbench: texture bases: no texture\n");
         return 1;
      }
   }
   for (unsigned s = 0; s < 2; s++) {
      const mesa_shader_stage stage = s ? MESA_SHADER_VERTEX : MESA_SHADER_FRAGMENT;
      const char *name = s ? "vertex" : "pixel";
      uint64_t prog[2][BENCH_TB_DRAWS] = {0};
      unsigned compiles[2] = {0}, patched = 0, check_fails = 0;

      for (unsigned on = 0; on < 2; on++) {
         struct pipe_shader_state so = {.type = PIPE_SHADER_IR_NIR, .ir.nir = make_units_shader(stage)};
         void *cso = s ? p->create_vs_state(p, &so) : p->create_fs_state(p, &so);

         sgx_drv_debug2 = debug | (on ? SGX_DEBUG2_SPEC_PATCH_CHECK : SGX_DEBUG2_NO_BASE_PATCH);
         set_real_matrix(bb, 0, BENCH_ANGLE_STEP);
         p->bind_vertex_elements_state(p, bb->velems);
         p->bind_vs_state(p, s ? cso : bb->vs);
         p->bind_fs_state(p, s ? bb->fs : cso);
         p->bind_sampler_states(p, stage, 0, BENCH_TB_UNITS, samplers);
         const unsigned c0 = ctx->stats.spec_compiles, b0 = ctx->stats.base_patches;
         const unsigned v0 = ctx->stats.spec_patches, f0 = ctx->stats.spec_check_fails;

         for (unsigned k = 0; k < 2 * BENCH_TB_DRAWS; k++) {
            struct pipe_sampler_view *views[BENCH_TB_UNITS];
            float tint[BENCH_TB_TINT_DWORDS];
            const struct pipe_constant_buffer cb = {.buffer_size = sizeof(tint), .user_buffer = tint};
            const unsigned before = bench_recorded;

            for (unsigned u = 0; u < BENCH_TB_UNITS; u++)
               views[u] = view[(u + k) % BENCH_TB_UNITS];
            for (unsigned c = 0; c < BENCH_TB_TINT_DWORDS; c++)
               tint[c] = BENCH_TB_TINT_BASE + BENCH_TB_TINT_STEP *
                         (c + (k >= BENCH_TB_DRAWS ? (k - BENCH_TB_DRAWS + 1) * BENCH_TB_TINT_DWORDS : 0));
            p->set_sampler_views(p, stage, 0, BENCH_TB_UNITS, 0, views);
            p->set_constant_buffer(p, stage, 0, &cb);
            draw(bb, bb->qbuf, NULL, BENCH_QUAD_VERTS);
            if (bench_recorded != before + 1) {
               fprintf(stderr, "sgx_drawbench: texture bases: %s draw %u was not recorded\n", name, k);
               fails++;
            }
            if (k < BENCH_TB_DRAWS) {
               const struct sgx_pipe_shader *v = s ? ctx->vs : sgx_usse2_specialize_fs(ctx, ctx->fs);

               prog[on][k] = v ? v->prog.code_fprint : 0;
            }
            p->flush(p, NULL, 0);
         }
         compiles[on] = ctx->stats.spec_compiles - c0;
         if (on) {
            patched = ctx->stats.base_patches - b0 + ctx->stats.spec_patches - v0;
            check_fails = ctx->stats.spec_check_fails - f0;
         }
         p->set_sampler_views(p, stage, 0, 0, BENCH_TB_UNITS, NULL);
         p->bind_sampler_states(p, stage, 0, BENCH_TB_UNITS, none);
         p->set_constant_buffer(p, stage, 0, NULL);
         p->bind_vs_state(p, bb->vs);
         p->bind_fs_state(p, bb->fs);
         s ? p->delete_vs_state(p, cso) : p->delete_fs_state(p, cso);
      }
      for (unsigned k = 0; k < BENCH_TB_DRAWS; k++) {
         if (prog[0][k] && prog[0][k] == prog[1][k] && (!k || prog[1][k] != prog[1][k - 1]))
            continue;
         fprintf(stderr, "sgx_drawbench: texture bases: %s draw %u's program is not its textures'\n", name, k);
         fails++;
      }
      if (check_fails || compiles[1] > BENCH_TB_COMPILES_MAX || compiles[0] < 2 * BENCH_TB_DRAWS) {
         fprintf(stderr, "sgx_drawbench: texture bases: %s: %u check failures, %u compiles (%u without)\n",
                 name, check_fails, compiles[1], compiles[0]);
         fails++;
      }
      printf("texture bases: %s: %u draws, %u patched, %u compiled (%u without)\n", name, 2 * BENCH_TB_DRAWS,
             patched, compiles[1], compiles[0]);
   }
   sgx_drv_debug2 = debug;
   for (unsigned u = 0; u < BENCH_TB_UNITS; u++) {
      if (p->sampler_view_release)
         p->sampler_view_release(p, view[u]);
      pipe_resource_reference(&tex[u], NULL);
   }
   p->delete_sampler_state(p, sampler);
   printf("texture bases: %d failures\n", fails);
   return fails;
}

#ifdef ENABLE_SHADER_CACHE
#define BENCH_CK_DRIVER "sgx_drawbench"
#define BENCH_CK_BUILD  "0"
#define BENCH_CK_DIR    "/tmp/sgx_drawbench_XXXXXX"
/* the units changed: the first (its state in sa registers in a pixel program), the last (limms) */
#define BENCH_CK_ENDS   2u

/* what a draw changes of the one before it: */
enum bench_ck {
   BENCH_CK_SAME,
   BENCH_CK_ADDRESS, /* every unit another texture, all alike: the one change that is no key's */
   BENCH_CK_WRAP_S,
   BENCH_CK_WRAP_T,
   BENCH_CK_MAG,
   BENCH_CK_MIN,
   BENCH_CK_SIZE,
   BENCH_CK_FORMAT,
   BENCH_CK_VALUE, /* a uniform's value */
   BENCH_CK_CHANGES,
};

static const char *const ck_names[BENCH_CK_CHANGES] = {
   "nothing", "addresses", "wrap s", "wrap t", "mag filter", "min filter", "size", "format",
   "a uniform's value",
};

/* a program's words and the sa values written for it, in one number */
static uint64_t
program_hash(const struct sgx_pipe_shader *v)
{
   uint64_t h = sgx_fprint_u64(sgx_fprint_u64(0, v->prog.code_fprint), v->prog.n_sa544);

   for (unsigned k = 0; k < v->prog.n_sa544; k++)
      h = sgx_fprint_u64(h, v->prog.sa544[k]);
   for (unsigned k = 0; k < v->prog.n_xsa544; k++)
      h = sgx_fprint_u64(h, v->prog.xsa544[k]);
   return h;
}

/* The disk cache's entries of programs that read 16 textures: kept without the textures' addresses,
 * so a draw whose textures only lie elsewhere finds its program, and one with anything else of them
 * changed does not.  Each program, stored or found, is the one compiled with no cache.  A new entry
 * is seen by the bytes the screen holds for the cache's writer.  0 or the failures. */
static int
check_cache_key(struct bench *bb)
{
   struct pipe_context *p = bb->pipe;
   struct sgx_context *ctx = sgx_context(p);
   struct sgx_screen *screen = sgx_screen(bb->screen);
   struct disk_cache *const was = screen->disk_cache;
   const int64_t was_quiet = screen->cache_quiet_ns;
   const size_t was_held_max = screen->cache_held_max_bytes;
   const uint64_t debug = sgx_drv_debug2;
   /* (texture set 0 and 1 are alike; the third is larger, the fourth of another format) */
   enum { SET_A, SET_B, SET_LARGE, SET_FORMAT, SETS };
   struct pipe_resource *tex[SETS][BENCH_TB_UNITS];
   struct pipe_sampler_view *view[SETS][BENCH_TB_UNITS];
   void *sampler[BENCH_CK_CHANGES];
   char dir[] = BENCH_CK_DIR, rm[sizeof(dir) + 16];
   int fails = 0;
   unsigned checks = 0;

   if (!mkdtemp(dir)) {
      perror(dir);
      return 1;
   }
   setenv("MESA_SHADER_CACHE_DIR", dir, 1);
   struct disk_cache *cache = disk_cache_create(BENCH_CK_DRIVER, BENCH_CK_BUILD, 0);

   if (!cache) {
      fprintf(stderr, "sgx_drawbench: cache key: no cache in %s\n", dir);
      return 1;
   }
   for (unsigned set = 0; set < SETS; set++) {
      const unsigned size = set == SET_LARGE ? 2 * BENCH_TEXTURE_SIZE : BENCH_TEXTURE_SIZE;
      const struct pipe_resource tt = {
         .target = PIPE_TEXTURE_2D,
         .format = set == SET_FORMAT ? PIPE_FORMAT_B5G6R5_UNORM : PIPE_FORMAT_R8G8B8A8_UNORM,
         .bind = PIPE_BIND_SAMPLER_VIEW, .width0 = size, .height0 = size, .depth0 = 1, .array_size = 1,
      };
      const struct pipe_sampler_view vt = {
         .target = PIPE_TEXTURE_2D, .format = tt.format, .swizzle_r = PIPE_SWIZZLE_X,
         .swizzle_g = PIPE_SWIZZLE_Y, .swizzle_b = PIPE_SWIZZLE_Z, .swizzle_a = PIPE_SWIZZLE_W,
      };

      for (unsigned u = 0; u < BENCH_TB_UNITS; u++) {
         tex[set][u] = bb->screen->resource_create(bb->screen, &tt);
         view[set][u] = tex[set][u] ? p->create_sampler_view(p, tex[set][u], &vt) : NULL;
         if (!view[set][u]) {
            fprintf(stderr, "sgx_drawbench: cache key: no texture\n");
            return 1;
         }
      }
   }
   for (unsigned c = 0; c < BENCH_CK_CHANGES; c++) {
      const struct pipe_sampler_state ss = {
         .wrap_s = c == BENCH_CK_WRAP_S ? PIPE_TEX_WRAP_REPEAT : PIPE_TEX_WRAP_CLAMP_TO_EDGE,
         .wrap_t = c == BENCH_CK_WRAP_T ? PIPE_TEX_WRAP_MIRROR_REPEAT : PIPE_TEX_WRAP_CLAMP_TO_EDGE,
         .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE, .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
         .mag_img_filter = c == BENCH_CK_MAG ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
         .min_img_filter = c == BENCH_CK_MIN ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
      };

      sampler[c] = p->create_sampler_state(p, &ss);
   }
   /* (so that every entry made is held, and counted: none goes to the disk's writer, from which an
    * entry may not be read back at once) */
   screen->cache_quiet_ns = INT64_MAX;
   screen->cache_held_max_bytes = SIZE_MAX;
   enum { RUN_NO_CACHE, RUN_FILL, RUN_FOUND, RUN_ADDRESS_KEYS, RUNS };
   for (unsigned s = 0; s < 2; s++) {
      const mesa_shader_stage stage = s ? MESA_SHADER_VERTEX : MESA_SHADER_FRAGMENT;
      const char *name = s ? "vertex" : "pixel";
      uint64_t hash[RUNS][BENCH_CK_ENDS][BENCH_CK_CHANGES] = {0};

      for (unsigned run = 0; run < RUNS; run++)
         for (unsigned end = 0; end < BENCH_CK_ENDS; end++)
            for (unsigned c = 0; c < BENCH_CK_CHANGES; c++) {
               const unsigned at = end ? BENCH_TB_UNITS - 1 : 0;
               struct pipe_shader_state so = {.type = PIPE_SHADER_IR_NIR, .ir.nir = make_units_shader(stage)};
               struct pipe_sampler_view *views[BENCH_TB_UNITS];
               void *samplers[BENCH_TB_UNITS], *none[BENCH_TB_UNITS] = {NULL};
               float tint[BENCH_TB_TINT_DWORDS];
               const struct pipe_constant_buffer cb = {.buffer_size = sizeof(tint), .user_buffer = tint};

               for (unsigned u = 0; u < BENCH_TB_UNITS; u++) {
                  views[u] = view[c == BENCH_CK_ADDRESS ? SET_B : SET_A][u];
                  samplers[u] = sampler[BENCH_CK_SAME];
               }
               samplers[at] = sampler[c];
               if (c == BENCH_CK_SIZE || c == BENCH_CK_FORMAT)
                  views[at] = view[c == BENCH_CK_SIZE ? SET_LARGE : SET_FORMAT][at];
               for (unsigned k = 0; k < BENCH_TB_TINT_DWORDS; k++)
                  tint[k] = BENCH_TB_TINT_BASE + BENCH_TB_TINT_STEP * (k + (c == BENCH_CK_VALUE));
               screen->disk_cache = run == RUN_NO_CACHE ? NULL : cache;
               sgx_drv_debug2 = debug | (run == RUN_ADDRESS_KEYS ? SGX_DEBUG2_NO_BASE_PATCH : 0);
               const size_t held = screen->cache_held_bytes;
               /* (a program of its own for each, so that none is patched from the one before) */
               void *cso = s ? p->create_vs_state(p, &so) : p->create_fs_state(p, &so);

               set_real_matrix(bb, 0, BENCH_ANGLE_STEP);
               p->bind_vertex_elements_state(p, bb->velems);
               p->bind_vs_state(p, s ? cso : bb->vs);
               p->bind_fs_state(p, s ? bb->fs : cso);
               p->bind_sampler_states(p, stage, 0, BENCH_TB_UNITS, samplers);
               p->set_sampler_views(p, stage, 0, BENCH_TB_UNITS, 0, views);
               p->set_constant_buffer(p, stage, 0, &cb);
               draw(bb, bb->qbuf, NULL, BENCH_QUAD_VERTS);

               const struct sgx_pipe_shader *v = s ? ctx->vs : sgx_usse2_specialize_fs(ctx, ctx->fs);
               const bool entry = screen->cache_held_bytes != held;
               /* a new entry: in the first run for each change but the addresses', and for the
                * unchanged draw once; with the addresses in the keys for theirs too */
               const bool want = run == RUN_FILL ? c != BENCH_CK_ADDRESS && !(end && (c == BENCH_CK_SAME || c == BENCH_CK_VALUE))
                                                 : run == RUN_ADDRESS_KEYS && !(end && (c <= BENCH_CK_ADDRESS || c == BENCH_CK_VALUE));

               hash[run][end][c] = v ? program_hash(v) : 0;
               checks++;
               if (entry != want) {
                  fprintf(stderr, "sgx_drawbench: cache key: %s, run %u, unit %u, %s changed: %s\n", name,
                          run, at, ck_names[c], entry ? "not found" : "another program's entry taken");
                  fails++;
               }
               p->flush(p, NULL, 0);
               p->set_sampler_views(p, stage, 0, 0, BENCH_TB_UNITS, NULL);
               p->bind_sampler_states(p, stage, 0, BENCH_TB_UNITS, none);
               p->set_constant_buffer(p, stage, 0, NULL);
               p->bind_vs_state(p, bb->vs);
               p->bind_fs_state(p, bb->fs);
               s ? p->delete_vs_state(p, cso) : p->delete_fs_state(p, cso);
            }
      for (unsigned end = 0; end < BENCH_CK_ENDS; end++)
         for (unsigned c = 0; c < BENCH_CK_CHANGES; c++) {
            for (unsigned run = 0; run < RUNS; run++) {
               checks++;
               if (hash[run][end][c] && hash[run][end][c] == hash[RUN_NO_CACHE][end][c])
                  continue;
               fprintf(stderr, "sgx_drawbench: cache key: %s, run %u, end %u, %s changed: not the program "
                               "compiled with no cache\n", name, run, end, ck_names[c]);
               fails++;
            }
            for (unsigned d = 0; d < c; d++) {
               checks++;
               if (hash[RUN_NO_CACHE][end][c] != hash[RUN_NO_CACHE][end][d])
                  continue;
               fprintf(stderr, "sgx_drawbench: cache key: %s, end %u: %s and %s changed make one program\n",
                       name, end, ck_names[d], ck_names[c]);
               fails++;
            }
         }
   }
   sgx_drv_debug2 = debug;
   /* (what is held goes to this cache, then it is the screen's own again) */
   screen->disk_cache = cache;
   screen->cache_quiet_ns = 0;
   sgx_disk_cache_frame(screen);
   disk_cache_destroy(cache);
   screen->disk_cache = was;
   screen->cache_quiet_ns = was_quiet;
   screen->cache_held_max_bytes = was_held_max;
   for (unsigned set = 0; set < SETS; set++)
      for (unsigned u = 0; u < BENCH_TB_UNITS; u++) {
         if (p->sampler_view_release)
            p->sampler_view_release(p, view[set][u]);
         pipe_resource_reference(&tex[set][u], NULL);
      }
   for (unsigned c = 0; c < BENCH_CK_CHANGES; c++)
      p->delete_sampler_state(p, sampler[c]);
   /* (the directory is this run's own, of mkdtemp) */
   snprintf(rm, sizeof(rm), "rm -rf %s", dir);
   if (system(rm))
      fprintf(stderr, "sgx_drawbench: %s is left behind\n", dir);
   printf("cache key: %u checks, %d failures\n", checks, fails);
   return fails;
}
#else
static int
check_cache_key(struct bench *bb)
{
   printf("cache key: no shader cache in this build\n");
   return 0;
}
#endif

int
main(int argc, char **argv)
{
   unsigned frames = BENCH_FRAMES_DEFAULT, verts = BENCH_MESH_VERTS;
   int only = -1, opt;
   const char *textures = NULL;
   unsigned units = BENCH_TEXTURE_UNITS;
   bool quick = false;
   struct bench bb;

   while ((opt = getopt(argc, argv, "f:v:s:qt:u:")) != -1) {
      switch (opt) {
      case 'f':
         frames = (unsigned)atoi(optarg);
         break;
      case 'v':
         verts = (unsigned)atoi(optarg);
         break;
      case 's':
         for (unsigned i = 0; i < BENCH_SCENES; i++)
            if (!strcmp(optarg, scene_names[i]))
               only = (int)i;
         if (only < 0) {
            fprintf(stderr, "sgx_drawbench: no scene %s\n", optarg);
            return 2;
         }
         break;
      case 't':
         textures = optarg;
         break;
      case 'u':
         units = (unsigned)atoi(optarg);
         break;
      case 'q':
         quick = true;
         frames = BENCH_FRAMES_QUICK;
         break;
      default:
         fprintf(stderr, "usage: sgx_drawbench [-f FRAMES] [-v VERTICES] [-s SCENE] [-q]\n"
                         "       sgx_drawbench -t 2d|2darray|cube|3d [-u UNITS]\n");
         return 2;
      }
   }
   glsl_type_singleton_init_or_ref();
   if (!bench_init(&bb, verts)) {
      fprintf(stderr, "sgx_drawbench: the fake screen or its state could not be made\n");
      return 1;
   }
   if (textures)
      return bench_texture_compile(&bb, textures, units);
   int fails = 0;

   for (unsigned sc = 0; sc < BENCH_SCENES; sc++) {
      if (only >= 0 && (int)sc != only)
         continue;
      unsigned draws = 0, recorded0;

      /* one frame first: the programs' first compiles are not the steady state */
      frame(&bb, (enum bench_scene)sc, 0);
      recorded0 = bench_recorded;
      double t0 = cpu_ns();

      for (unsigned f = 1; f <= frames; f++)
         draws += frame(&bb, (enum bench_scene)sc, f);
      double dt = cpu_ns() - t0;
      unsigned recorded = bench_recorded - recorded0;

      printf("%-8s %6u frames %6u draws %9.1f us/frame %9.1f us/draw (recorded %u)\n",
             scene_names[sc], frames, draws, dt / frames / BENCH_NS_PER_US,
             draws ? dt / draws / BENCH_NS_PER_US : 0.0, recorded);
      if (recorded != draws) {
         fprintf(stderr, "sgx_drawbench: %s: %u draws, %u recorded\n", scene_names[sc], draws,
                 recorded);
         fails++;
      }
   }
   if (quick) {
      unsigned compiles_nodyn = 0;

      fails += check_spec_patch(&bb, false, &compiles_nodyn);
      fails += check_spec_patch(&bb, true, &compiles_nodyn);
      fails += check_vfetch(&bb);
      fails += check_index_bounds(&bb);
      fails += check_tex_bases(&bb);
      fails += check_cache_key(&bb);
      fails += check_discard_patch(&bb);
      fails += check_polygon_mode(&bb);
      fails += check_border(&bb);
      fails += check_stored_depth(&bb);
      fails += check_depth_copies(&bb);
      fails += check_clip_planes(&bb);
      fails += check_stipple(&bb);
      fails += check_slices(&bb);
   }
   return fails ? 1 : 0;
}
