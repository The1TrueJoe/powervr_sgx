/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The per-core paths. A path says how this driver runs a core: which compiler
 * backend makes its programs (the switch the gallium driver uses:
 * sgx_core.usse and sgx_core.host_tiled), how a compiled program becomes the
 * winsys's sgxws_prog, and how many vertex DMAs a draw has. Only the USSE2
 * path (the SGX544, and the SGX543 and SGX554 once they have core entries)
 * draws; the others are hooks that refuse, saying what they need
 * (docs/porting/vulkan-sgx544.md, "Other cores").
 */

#include <string.h>

#include "util/macros.h"
#include "util/u_math.h"
#include "util/u_debug.h"

#include "vk_format.h"

#include "sgx_compiler.h"
#include "sgx_tex544.h"

#include "sgxv_private.h"

/* the bits of one word of sgx_shader.in_mask */
#define SGXV_MASK_WORD_BITS 32u

/* ---- USSE2, the TA and the 3D (sgx_frame544_rec.c) ---- */

/* a pixel program's iterations when one set goes beside its sample (a varying, or the merged sample's
 * single iteration before it) */
#define SGXV_ITERS_ONE_BESIDE_SAMPLE 2u

/* a pixel program's samples, as the PDS runs them on the SGX544 (the gallium
 * driver's rules, sgx_program_usse2.c, in this driver's words): a sample merged
 * after plain F32 iterations, or samples alone or after one four-component
 * varying, each texel's registers in pa order */
static const char *
usse2_samples_unsupported(const struct sgx_shader *out)
{
   if (out->n_iters >= SGXV_ITERS_ONE_BESIDE_SAMPLE && out->iters[out->n_iters - 1].sample &&
       !out->iters[0].sample &&
       (out->n_iters > SGXV_ITERS_ONE_BESIDE_SAMPLE || out->dep_tex_read)) {
      unsigned pa = 0;

      if (out->n_iters - 1 > SGXWS_544_MERGED_ITERS_MAX)
         return "it iterates more than four sets beside a sample";
      for (unsigned k = 0; k + 1 < out->n_iters; k++) {
         const struct sgx_iter_info *it = &out->iters[k];

         if (it->sample || it->f16 || it->flat || it->pointcoord || it->proj ||
             it->pa != pa || it->regs != it->comps)
            return "it iterates beside a sample other than plain F32 sets in "
                   "pa order";
         pa += it->regs;
      }
      const struct sgx_iter_info *smp = &out->iters[out->n_iters - 1];

      if (smp->f16 || smp->flat || smp->pointcoord || smp->proj || smp->cube ||
          smp->pa != pa || smp->regs != SGX_TEXEL_F32_REGS)
         return "its sample beside the iterations is not a plain 2D read "
                "returning F32";
      return NULL;
   }
   const unsigned first = out->iters[0].sample ? 0 : 1;
   unsigned pa = 0;

   if (first) {
      const struct sgx_iter_info *v = &out->iters[0];

      if (out->n_iters != SGXV_ITERS_ONE_BESIDE_SAMPLE || v->flat || v->pointcoord || v->proj ||
          v->comps != SGXV_VEC4_COMPS || v->pa ||
          (v->regs != SGXV_VEC4_COMPS && !(v->f16 && v->regs == SGX_TEXEL_F16_REGS)))
         return "it samples beside varyings other than one four-component "
                "varying";
      pa = v->regs;
   }
   if (out->n_iters - first > SGXWS_544_SAMPLES_MAX)
      return "it samples more textures than the pixel task's two";
   for (unsigned k = first; k < out->n_iters; k++) {
      const struct sgx_iter_info *it = &out->iters[k];

      if (!it->sample || it->f16 || it->flat || it->pointcoord || it->proj ||
          (it->regs != 1 && it->regs != SGX_TEXEL_F16_REGS &&
           it->regs != SGX_TEXEL_F32_REGS) ||
          it->pa != pa + it->regs * (k - first))
         return "it mixes a texture sample with other iterations, or projects";
   }
   return NULL;
}

/* what a USSE2 program may use on this path today: the same rules as the
 * gallium driver's (sgx_program_usse2.c usse2_unsupported), cut to what this
 * driver has run */
