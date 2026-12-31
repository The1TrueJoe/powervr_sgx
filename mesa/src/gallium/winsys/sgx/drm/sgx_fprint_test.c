/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * SGX_DEBUG=fprint on the SGX544 winsys recorder, without a GPU: a fake
 * backend gives every buffer a different address between two runs, and the
 * same draw's fingerprint must stay the same.  Changing a shader word, a
 * state field, a texture word, a vertex or an index must change it, and
 * SGX_DEBUG=nosubmit must build and hash without calling kick or waiting.
 *
 * The same backend checks a frame of many draws: every draw in one draw
 * kick's stream, in order, each naming its own indices and vertices; with
 * fixed rings a frame past them is split into renders that hold every draw;
 * a draw past what a frame holds is refused with an error.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sgx_fprint.h"
#include "sgx_frame.h"
#include "sgx_tex544.h"

static int failures;

#define CHECK(cond, ...)                                                                   \
   do {                                                                                    \
      if (!(cond)) {                                                                       \
         printf("FAIL %s:%d: ", __func__, __LINE__);                                       \
         printf(__VA_ARGS__);                                                              \
         printf("\n");                                                                     \
         failures++;                                                                       \
      }                                                                                    \
   } while (0)

/* the buffers a fake device has, for reading words back by address */
#define FAKE_BOS_MAX 4096u

struct fake_bo_rec {
   uint32_t va, size;
   uint32_t *map;
};

struct fake_dev {
   struct sgxws_dev base;
   uint32_t next_va[16];
   unsigned kicks, waits;
   struct fake_bo_rec bos[FAKE_BOS_MAX];
   unsigned n_bos;
   uint32_t last_attribs; /* the last bo_alloc's attributes */
   /* called at each kick, with the frame built */
   void (*on_kick)(struct fake_dev *fd, struct sgxws_ctx *c);
};

/* the CPU view of bytes at a device address, NULL if no buffer holds them */
static void *
fake_ptr(struct fake_dev *fd, uint32_t va, uint32_t bytes)
{
   for (unsigned i = 0; i < fd->n_bos; i++)
      if (fd->bos[i].map && va >= fd->bos[i].va &&
          va - fd->bos[i].va + bytes <= fd->bos[i].size)
         return (char *)fd->bos[i].map + (va - fd->bos[i].va);
   return NULL;
}

static const struct sgxws_kif fake_kif;

static uint32_t
align_up(uint32_t v, uint32_t align)
{
   return (v + align - 1) & ~(align - 1);
}

static int
fake_bo_alloc(struct sgxws_dev *d, struct sgxws_bo *bo, enum sgx_heap heap,
              uint32_t attribs, uint32_t size, uint32_t align)
{
   struct fake_dev *fd = (struct fake_dev *)d;
   struct sgxws_bo_impl *impl = calloc(1, sizeof(*impl));
   uint32_t a = align < 0x1000 ? 0x1000 : align;
   uint32_t sz = align_up(size ? size : 4, 0x1000);
   uint32_t va = align_up(fd->next_va[heap], a);

   fd->last_attribs = attribs;
   if (!impl)
      return -1;
   fd->next_va[heap] = va + sz;
   impl->kif = &fake_kif;
   impl->size = sz;
   bo->va = va;
   bo->map = calloc(1, sz);
   if (!bo->map) {
      free(impl);
      return -1;
   }
   bo->impl = impl;
   if (fd->n_bos < FAKE_BOS_MAX)
      fd->bos[fd->n_bos++] = (struct fake_bo_rec){bo->va, sz, bo->map};
   return 0;
}

static void
fake_bo_free(struct sgxws_dev *d, struct sgxws_bo *bo)
{
   struct fake_dev *fd = (struct fake_dev *)d;

   if (!bo->impl)
      return;
   for (unsigned i = 0; i < fd->n_bos; i++)
      if (fd->bos[i].map == bo->map)
         fd->bos[i].map = NULL;
   free(bo->map);
   free(bo->impl);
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
   struct fake_dev *fd = (struct fake_dev *)c->dev;

   (void)seq;
   fd->kicks++;
   if (fd->on_kick)
      fd->on_kick(fd, c);
   return 0;
}

static int
fake_wait_seq(struct sgxws_ctx *c, uint32_t seq, unsigned timeout_ms)
{
   struct fake_dev *fd = (struct fake_dev *)c->dev;

   (void)seq;
   (void)timeout_ms;
   fd->waits++;
   return 0;
}

static void
fake_dev_destroy(struct sgxws_dev *d)
{
   (void)d;
}