static const char *
usse2_unsupported(const struct sgx_shader *out, bool vertex)
{
   if (out->n_consts || (out->sa_slots && !out->spill_sa) || out->mem_dwords ||
       out->n_dep_states)
      return "it reads constants through SA or memory (uniforms are immediates)";
   if (out->code1 || out->n_code1)
      return "it runs in two phases";
   if (vertex) {
      if (out->n_clip)
         return "it writes clip distances";
      for (unsigned k = SGXWS_544_ITERS_MAX; k < SGX_MAX_SETS; k++)
         if (out->set_comps[k])
            return "it writes more sets than the TA's state describes";
      /* (no SGX544 TA set size for one component is known: sgx_program.c) */
      for (unsigned k = 0; k < SGXWS_544_ITERS_MAX && k < SGX_MAX_SETS; k++)
         if (out->set_comps[k] == 1)
            return "it writes a one-component set";
      return NULL;
   }
   if (out->discards && !out->phase1)
      return "it discards without the two-phase kill";
   if (out->n_iters &&
       (out->iters[0].sample || out->iters[out->n_iters - 1].sample))
      return usse2_samples_unsupported(out);
   if (out->n_iters > SGXWS_544_PIXEL_ITERS_MAX)
      return "it iterates more sets than a pixel task does";
   for (unsigned k = 0, pa = 0; k < out->n_iters; k++) {
      const struct sgx_iter_info *it = &out->iters[k];

      if (it->sample || it->f16 || it->pointcoord || it->proj)
         return "it iterates other than plain F32 sets";
      if (it->pa != pa || it->regs != it->comps)
         return "its iterations are not in pa order";
      pa += it->regs;
   }
   return NULL;
}

/* a dependent read's pairs and texels past the iterations, and the state
 * words the draw's secondary writes to sa (the compiler's, for the words the
 * program was made with) */
static void
usse2_dep_reads(const struct sgx_shader *out, struct sgxws_prog *prog)
{
   if (!out->dep_tex_read)
      return;
   prog->pa544 = out->n_pa;
   prog->n_sa544 = MIN2(out->n_dep_sa, SGXWS_544_SA_MAX);
   prog->sa544_base = out->dep_sa_base;
   memcpy(prog->sa544, out->dep_sa, MIN2(sizeof(prog->sa544), sizeof(out->dep_sa)));
   memcpy(prog->sa544_unit, out->dep_read_unit, sizeof(prog->sa544_unit));
}

static bool
usse2_finish(struct sgxv_device *dev, const struct sgx_shader *out, bool vertex,
             const uint32_t *values, unsigned n_values, struct sgxws_prog *prog,
             const char **why)
{
   /* (the compiler's two-phase program: the kill at the first's end) */
   const bool kills = !vertex && out->discards;

   *why = usse2_unsupported(out, vertex);
   if (*why)
      return false;
   memset(prog, 0, sizeof(*prog));
   simple_mtx_lock(&dev->pdev->ws_lock);
   prog->code =
      sgxws_upload_usse2(dev->code_ctx, vertex, out->code, out->n_code,
                         out->n_out_regs, kills ? out->phase1 : 0, &prog->code_fprint);
   simple_mtx_unlock(&dev->pdev->ws_lock);
   if (!prog->code) {
      *why = "its code doesn't fit the code heap";
      return false;
   }
   prog->vertex = vertex;
   prog->temps = out->n_temps;
   if (vertex) {
      /* attribute slot k a vec4 in pa4k-pa4k+3 (the layout's place,
       * sgxv_pipeline.c); outputs o0-o3 the position, then the sets in order */
      unsigned slots = 0;

      for (unsigned k = 0; k < ARRAY_SIZE(out->in_mask); k++)
         for (unsigned b = 0; b < SGXV_MASK_WORD_BITS; b++)
            if (out->in_mask[k] & BITFIELD_BIT(b))
               slots = MAX2(
                  slots, (k * SGXV_MASK_WORD_BITS + b) / SGXV_VEC4_COMPS + 1);
      prog->in_dwords = prog->attr_dwords = SGXV_VEC4_COMPS * MAX2(slots, 1);
      prog->out_dwords = out->n_out_regs;
      prog->point_size = out->point_size;
      for (unsigned k = 0; k < SGX_MAX_SETS && k < SGXWS_544_ITERS_MAX; k++)
         prog->set_comps544[k] = out->set_comps[k];
      return true;
   }
   if (out->n_iters &&
       (out->iters[0].sample || out->iters[out->n_iters - 1].sample)) {
      /* the samples the PDS performs, after the varyings it iterates first */
      unsigned first = 0;

      while (first < out->n_iters && !out->iters[first].sample)
         first++;
      prog->n_iter544 = first;
      for (unsigned k = 0; k < first; k++)
         prog->iter544[k] = (struct sgxws_iter544){
            out->iters[k].set, out->iters[k].comps, out->iters[k].f16};
      prog->n_sample544 = out->n_iters - first;
      for (unsigned k = first; k < out->n_iters; k++)
         prog->sample544[k - first] = (struct sgxws_sample544){
            .set = out->iters[k].set,
            .unit = out->iters[k].sampler,
            .proj = out->iters[k].proj,
            .cube = out->iters[k].cube,
            .regs = out->iters[k].regs,
         };
   } else {
      /* the sets the PDS iterates, in pa order */
      prog->n_iter544 = out->n_iters;
      for (unsigned k = 0; k < out->n_iters; k++)
         prog->iter544[k] =
            (struct sgxws_iter544){out->iters[k].set, out->iters[k].comps};
   }
   usse2_dep_reads(out, prog);
   prog->kill544 = kills;
   prog->kill_sa544 = kills ? out->kill_sa : 0;
   /* FragDepth: depthf in the kill's place, the draw in the depth feedback pass type */
   prog->depth544 = !vertex && out->writes_depth;
   /* a spilling program's scratch base and size, for the draw's secondary; its slot key's base is a
    * pa register past the rest, which the window covers */
   if (vertex) {
      /* a spilling vertex program's scratch is the device's, its address in the words
       * (sgx_compile_options.vertex_spill_base) */
      if (out->spill_dwords &&
          (uint64_t)out->spill_slot_bytes * sgx_core_spill_local_slots(dev->pdev->core) >
             sgxv_vertex_spill_bytes(dev)) {
         *why = "its spill slots are past the vertex scratch";
         return false;
      }
   } else {
      prog->spill_sa544 = out->spill_sa;
      prog->spill_dwords544 = out->spill_dwords;
      prog->spill_slot_bytes544 = out->spill_slot_bytes;
   }
   if (!vertex && out->spill_slot_bytes) {
      /* the scratch's slots (sgx_core_spill_local_slots(), as the gallium driver's) */
      prog->spill_keys544 = sgx_core_spill_local_slots(dev->pdev->core);
      prog->pa544 = MAX2(prog->pa544, out->n_pa);
   }
   /* the program's own sa values (its literals), for the draw's secondary, and
    * its hoisted uniform expressions evaluated with the values it was made for */
   prog->n_xsa544 = MIN2(out->n_sec_sa, SGXWS_544_SA_MAX);
   for (unsigned k = 0; k < prog->n_xsa544; k++) {
      prog->xsa544[k] = out->sec_sa[k];
      prog->xsa544_reg[k] = out->sec_sa_reg[k];
   }
   if (out->n_hoist) {
      uint32_t vals[SGX_HOIST_NODES_MAX];

      if (!sgx_hoist_eval(out->hoist, out->n_hoist, values, n_values, vals)) {
         *why = "its hoisted uniform expressions don't evaluate";
         sgxws_code_free(dev->code_ctx, prog->code);
         prog->code = 0;
         return false;
      }
      for (unsigned k = 0; k < prog->n_xsa544; k++)
         if (out->sec_sa_node[k] >= 0 &&
             (unsigned)out->sec_sa_node[k] < out->n_hoist)
            prog->xsa544[k] = vals[out->sec_sa_node[k]];
   }
   return true;
}

/* a spilling vertex program's scratch: every slot of the largest size */
uint32_t
sgxv_vertex_spill_bytes(const struct sgxv_device *dev)
{
   return sgx_core_spill_local_slots(dev->pdev->core) * SGX_VERTEX_SPILL_SLOT_BYTES_MAX;
}