static const struct sgxws_kif fake_kif = {
   .name = "fake",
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

/* the backend's entry point sgxws_dev_create refers to; never called here */
int
sgxws_powervr_sgx_dev_create(int fd, const struct sgxws_dev_options *opts,
                             struct sgxws_dev **d)
{
   (void)fd;
   (void)opts;
   (void)d;
   return -ENODEV;
}

static const struct sgx_core fake_core = {
   .name = "fake SGX544",
   .id = 0x0119,
   .rev_min = 0x00010105,
   .rev_max = 0x00010105,
   .usse = SGX_USSE2,
   .host_tiled = false,
   .dma_chunk_dwords = 16,
   .rt_max_samples = 1,
};

#define FAKE_SLOTS          2u
#define FAKE_WINDOW_LOG2    19u
#define FAKE_VTX_BASE_INDEX 10u
#define FAKE_TARGET_W       64u
#define FAKE_TARGET_H       64u
#define FAKE_TARGET_STRIDE  64u

static void
fake_dev_init(struct fake_dev *fd, unsigned variant, bool nosubmit)
{
   static const uint32_t bases[16] = {
      [SGX_HEAP_GENERAL] = 0x30000000u,
      [SGX_HEAP_TADATA] = 0x30100000u,
      [SGX_HEAP_KDATA] = 0x30200000u,
      [SGX_HEAP_PIXSHADER] = 0x37000000u,
      [SGX_HEAP_VTXSHADER] = 0x38000000u,
      [SGX_HEAP_PDSPIXEL] = 0x2e000000u,
      [SGX_HEAP_PDSVERTEX] = 0x2e800000u,
      [SGX_HEAP_SYNC] = 0x30300000u,
      [SGX_HEAP_3DPARAMS] = 0x30400000u,
      [SGX_HEAP_TEXTURE] = 0xf0000000u,
   };

   memset(fd, 0, sizeof(*fd));
   fd->base.kif = &fake_kif;
   fd->base.core = &fake_core;
   fd->base.slots = FAKE_SLOTS;
   fd->base.grow_rings = false;
   fd->base.fprint = true;
   fd->base.nosubmit = nosubmit;
   fd->base.info.rt_max_samples = 1;
   fd->base.usse_window_log2 = FAKE_WINDOW_LOG2;
   fd->base.usse_base_index[0] = 0;
   fd->base.usse_base_index[1] = FAKE_VTX_BASE_INDEX;
   for (unsigned h = 0; h < 16; h++) {
      uint32_t off = variant ? 0x400000u : 0x1000u;

      fd->base.heap_base[h] = bases[h];
      if (h == SGX_HEAP_PIXSHADER || h == SGX_HEAP_VTXSHADER)
         off = variant ? 0x20000u : 0x10000u;
      fd->next_va[h] = bases[h] + off;
   }
}

struct draw_params {
   uint32_t target_va;
   uint32_t tex[SGX544_TEX_WORDS_PER_SAMPLE];
   uint64_t vs_code[1];
   uint64_t fs_code[2];
   uint32_t vertex_word;
   uint16_t indices[3];
   bool indexed;
   uint32_t color_mask;
   float vp_scale0;
   uint32_t depth_func;
   uint32_t clear_argb;
   bool clear;
   bool depth_clear_only; /* the clear writes depth alone (a shadow map's) */
   bool no_color;        /* the target's color is the driver's own (sgxws_target.no_color) */
   bool sample;
   uint32_t sample_tex[SGX544_TEX_WORDS_PER_SAMPLE];
   uint64_t tex_fprint;
   bool spill;
   uint32_t spill_sa, spill_dwords, spill_slot, spill_keys;
};

static void
params_default(struct draw_params *p)
{
   memset(p, 0, sizeof(*p));
   p->target_va = 0x10200000u;
   p->tex[0] = 0x1000u;
   p->tex[1] = 0x2000u;
   p->tex[2] = 0x10100000u;
   p->tex[3] = 0x3000u;
   p->vs_code[0] = 0x1111111122222222ull;
   p->fs_code[0] = 0x3333333344444444ull;
   p->fs_code[1] = 0x5555555566666666ull;
   p->vertex_word = 0x3f000000u;
   p->indices[0] = 0;
   p->indices[1] = 1;
   p->indices[2] = 2;
   p->color_mask = 0xf;
   p->vp_scale0 = 32.0f;
   p->depth_func = SGXWS_LESS;
   p->clear_argb = 0xff00ff00u;
}

struct run_result {
   uint64_t hash;
   unsigned n_fprints;
   unsigned kicks, waits;
   unsigned done_seq, kicks_seq;
   int wait_rc;
};

static void
run_draw(const struct draw_params *p, unsigned variant, bool nosubmit,
         struct run_result *out)
{
   struct fake_dev fd;
   struct sgxws_ctx *c;
   struct sgxws_rt *rt;
   struct sgxws_target t = {0};
   struct sgxws_prog vs = {0}, fs = {0};
   struct sgxws_state st = {0};
   struct sgxws_draw d = {0};
   float v1x;
   float verts[3][4] = {
      {0.0f, 0.0f, 0.5f, 1.0f},
      {0.0f, 0.0f, 0.5f, 1.0f},
      {0.0f, 1.0f, 0.5f, 1.0f},
   };
   uint32_t zero[1] = {0};
   uint32_t sample_tex[1][SGX544_TEX_WORDS_PER_SAMPLE];
   uint64_t sample_fprint[1] = {0};

   memset(out, 0, sizeof(*out));
   memcpy(&v1x, &p->vertex_word, sizeof(v1x));
   verts[1][0] = v1x;
   fake_dev_init(&fd, variant, nosubmit);
   c = sgxws_ctx_create(&fd.base, 0);
   CHECK(c != NULL, "ctx create");
   if (!c)
      return;
   rt = sgxws_rt_create(c, FAKE_TARGET_W, FAKE_TARGET_H);
   CHECK(rt != NULL, "rt create");
   if (!rt) {
      sgxws_ctx_destroy(c);
      return;
   }
   t.va = p->target_va;
   t.stride = FAKE_TARGET_STRIDE;
   t.pbe_format = 0;
   t.t1_format = 0x0cu;
   t.t1_layout = 6;
   t.samples = 1;
   t.no_color = p->no_color;
   memcpy(t.tex544, p->tex, sizeof(t.tex544));

   vs.vertex = true;
   vs.temps = 4;
   vs.attr_dwords = 4;
   vs.out_dwords = 4;
   vs.code = sgxws_upload_usse2(c, true, p->vs_code, 1, 4, 0, &vs.code_fprint);
   fs.vertex = false;
   fs.temps = 4;
   if (p->spill) {
      fs.spill_sa544 = p->spill_sa;
      fs.spill_dwords544 = p->spill_dwords;
      fs.spill_slot_bytes544 = p->spill_slot;
      fs.spill_keys544 = p->spill_keys;
   }
   if (p->sample) {
      fs.n_sample544 = 1;
      fs.sample544[0] = (struct sgxws_sample544){.set = 0, .unit = 0, .regs = 1};
      memcpy(sample_tex[0], p->sample_tex, sizeof(sample_tex[0]));
      sample_fprint[0] = p->tex_fprint;
      vs.set_comps544[0] = 4;
   }
   fs.code = sgxws_upload_usse2(c, false, p->fs_code, 2, 0, 0, &fs.code_fprint);
   CHECK(vs.code && fs.code, "program upload");

   st.depth_func = p->depth_func;
   st.depth_write = true;
   st.cull = SGXWS_BACK;
   st.front_ccw = true;
   st.color_mask = p->color_mask;
   st.vp_scale[0] = p->vp_scale0;
   st.vp_scale[1] = 32.0f;
   st.vp_scale[2] = 0.5f;
   st.vp_translate[0] = 32.0f;
   st.vp_translate[1] = 32.0f;
   st.vp_translate[2] = 0.5f;
   st.clip = (struct sgxws_rect){0, 0, FAKE_TARGET_W, FAKE_TARGET_H};
   st.line_width = 1.0f;

   d.prim = SGXWS_TRIANGLES;
   d.count = 3;
   d.verts = (const uint32_t *)verts;
   d.indices = p->indexed ? p->indices : NULL;
   d.n_indices = p->indexed ? 3 : 0;
   d.vs = &vs;
   d.fs = &fs;
   d.state = &st;
   if (p->sample) {
      d.tex = (const uint32_t(*)[4])sample_tex;
      d.tex_fprint = sample_fprint;
   } else {
      d.tex = (const uint32_t(*)[4])&zero; /* unused: no PDS samples */
   }

   CHECK(sgxws_begin(c, rt, &t) == 0, "begin");
   if (p->clear) {
      const float rgba[4] = {
         (float)(p->clear_argb >> 16 & 0xff) / 255.0f,
         (float)(p->clear_argb >> 8 & 0xff) / 255.0f,
         (float)(p->clear_argb & 0xff) / 255.0f,
         (float)(p->clear_argb >> 24 & 0xff) / 255.0f,
      };

      CHECK(sgxws_clear(c, rgba, 0.5f, true, p->depth_clear_only ? 0 : 0xf, -1) == 0, "clear");
   }
   CHECK(sgxws_draw(c, &d) == 0, "draw");
   CHECK(sgxws_flush(c, 0) == 0, "flush");

   out->hash = c->last_fprint;
   out->n_fprints = c->n_fprints;
   out->kicks = fd.kicks;
   out->waits = fd.waits;
   out->done_seq = sgxws_done_seq(c);
   out->kicks_seq = c->kicks;
   out->wait_rc = sgxws_wait_idle(c, 2000);

   sgxws_rt_destroy(c, rt);
   sgxws_ctx_destroy(c);
}

static void
test_addresses_skipped(void)
{
   struct draw_params p = {0};
   struct run_result a, b;

   params_default(&p);
   run_draw(&p, 0, false, &a);
   run_draw(&p, 1, false, &b);
   CHECK(a.n_fprints == 1, "one job (draw): %u", a.n_fprints);
   CHECK(a.hash == b.hash, "addresses changed the hash: %016llx vs %016llx",
         (unsigned long long)a.hash, (unsigned long long)b.hash);
   printf("ok   addresses skipped (%016llx)\n", (unsigned long long)a.hash);
}

static void
test_shader_word_changes(void)
{
   struct draw_params p = {0}, q;
   struct run_result a, b;

   params_default(&p);
   run_draw(&p, 0, false, &a);
   q = p;
   q.fs_code[0] ^= 1;
   run_draw(&q, 0, false, &b);
   CHECK(a.hash != b.hash, "fragment word change did not change hash");
   q = p;
   q.vs_code[0] ^= 1;
   run_draw(&q, 0, false, &b);
   CHECK(a.hash != b.hash, "vertex word change did not change hash");
   printf("ok   shader words change the hash\n");
}

static void
test_state_changes(void)
{
   struct draw_params p = {0}, q;
   struct run_result a, b;

   params_default(&p);
   run_draw(&p, 0, false, &a);
   q = p;
   q.vp_scale0 = 16.0f;
   run_draw(&q, 0, false, &b);
   CHECK(a.hash != b.hash, "viewport change did not change hash");
   q = p;
   q.depth_func = SGXWS_ALWAYS;
   run_draw(&q, 0, false, &b);
   CHECK(a.hash != b.hash, "depth state change did not change hash");
   q = p;
   q.color_mask = 0x7;
   run_draw(&q, 0, false, &b);
   CHECK(a.hash != b.hash, "color mask change did not change hash");
   printf("ok   state fields change the hash\n");
}

static void
test_texture_and_data_changes(void)
{
   struct draw_params p = {0}, q;
   struct run_result a, b;

   params_default(&p);
   run_draw(&p, 0, false, &a);
   q = p;
   q.tex[0] ^= 1; /* T0: format/filter, not the address */
   run_draw(&q, 0, false, &b);
   CHECK(a.hash != b.hash, "texture T0 change did not change hash");
   q = p;
   q.tex[SGX544_TEX_T2_INDEX] ^= 0x100000u; /* T2 is the base address */
   run_draw(&q, 0, false, &b);
   CHECK(a.hash == b.hash, "texture T2 address changed the hash");
   q = p;
   q.vertex_word ^= 1;
   run_draw(&q, 0, false, &b);
   CHECK(a.hash != b.hash, "vertex data change did not change hash");
   q = p;
   q.indexed = true;
   run_draw(&q, 0, false, &a);
   q.indices[1] = 2;
   q.indices[2] = 1;
   run_draw(&q, 0, false, &b);
   CHECK(a.hash != b.hash, "index data change did not change hash");
   printf("ok   texture words and vertex/index data change the hash\n");
}

static void
test_texture_content(void)
{
   enum { W = 8u, H = 8u };
   struct sgx544_tex_fmt f;
   uint8_t src_a[W * H * 4], src_b[W * H * 4];
   uint8_t dst_a[W * H * 4], dst_b[W * H * 4];
   struct draw_params p = {0}, q;
   struct run_result a, b;
   size_t bytes;

   CHECK(sgx544_tex_format(PIPE_FORMAT_R8G8B8A8_UNORM, &f), "format");
   for (unsigned i = 0; i < sizeof(src_a); i++)
      src_a[i] = (uint8_t)(i * 3 + 1);
   memcpy(src_b, src_a, sizeof(src_a));
   src_b[0] ^= 0xffu; /* one texel byte differs */
   bytes = sgx544_tex_level_bytes(&f, W, H);
   CHECK(bytes <= sizeof(dst_a), "encoded size %zu", bytes);
   memset(dst_a, 0, sizeof(dst_a));
   memset(dst_b, 0, sizeof(dst_b));
   sgx544_tex_encode_box(&f, W, H, dst_a, src_a, W * 4, 0, 0, W, H);
   sgx544_tex_encode_box(&f, W, H, dst_b, src_b, W * 4, 0, 0, W, H);
   CHECK(memcmp(dst_a, dst_b, bytes) != 0, "different texels encoded the same");

   params_default(&p);
   p.sample = true;
   p.sample_tex[0] = 0x1000u;
   p.sample_tex[1] = 0x2000u;
   p.sample_tex[2] = 0x3000u;
   p.sample_tex[3] = 0x4000u;
   p.tex_fprint = sgx_fprint_bytes(sgx_fprint_init(), dst_a, bytes);
   run_draw(&p, 0, false, &a);
   run_draw(&p, 1, false, &b);
   CHECK(a.hash == b.hash, "same texel bytes and words changed the hash with addresses");
   q = p;
   q.tex_fprint = sgx_fprint_bytes(sgx_fprint_init(), dst_b, bytes);
   run_draw(&q, 0, false, &b);
   CHECK(a.hash != b.hash, "different uploaded texel bytes did not change the hash");
   printf("ok   texture content hash changes with uploaded texel bytes\n");
}

static void
test_spill_hash(void)
{
   struct draw_params p = {0}, q;
   struct run_result a, b;

   params_default(&p);
   p.spill = true;
   p.spill_sa = 3;
   p.spill_dwords = 4;
   p.spill_slot = 8;
   p.spill_keys = 1;
   run_draw(&p, 0, false, &a);
   run_draw(&p, 1, false, &b);
   CHECK(a.hash == b.hash, "spill scratch address changed the hash");
   q = p;
   q.spill_slot = 16;
   run_draw(&q, 0, false, &b);
   CHECK(a.hash != b.hash, "spill slot size did not change the hash");
   q = p;
   q.spill_dwords = 8;
   run_draw(&q, 0, false, &b);
   CHECK(a.hash != b.hash, "spill dwords did not change the hash");
   q = p;
   q.spill_keys = 2;
   run_draw(&q, 0, false, &b);
   CHECK(a.hash != b.hash, "spill key count did not change the hash");
   q = p;
   q.spill_sa = 4;
   run_draw(&q, 0, false, &b);
   CHECK(a.hash != b.hash, "spill sa register did not change the hash");
   q = p;
   q.fs_code[0] ^= 1;
   run_draw(&q, 0, false, &b);
   CHECK(a.hash != b.hash, "spill program words did not change the hash");
   printf("ok   spill form and slot size change the hash, scratch address skipped\n");
}

static void
test_clear(void)
{
   struct draw_params p = {0}, q;
   struct run_result a, b;

   params_default(&p);
   p.clear = true;
   run_draw(&p, 0, false, &a);
   run_draw(&p, 1, false, &b);
   CHECK(a.n_fprints == 2, "clear and draw are two jobs: %u", a.n_fprints);
   CHECK(a.hash == b.hash, "clear+draw addresses changed the hash");
   q = p;
   q.clear_argb ^= 0x100u;
   run_draw(&q, 0, false, &b);
   CHECK(a.hash != b.hash, "clear color change did not change hash");
   printf("ok   clear job hashes\n");
}

/* a depth-only framebuffer renders into the driver's own color buffer (no_color): its
 * background needn't load that color and, with SGX_DEPTH_ONLY=2, the end-of-tile task
 * needn't store it.  0 is the old path: the same frame words as an ordinary target's */
static void
test_depth_only(void)
{
   struct draw_params p = {0}, q;
   struct run_result old, normal, none, nostore, dflt;

   params_default(&p);
   p.clear = true;
   p.depth_clear_only = true;
   p.color_mask = 0;
   setenv("SGX_DEPTH_ONLY", "0", 1);
   q = p;
   q.no_color = true;
   run_draw(&q, 0, false, &old);
   unsetenv("SGX_DEPTH_ONLY");
   run_draw(&p, 0, false, &normal);
   CHECK(old.n_fprints == normal.n_fprints && old.hash == normal.hash,
         "SGX_DEPTH_ONLY=0 differs from an ordinary target: %016llx vs %016llx",
         (unsigned long long)old.hash, (unsigned long long)normal.hash);
   q = p;
   q.no_color = true;
   setenv("SGX_DEPTH_ONLY", "1", 1);
   run_draw(&q, 0, false, &none);
   CHECK(none.kicks == 1 && none.waits == 0, "SGX_DEPTH_ONLY=1: %u kicks, %u waits",
         none.kicks, none.waits);
   CHECK(none.hash != old.hash, "SGX_DEPTH_ONLY=1 hashes as the old path");
   setenv("SGX_DEPTH_ONLY", "2", 1);
   run_draw(&q, 0, false, &nostore);
   CHECK(nostore.kicks == 1 && nostore.waits == 0, "SGX_DEPTH_ONLY=2: %u kicks, %u waits",
         nostore.kicks, nostore.waits);
   CHECK(nostore.hash != none.hash && nostore.hash != old.hash,
         "SGX_DEPTH_ONLY=2 hashes as another form");
   /* unset is the default form, 2 */
   unsetenv("SGX_DEPTH_ONLY");
   run_draw(&q, 0, false, &dflt);
   CHECK(dflt.hash == nostore.hash, "SGX_DEPTH_ONLY unset is not form 2");
   /* an ordinary target ignores the knob */
   setenv("SGX_DEPTH_ONLY", "2", 1);
   q = p;
   run_draw(&q, 0, false, &nostore);
   CHECK(nostore.hash == normal.hash, "SGX_DEPTH_ONLY=2 changed an ordinary target");
   unsetenv("SGX_DEPTH_ONLY");
   printf("ok   depth-only target: SGX_DEPTH_ONLY 0, 1, 2 and unset (2)\n");
}

/* a scanout buffer asks the kernel for contiguous memory; any other color buffer doesn't */
static void
test_scanout_contiguous(void)
{
   struct fake_dev fd;
   struct sgxws_bo rt = {0}, so = {0};

   fake_dev_init(&fd, 0, false);
   CHECK(!sgxws_bo_alloc(&fd.base, &rt, SGXWS_MEM_RENDER_TARGET, 4096, 0x1000), "render target");
   CHECK(!(fd.last_attribs & SGXWS_ATTRIBS_CONTIGUOUS_FLAG), "a render target asked for contiguous memory");
   CHECK(!sgxws_bo_alloc(&fd.base, &so, SGXWS_MEM_SCANOUT, 4096, 0x1000), "scanout buffer");
   CHECK(fd.last_attribs == (SGXWS_ATTRIBS_COLOR | SGXWS_ATTRIBS_CONTIGUOUS_FLAG),
         "a scanout buffer's attributes %#x", fd.last_attribs);
   printf("ok   scanout buffers ask for contiguous memory\n");
}

static void
test_nosubmit(void)
{
   struct draw_params p = {0};
   struct run_result real, a;

   params_default(&p);
   run_draw(&p, 0, false, &real);
   run_draw(&p, 0, true, &a);
   CHECK(a.kicks == 0, "nosubmit kicked %u times", a.kicks);
   CHECK(a.waits == 0, "nosubmit waited %u times", a.waits);
   CHECK(a.wait_rc == 0, "wait_idle returned %d", a.wait_rc);
   CHECK(a.done_seq == a.kicks_seq, "done_seq %u, kicks %u", a.done_seq, a.kicks_seq);
   CHECK(a.n_fprints == 1 && a.hash != 0, "nosubmit did not hash the job");
   CHECK(a.hash == real.hash && a.n_fprints == real.n_fprints,
         "nosubmit hash %016llx (%u), real %016llx (%u)",
         (unsigned long long)a.hash, a.n_fprints, (unsigned long long)real.hash,
         real.n_fprints);
   p.clear = true;
   run_draw(&p, 0, false, &real);
   run_draw(&p, 0, true, &a);
   CHECK(a.kicks == 0 && a.waits == 0, "nosubmit clear kicked or waited");
   CHECK(a.hash == real.hash && a.n_fprints == real.n_fprints,
         "nosubmit clear hash differs");
   printf("ok   nosubmit builds and hashes without a kick\n");
}


/* ---------------------------------------------------------- many draws */

/* a frame of more draws than the old fixed array held, a thousand, and the
 * most a probe sends */
#define MANY_DRAWS_PAST_OLD_CAP 129u
#define MANY_DRAWS_THOUSAND     1000u
#define MANY_DRAWS_PROBE_MAX    4096u
/* a frame that fixed rings can't hold in one render */
#define MANY_DRAWS_SPLIT        8192u
/* a draw of more vertices than a fixed ring's slot holds (16 bytes each) */
#define MANY_HUGE_VERTICES      0x20000u
#define MANY_VERTS_PER_DRAW     3u
#define MANY_ATTR_DWORDS        4u

/* what the kicks of a many-draw run held */
struct many_seen {
   unsigned kicks;     /* render jobs */
   unsigned draws;     /* draws found in their streams, in order */
   unsigned bad;       /* draws whose words or data were wrong */
   unsigned max_draws; /* the most draws one job held */
   unsigned bad_kicks; /* jobs whose stream wasn't one draw kick and a close */
};

static struct many_seen many_seen;
static const uint16_t many_idx[MANY_VERTS_PER_DRAW] = {0, 1, 2};

/* each draw's vertices carry its number as their x: the stream must name
 * them in the order drawn, each with its own indices */
static void
many_on_kick(struct fake_dev *fd, struct sgxws_ctx *c)
{
   const struct sgxws_sgx544_job *j = &c->sgx544_job;
   unsigned n = 0;

   many_seen.kicks++;
   if (j->n_kicks != SGX544_TA_KICKS_MAX ||
       (j->kicks[1] - j->kicks[0]) % (SGX544_TA_DRAW_HEAD_WORDS * 4)) {
      many_seen.bad_kicks++;
      return;
   }
   n = (j->kicks[1] - j->kicks[0]) / (SGX544_TA_DRAW_HEAD_WORDS * 4);
   for (unsigned i = 0; i < n; i++) {
      const uint32_t *w = fake_ptr(fd, j->kicks[0] + i * SGX544_TA_DRAW_HEAD_WORDS * 4,
                                   SGX544_TA_DRAW_HEAD_WORDS * 4);
      const uint32_t *draw = w ? w + SGX544_VDM_ENTRY_WORDS : NULL;
      const uint16_t *idx;
      const uint32_t *vpds;
      const float *v;

      if (!draw ||
          (draw[0] & ~SGX544_VDM_DRAW_W0_COUNT_MASK) != SGX544_VDM_DRAW_W0_RAW_TRIANGLES ||
          FIELD_GET(SGX544_VDM_DRAW_W0_COUNT_MASK, draw[0]) != MANY_VERTS_PER_DRAW) {
         many_seen.bad++;
         continue;
      }
      idx = fake_ptr(fd, draw[1], MANY_VERTS_PER_DRAW * sizeof(*idx));
      vpds = fake_ptr(fd, (draw[4] & SGX544_VDM_PDS_ADDR_MASK) * SGX544_VDM_PDS_ADDR_UNIT_BYTES,
                      sizeof(*vpds));
      v = vpds ? fake_ptr(fd, vpds[0], MANY_VERTS_PER_DRAW * MANY_ATTR_DWORDS * 4) : NULL;
      if (!idx || !v || idx[0] != 0 || idx[1] != 1 || idx[2] != 2 ||
          v[0] != (float)many_seen.draws || v[MANY_ATTR_DWORDS] != (float)many_seen.draws)
         many_seen.bad++;
      many_seen.draws++;
   }
   /* the closing kick: the terminate frame, then the end */
   const uint32_t *end = fake_ptr(fd, j->kicks[1] + SGX544_TA_TERM_FRAME_WORDS * 4, 4);

   if (!end || *end != SGX544_VDM_RAW_END)
      many_seen.bad_kicks++;
   many_seen.max_draws = MAX2(many_seen.max_draws, n);
}

/* n draws of one triangle each into a frame and its flush, rings growing or
 * fixed; the first draw huge_verts vertices if not 0. Each draw's result in
 * rc_first (the first draw's) and n_failed. */
static void
run_many(unsigned n, bool grow, unsigned huge_verts, int *rc_first, unsigned *n_failed)
{
   struct fake_dev *fd = calloc(1, sizeof(*fd));
   struct sgxws_ctx *c;
   struct sgxws_rt *rt;
   struct sgxws_target t = {0};
   struct sgxws_prog vs = {0}, fs = {0};
   struct sgxws_state st = {0};
   struct sgxws_draw d = {0};
   const uint64_t vs_code[1] = {0x1111111122222222ull};
   const uint64_t fs_code[2] = {0x3333333344444444ull, 0x5555555566666666ull};
   uint32_t zero[1] = {0};
   unsigned n_verts = MAX2(huge_verts, MANY_VERTS_PER_DRAW);
   float(*verts)[MANY_ATTR_DWORDS] = calloc(n_verts, sizeof(*verts));

   memset(&many_seen, 0, sizeof(many_seen));
   *n_failed = 0;
   *rc_first = 0;
   CHECK(fd && verts, "memory");
   if (!fd || !verts)
      goto out;
   fake_dev_init(fd, 0, false);
   fd->base.grow_rings = grow;
   fd->base.fprint = false;
   fd->on_kick = many_on_kick;
   c = sgxws_ctx_create(&fd->base, 0);
   CHECK(c != NULL, "ctx create");
   if (!c)
      goto out;
   rt = sgxws_rt_create(c, FAKE_TARGET_W, FAKE_TARGET_H);
   CHECK(rt != NULL, "rt create");
   t.va = 0x10200000u;
   t.stride = FAKE_TARGET_STRIDE;
   t.t1_format = 0x0cu;
   t.t1_layout = 6;
   t.samples = 1;
   t.tex544[0] = 0x1000u;
   t.tex544[1] = 0x2000u;
   t.tex544[2] = 0x10100000u;
   t.tex544[3] = 0x3000u;
   vs.vertex = true;
   vs.temps = 4;
   vs.attr_dwords = MANY_ATTR_DWORDS;
   vs.out_dwords = 4;
   vs.code = sgxws_upload_usse2(c, true, vs_code, 1, 4, 0, &vs.code_fprint);
   fs.temps = 4;
   fs.code = sgxws_upload_usse2(c, false, fs_code, 2, 0, 0, &fs.code_fprint);
   CHECK(vs.code && fs.code, "program upload");
   st.depth_func = SGXWS_ALWAYS;
   st.color_mask = 0xf;
   st.vp_scale[0] = st.vp_scale[1] = st.vp_translate[0] = st.vp_translate[1] = 32.0f;
   st.vp_scale[2] = st.vp_translate[2] = 0.5f;
   st.clip = (struct sgxws_rect){0, 0, FAKE_TARGET_W, FAKE_TARGET_H};
   st.line_width = 1.0f;
   d.prim = SGXWS_TRIANGLES;
   d.verts = (const uint32_t *)verts;
   d.vs = &vs;
   d.fs = &fs;
   d.state = &st;
   d.tex = (const uint32_t(*)[4])&zero;
   /* indexed: a huge draw's vertices are its range, its triangle one */
   d.indices = many_idx;
   d.n_indices = MANY_VERTS_PER_DRAW;

   if (rt && sgxws_begin(c, rt, &t) == 0) {
      const float rgba[4] = {0.0f, 0.0f, 1.0f, 1.0f};

      CHECK(sgxws_clear(c, rgba, 1.0f, true, 0xf, -1) == 0, "clear");
      for (unsigned i = 0, drawn = 0; i < n; i++) {
         int e;

         d.count = i == 0 && huge_verts ? huge_verts : MANY_VERTS_PER_DRAW;
         for (unsigned k = 0; k < MANY_VERTS_PER_DRAW; k++)
            verts[k][0] = (float)drawn;
         verts[2][1] = 1.0f;
         if ((e = sgxws_draw(c, &d)))
            (*n_failed)++;
         else
            drawn++;
         if (!i)
            *rc_first = e;
      }
      CHECK(sgxws_flush(c, 0) == 0, "flush");
   }
   if (rt)
      sgxws_rt_destroy(c, rt);
   sgxws_ctx_destroy(c);
out:
   free(verts);
   free(fd);
}

static void
test_many_draws(void)
{
   static const unsigned counts[] = {MANY_DRAWS_PAST_OLD_CAP, MANY_DRAWS_THOUSAND,
                                     MANY_DRAWS_PROBE_MAX};
   unsigned failed;
   int rc;

   for (unsigned k = 0; k < ARRAY_SIZE(counts); k++) {
      unsigned n = counts[k];

      run_many(n, true, 0, &rc, &failed);
      CHECK(failed == 0, "%u draws: %u refused", n, failed);
      CHECK(many_seen.kicks == 1, "%u draws: %u renders, not one", n, many_seen.kicks);
      CHECK(many_seen.draws == n && many_seen.bad == 0 && many_seen.bad_kicks == 0,
            "%u draws: %u in the stream, %u wrong, %u bad streams", n, many_seen.draws,
            many_seen.bad, many_seen.bad_kicks);
   }
   printf("ok   %u, %u and %u draws: one render, every draw in its stream\n",
          MANY_DRAWS_PAST_OLD_CAP, MANY_DRAWS_THOUSAND, MANY_DRAWS_PROBE_MAX);
}

static void
test_many_draws_split(void)
{
   unsigned failed;
   int rc;

   run_many(MANY_DRAWS_SPLIT, false, 0, &rc, &failed);
   CHECK(failed == 0, "fixed rings: %u draws refused", failed);
   CHECK(many_seen.kicks > 1, "fixed rings: %u draws in %u render", MANY_DRAWS_SPLIT,
         many_seen.kicks);
   CHECK(many_seen.draws == MANY_DRAWS_SPLIT && many_seen.bad == 0 && many_seen.bad_kicks == 0,
         "fixed rings: %u draws rendered, %u wrong, %u bad streams", many_seen.draws,
         many_seen.bad, many_seen.bad_kicks);
   printf("ok   fixed rings: %u draws split into %u renders (at most %u a render), none lost\n",
          MANY_DRAWS_SPLIT, many_seen.kicks, many_seen.max_draws);
   run_many(MANY_DRAWS_SPLIT, true, 0, &rc, &failed);
   CHECK(failed == 0 && many_seen.kicks == 1 && many_seen.draws == MANY_DRAWS_SPLIT &&
            many_seen.bad == 0,
         "growing rings: %u draws: %u refused, %u renders, %u drawn, %u wrong",
         MANY_DRAWS_SPLIT, failed, many_seen.kicks, many_seen.draws, many_seen.bad);
   printf("ok   growing rings: %u draws in one render\n", MANY_DRAWS_SPLIT);
}

static void
test_huge_draw(void)
{
   unsigned failed;
   int rc;

   /* fixed rings: the huge first draw is refused with an error, the rest drawn */
   run_many(MANY_DRAWS_PAST_OLD_CAP, false, MANY_HUGE_VERTICES, &rc, &failed);
   CHECK(rc == -E2BIG && failed == 1, "a huge draw: rc %d, %u refused", rc, failed);
   CHECK(many_seen.draws == MANY_DRAWS_PAST_OLD_CAP - 1 && many_seen.bad == 0,
         "after a refused draw: %u drawn, %u wrong", many_seen.draws, many_seen.bad);
   /* growing rings: it fits */
   run_many(MANY_DRAWS_PAST_OLD_CAP, true, MANY_HUGE_VERTICES, &rc, &failed);
   CHECK(rc == 0 && failed == 0, "a huge draw, growing rings: rc %d, %u refused", rc, failed);
   CHECK(many_seen.draws == MANY_DRAWS_PAST_OLD_CAP && many_seen.bad == 0,
         "a huge draw, growing rings: %u drawn, %u wrong", many_seen.draws, many_seen.bad);
   printf("ok   a draw past a frame's rings is refused with an error, not dropped\n");
}

/* Modecom RAM 895, a clear and a triangle. Exercise the Mesa encoder up
 * to the kick, using addresses different from the hardware capture. */
static void
check_ta531(struct fake_dev *fd, struct sgxws_ctx *c)
{
   const unsigned count = 3, packets = fd->kicks == 1 ? 1 : 10;
   unsigned end = 10 + packets * 6;
   const uint32_t *v = fake_ptr(fd, c->vdm_start, (end + 7) * 4);
   uint32_t pds = fd->base.heap_base[SGX_HEAP_PDSPIXEL];

   const uint32_t *event = fake_ptr(fd, c->pixev, 16 * 4);
   const uint32_t *pbe = event ? fake_ptr(fd, event[12], 5 * 4) : NULL;
   uint32_t target = fd->kicks == 1 ? 0x01846000 : 0x01847000;

   CHECK(pbe && pbe[3] == target && c->target.va == target,
         "PBE target at kick %u", fd->kicks);
   CHECK(v && !c->ht_job.region_headers && !c->ht_job.pb,
         "TA owns regions and parameters");
   if (!v)
      return;
   for (unsigned i = 0; i <= 8; i += 8) {
      CHECK((v[i] >> 29) == 2 && v[i + 1] == 0x0a022203, "state descriptor");
      CHECK(v[i + 2] == 0x81c00003 && v[i + 3] == c->idx &&
               v[i + 4] == 0x70000000 && v[i + 5] == 0x003fffff &&
               v[i + 7] == 0x05800102,
            "indexed draw");
      const uint32_t *u = fake_ptr(fd, pds + ((v[i] & 0x3ffffff) << 4), 11 * 4);
      const uint32_t *f = fake_ptr(fd, pds + (v[i + 6] << 4), 12 * 4);
      CHECK(u && u[1] == 0x0160000b && (u[4] & 0x200000) &&
               u[8] == 0x07000203 && u[9] == 0x07040305,
            "state PDS");
      CHECK(f && f[1] == 7 && f[2] == 32 && f[8] == 0x67800070 &&
               f[9] == 0x2f030343 && f[10] == 0x03040385 && f[11] == 0xaf000000,
            "eight word vertex fetch");
      const uint32_t *s = u ? fake_ptr(fd, u[0], 12 * 4) : NULL;
      CHECK(s && s[0] == 0xd4c3 && s[6] == 0x80000000 && !s[7] &&
               s[8] == 0x08001800 && s[9] == 0x10000 && !s[10] && !s[11],
            "MTE state");
   }
   for (unsigned i = 0; i < packets; i++) {
      const uint32_t *draw = v + 10 + 6 * i;
      const uint16_t *idx = fake_ptr(fd, draw[1], count * sizeof(*idx));
      CHECK(draw[0] == (0x81c00000 | count) && draw[4] == v[14] &&
               draw[5] == v[15] && !(draw[1] & 3) && idx,
            "packet %u", i);
      if (idx)
         for (unsigned j = 0; j < count; j++)
            CHECK(idx[j] == i * count + j, "packet %u index %u", i, j);
   }
   CHECK(v[end + 1] == 0x0400e100 && v[end + 3] == 0x0e024201 &&
            v[end + 5] == 0x0e022201 && v[end + 6] == 0xc0000000,
         "TA closure");
}

/* The offscreen pass in glmark2 Refract on a 1024x768 display. Check
 * the coordinates loaded by the actual VDM, including a color reload. */
static void
check_large531(struct fake_dev *fd, struct sgxws_ctx *c)
{
   const float corners[][2] = {{2048, 0}, {0, 1536}, {0, 0},
                               {0, 1536}, {2048, 0}, {2048, 1536}};
   bool load = fd->kicks == 4;
   unsigned stride = load ? 6 : 8;
   const uint32_t *v = fake_ptr(fd, c->vdm_start, 14 * 4);
   uint32_t pds = fd->base.heap_base[SGX_HEAP_PDSPIXEL];
   const uint32_t *f = v ? fake_ptr(fd, pds + (v[6] << 4), 12 * 4) : NULL;
   const float *a = f ? fake_ptr(fd, f[0], 6 * stride * 4) : NULL;

   CHECK(a && f[2] == 4 * stride && v[2] == 0x81c00003 && v[8] == 0x81c00003 &&
            v[9] == v[3] + 8 && v[12] == v[6],
         "two indexed clear triangles");
   if (!a)
      return;
   for (unsigned i = 0; i < 6; i++, a += stride) {
      CHECK(a[0] == corners[i][0] && a[1] == corners[i][1], "large vertex %u",
            i);
      if (load)
         CHECK(a[4] == a[0] / 2048 && a[5] == a[1] / 1536, "large UV %u", i);
   }
}

static void
test_ta531(void)
{
   struct fake_dev fd;
   struct sgxws_target t = {
      .va = 0x01846000,
      .stride = 32,
      .t1_format = 0x0c,
      .t1_layout = 6,
      .samples = 1,
   };
   const float bg[4] = {0, 0, 0.5f, 1};
   const float xyz[3][4] = {{4, 4, .5f, 1}, {12, 4, .5f, 1}, {8, 12, .5f, 1}};
   const float rgb[3][4] = {{0, 1, 0, 1}, {0, 1, 0, 1}, {0, 1, 0, 1}};

   fake_dev_init(&fd, 0, false);
   fd.base.fprint = false;
   fd.base.core = sgx_core_lookup(0x01160000, 0x00010100);
   fd.base.info.ta531 = true;
   fd.base.doutu_offset_bytes = true;
   fd.base.usse_window_log2 = 15;
   fd.on_kick = check_ta531;
   CHECK(fd.base.core, "SGX531 core");
   if (!fd.base.core)
      return;
   struct sgxws_ctx *c = sgxws_ctx_create(&fd.base, 0);
   CHECK(c, "SGX531 context");
   if (!c)
      return;
   struct sgxws_rt *rt = sgxws_rt_create(c, 16, 16);
   CHECK(rt, "SGX531 target");
   if (rt) {
      CHECK(!sgxws_begin(c, rt, &t), "SGX531 begin");
      CHECK(!sgxws_clear(c, bg, 1, true, 0xf, -1), "SGX531 clear");
      CHECK(!sgxws_ht_tri(c, xyz, rgb), "SGX531 triangle");
      /* A rotated buffer can share the dataset, but it starts a new frame. */
      CHECK(!sgxws_begin(c, rt, &t) && fd.kicks == 0,
            "continue the same frame");
      t.va += 0x1000;
      CHECK(!sgxws_begin(c, rt, &t) && fd.kicks == 1,
            "flush on color address change");
      CHECK(!sgxws_clear(c, bg, 1, true, 0xf, -1), "SGX531 second clear");
      for (unsigned i = 0; i < 10; i++)
         CHECK(!sgxws_ht_tri(c, xyz, rgb), "SGX531 triangle %u", i);
      CHECK(!sgxws_flush(c, 0) && fd.kicks == 2, "SGX531 ten triangles");
      sgxws_rt_destroy(c, rt);
   }

   fd.on_kick = check_large531;
   t.stride = 2048;
   rt = sgxws_rt_create(c, 2048, 1536);
   CHECK(rt, "large SGX531 target");
   if (rt) {
      for (unsigned i = 0; i < 2; i++) {
         CHECK(!sgxws_begin(c, rt, &t), "large begin");
         if (!i)
            CHECK(!sgxws_clear(c, bg, 1, true, 0xf, -1), "large clear");
         CHECK(!sgxws_ht_tri(c, xyz, rgb), "large triangle");
         CHECK(!sgxws_flush(c, 0) && fd.kicks == 3 + i, "large render %u", i);
      }
      sgxws_rt_destroy(c, rt);
   }
   sgxws_ctx_destroy(c);
   printf(
      "ok   SGX531 indexed draws, target rotation and large clears and loads\n");
}

int
main(void)
{
   test_ta531();
   test_addresses_skipped();
   test_shader_word_changes();
   test_state_changes();
   test_texture_and_data_changes();
   test_texture_content();
   test_spill_hash();
   test_clear();
   test_depth_only();
   test_scanout_contiguous();
   test_nosubmit();
   test_many_draws();
   test_many_draws_split();
   test_huge_draw();
   if (failures)
      printf("%d failed\n", failures);
   else
      printf("all passed\n");
   return failures ? 1 : 0;
}