/*
 * Whether a vertex program past its window spills (sgx_compile_options.vertex_spill_base): only with
 * SGXV_VERTEX_SPILL=1, and then on a part of one core (also on MP parts with SGXV_VERTEX_SPILL_MP=1).
 * On the Fire's single-core SGX544 the pcoffset and constant-offset clamp_to_border vertex cases drew
 * right spilled, but a spilled vertex_input program (out_of_order binding_one_to_many uvec3.mat3.mat4)
 * hung the TA there and the microkernel did not restart; on the A31 (MP2) and the S4 (MP3) the
 * pcoffset programs drew wrong (vk9g README). Those were TA hangs too, which the kernel reset there
 * ("TA finish timed out on every core", the frame lost), also with g21 (the task's slot) in the
 * region key; every region and 32 slots in each were written (vk10g README). Off, such a program is
 * refused at compile time. A
 * kernel that reports no core count is taken as the winsys does (sgx544_dev_cores: two)
 */
bool
sgxv_vertex_spills(const struct sgxv_device *dev)
{
   const uint32_t cores = dev->pdev->info.num_cores;

   if (!dev->pdev->sgx_path->usse2 || !debug_get_bool_option("SGXV_VERTEX_SPILL", false))
      return false;
   return cores == SGXV_VERTEX_SPILL_CORES_MAX || debug_get_bool_option("SGXV_VERTEX_SPILL_MP", false);
}

/* the gallium driver's defaults for a USSE2 core (sgx_program.c): uniforms as
 * immediates, a constant color packed by the compiler, the PDS sample merged
 * into the last iteration, the pixel program's literals and uniform
 * expressions in the secondary's sa, and its spilling (sgx2-spilling.md) */
static void
usse2_compile_options(struct sgx_compile_options *o, bool vertex)
{
   o->uniform_immediates = true;
   o->cheap_color = true;
   o->pds_sample_merge = !vertex;
   o->sec_sa = o->hoist_uniforms = !vertex;
   /* (a buffer's address too, so a draw with another buffer bound draws with the same program:
    * sgxv_pipeline.c learn_hoisted) */
   o->hoist_int_uniforms = !vertex;
   o->spill = !vertex;
}

/* a render's background load of its own target (sgx_tex544.c, the gallium
 * driver's) */
static bool
usse2_target_load_words(VkFormat format, uint32_t w, uint32_t h, uint32_t va,
                        uint32_t pitch, uint32_t t[4])
{
   return sgx544_tex_target_words(vk_format_to_pipe_format(format), w, h, va,
                                  pitch, t);
}

static const struct sgxv_path path_usse2 = {
   .name = "USSE2, TA and 3D",
   .vertex_fetches = SGXWS_544_FETCHES_MAX,
   .usse2 = true,
   .compile_options = usse2_compile_options,
   .finish_shader = usse2_finish,
   .target_load_words = usse2_target_load_words,
   .render_targets = 1u + SGXWS_TARGETS_ALSO_MAX,
};

/* ---- the hooks for the others ---- */

static bool
refuse_finish(struct sgxv_device *dev, const struct sgx_shader *out,
              bool vertex, const uint32_t *values, unsigned n_values,
              struct sgxws_prog *prog, const char **why)
{
   *why = sgxv_path_for(dev->pdev->core)->not_yet;
   return false;
}

/* USSE1 with the TA (the SGX545): the compiler and the winsys run it for GL;
 * what this driver lacks is the USSE1 program's finish (the USP layout, its
 * constants in SA, the phases: sgx_program.c), which is the gallium driver's
 * and not shared yet */
static const struct sgxv_path path_usse1 = {
   .name = "USSE1, TA and 3D",
   .not_yet =
      "the USSE1 program finish (sgx_program.c) is not shared with this driver yet",
   .vertex_fetches = SGXWS_MAX_FETCH,
   .finish_shader = refuse_finish,
};

/* host-tiled (the SGX530): frames binned on the CPU (sgxws_ht_*), not
 * sgxws_draw */
static const struct sgxv_path path_host_tiled = {
   .name = "USSE1, host-tiled",
   .not_yet =
      "host-tiled frames (sgxws_ht_tri_prog) are not driven by this driver yet",
   .vertex_fetches = 0,
   .finish_shader = refuse_finish,
};

const struct sgxv_path *
sgxv_path_for(const struct sgx_core *core)
{
   if (core->host_tiled)
      return &path_host_tiled;
   return core->usse == SGX_USSE2 ? &path_usse2 : &path_usse1;
}
