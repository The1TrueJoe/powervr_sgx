/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

#ifndef SGX_CONTEXT_H
#define SGX_CONTEXT_H

#include "pipe/p_context.h"
#include "pipe/p_state.h"
#include "util/list.h"
#include "util/slab.h"
#include "util/u_blitter.h"

#include "sgx_compiler.h"
#include "sgxws.h"

struct sgx_resource;
struct sgx_screen;
struct nir_shader;
struct sgx_varyings;

/* what a shader turned out to be (sgx_program.c) */
enum sgx_shader_kind {
   SGX_SHADER_UNSUPPORTED,
   SGX_SHADER_COMPILED,    /* by mesa/src/sgx/compiler */
   SGX_SHADER_VS_POSITION, /* gl_Position = attribute 0 */
   SGX_SHADER_FS_UNIFORM,  /* gl_FragColor = a vec4 uniform */
   SGX_SHADER_FS_CONSTANT, /* gl_FragColor = a constant */
   SGX_SHADER_FS_VARYING,  /* gl_FragColor = a vec4 varying (host-tiled only) */
   SGX_SHADER_FS_TEXTURE,  /* gl_FragColor = texture2D(s, a varying's xy),
                              or that times a vec4 varying (host-tiled only) */
};

/* a constant in secondary attributes: sa[base + slot] = constant buffer 0 float
 * k */
struct sgx_const {
   uint16_t k, slot, fmt,
      shift;     /* fmt: 1 f32, 2 F16 half at shift, 3 C10 channel at shift,
                  * 0x10 F16 half of the C10 value, 0x11 the literal `value`;
                  * slot 0xffff: in the memory block only */
   uint16_t mem; /* word of the constant memory block, 0 none */
   /* an integer (1) or boolean (2) uniform a float-integer program reads:
    * its word uploaded as (float)(int32_t)word, or 1.0 or 0.0 */
   uint8_t int_word;
   uint32_t value;
};

#define SGX_MAX_CONSTS 256 /* SA dwords of constants (sa127 ends them) */
/* a vertex program's uniforms, in vec4 (GL_MAX_VERTEX_UNIFORM_VECTORS), and
 * the 9 st keeps on top for lowered clip planes and point size: room for
 * Direct3D 9's 256 float constants and for skinning with 64 bones and
 * lights (librw's gl3 skin shader needs about 304, issue #5) */
#define SGX_MAX_VS_UNIFORMS 384
#define SGX_MAX_VS_CONST_DWORDS ((SGX_MAX_VS_UNIFORMS + 9) * 4)
/* a fragment program's uniforms, in vec4 (GL_MAX_FRAGMENT_UNIFORM_VECTORS):
 * GL 3.0's 1024 components (ES 3.0 asks 224 vec4), and the 1 st keeps on
 * top for the lowered alpha test (its 4 components come off the limit, so
 * the application's 256 stay) */
#define SGX_MAX_FS_UNIFORMS 256
#define SGX_MAX_FS_CONST_DWORDS ((SGX_MAX_FS_UNIFORMS + 1) * 4)
/* constants the driver fills: texture unit u's level-0 width and height at
 * SGX_K_TEXSIZE + 2u (st's textureSize, as its rectangle lookups scale by
 * it); past every uniform's number (a uniform is its dword in constant
 * buffer 0) */
#define SGX_K_TEXSIZE       2008
#define SGX_K_TEXSIZE_UNITS 16
/* the vertex constant the draw fills with gl_InstanceID, as a float
 * (sgx_program.c lower_instance_id) */
#define SGX_K_INSTANCE 2040
static_assert(SGX_K_TEXSIZE + 2 * SGX_K_TEXSIZE_UNITS <= SGX_K_INSTANCE,
              "the texture sizes overlap gl_InstanceID");
/* the vertex constant the draw fills with the polygon offset's constant term,
 * units * r, a float (the compiler's lower_poly_offset) */
#define SGX_K_POLYOFF 2041
/* 1 / the color buffer's width and height, floats: an R, G or B plane's
 * blend reads the alpha plane at the pixel (blend_plane, SGX_RT_ALPHA_UNIT) */
#define SGX_K_RT_SIZE 2042
/* the instance slots' address - 4, a raw word (the compiler's group_k:
 * quad_vote_any, a loop whose instances leave at different trips and that
 * has no bound) */
#define SGX_K_GROUP 2044
/* ARB_depth_clamp (sgx_program.c lower_dclamp_vs/_fs), two floats: the
 * vertex program's viewport z scale and translate, the fragment program's
 * depth range (min, max) */
#define SGX_K_DCLAMP 2045
/* the sampler unit that alpha plane is read through, past the API's */
#define SGX_RT_ALPHA_UNIT (PIPE_MAX_SAMPLERS - 1)
/* The driver's block of constant numbers for programs compiled with the
 * compiler's native integers (docs/GL3.md, "Crossing the driver/compiler
 * line"): unit u's base-level width, height and depth at SGX_K_SIZE + 3u,
 * gl_InstanceID at SGX_K_INSTANCE_INT, all raw integers; uniform block n's
 * GPU address at SGX_K_UBO + n */
#define SGX_K_SIZE         2048
#define SGX_K_SIZE_UNITS   16
static_assert(SGX_K_INSTANCE < SGX_K_POLYOFF && SGX_K_POLYOFF < SGX_K_SIZE,
              "the offset's constant is past gl_InstanceID");
static_assert(SGX_K_RT_SIZE + 2 <= SGX_K_GROUP && SGX_K_GROUP < SGX_K_SIZE,
              "the instance slots' address between them");
static_assert(SGX_K_GROUP < SGX_K_DCLAMP && SGX_K_DCLAMP + 2 <= SGX_K_SIZE,
              "the depth clamp's constants overlap the native-integer block");
static_assert(SGX_K_POLYOFF < SGX_K_RT_SIZE && SGX_K_RT_SIZE + 2 <= SGX_K_SIZE,
              "the color buffer's size overlaps the native-integer block");
#define SGX_K_INSTANCE_INT 2096
#define SGX_K_UBO          2104
#define SGX_UBO_BYTES      65536 /* a block's size, GL_MAX_UNIFORM_BLOCK_SIZE */
#define SGX_MAX_UBOS       12 /* load_ubo's blocks 0-11: constant buffers 1-12 */
/* varyings in memory (docs/GL3.md "Varyings past the ten sets"): the
 * draw piece's record block address at SGX_K_SPILL (both stages), then
 * corners A's and B's byte offsets from the provoking record (fragment), raw
 * words */
#define SGX_K_SPILL        2116
/* unit u's level count (textureQueryLevels, and the compiler's own level
 * choice for word-by-word fetches) at SGX_K_LEVELS + u, a raw integer */
#define SGX_K_LEVELS       2120
/* unit u's texture state for a 2D array's layers (sgx_program.c
 * lower_tex_array), raw words from SGX_K_TEXSTATE + 10u: T0-T3 for the
 * bound sampler, T0-T3 for a texelFetch, the bytes from one layer to the
 * next, the view's layer count. Filled for both stages (sgx_draw.c
 * fill_consts): a vertex shader samples an array too */
#define SGX_K_TEXSTATE     2136
#define SGX_K_TEXSTATE_N   10
/* transform feedback buffer b's capture address - 4 at SGX_K_XFB + b (the
 * compiler's xfb_k: st.a.d #i writes base + 4 * (i + 1)), a raw word */
#define SGX_K_XFB          2296
/* unit u's sampler LOD bias, MIN_LOD and MAX_LOD as floats at SGX_K_LOD +
 * 3u (lower_lod_ctl; past 2304, the 2D arrays' and transform feedback's) */
#define SGX_K_LOD       2304
#define SGX_K_LOD_UNITS 16
/* unit u's buffer texture: its first texel's GPU address at SGX_K_TBO + u, a
 * raw integer (sgx_program.c lower_tbo; its size in texels is SGX_K_SIZE +
 * 3u's width) */
#define SGX_K_TBO          2368
/* unit u's levels for a mipmapped view the TPU can't mipmap (an NPOT one:
 * sgx_tex_level_select), raw words from SGX_K_NPOT + 16u: T0, T1 and T3 of
 * its base level sampled alone, the view's last level counted from its base,
 * then each level's address (T2), from the base on (sgx_program.c
 * npot_levels) */
#define SGX_K_NPOT        2384
#define SGX_K_NPOT_N      16
#define SGX_K_NPOT_LEVELS 12
#define SGX_K_NPOT_UNITS  16
/* unit u's border color at SGX_K_BORDER + 4u, R, G, B, A: floats, or raw
 * integers for an integer view (sgx_program.c lower_border) */
#define SGX_K_BORDER       2640
#define SGX_K_BORDER_UNITS 16
/* and its LINEAR border weights' constants (lower_border): -w, 0.5 + w / 2
 * for s, then for t, w the base level's size */
#define SGX_K_BORDER_W     2704
/* a line draw's window clamp (sgx_program.c copy_line_inputs, the
 * compiler's lower_line_clamp): the NDC of window x 0 and 0.5, then of
 * window y, floats from the viewport */
#define SGX_K_LINE         2768
/* a geometry pass's words (sgx_nir_gs_pass): its corner records' address,
 * its slots' address, its first primitive (ctx->gs_words) */
#define SGX_K_GS           2772
/* a layered framebuffer's layer the geometry copy draw keeps, a raw integer
 * (sgx_gs_copy_opts.layer_k: the w of SGX_K_GS's vec4) */
#define SGX_K_LAYER (SGX_K_GS + 3)

/* the sample coverage emulation's floats (sgx_program.c lower_coverage): the
 * draw's sample mask, a float a bit of the emulated 2x2 lattice
 * (GL_SAMPLE_COVERAGE), and 1 when the fragment's alpha is to coverage
 * (GL_SAMPLE_ALPHA_TO_COVERAGE) (sgx_draw.c fill_consts) */
#define SGX_K_COVERAGE     2000

static_assert(SGX_MAX_VS_CONST_DWORDS <= SGX_K_COVERAGE,
              "the coverage constants are past every uniform");
static_assert(SGX_K_COVERAGE + 5 <= SGX_K_TEXSIZE,
              "and before the texture sizes");

static_assert(SGX_MAX_VS_CONST_DWORDS <= SGX_K_TEXSIZE,
              "the driver's constants are past every uniform");
static_assert(SGX_MAX_FS_CONST_DWORDS <= SGX_K_TEXSIZE,
              "in a fragment program too");
static_assert(SGX_K_UBO + SGX_MAX_UBOS <= SGX_K_SPILL &&
                 SGX_K_SPILL + 3 <= SGX_K_LEVELS,
              "the record block between the uniform blocks and the levels");
static_assert(SGX_K_LEVELS + SGX_K_SIZE_UNITS <= SGX_K_TEXSTATE,
              "a unit's level count before the array state");
static_assert(SGX_K_TEXSTATE + SGX_K_TEXSTATE_N * SGX_K_SIZE_UNITS <=
                 SGX_K_XFB,
              "the array state ends before the capture addresses");
static_assert(SGX_K_XFB + PIPE_MAX_SO_BUFFERS <= SGX_K_LOD,
              "the capture addresses end before the LOD controls");
static_assert(SGX_K_TBO + SGX_K_SIZE_UNITS <= SGX_MAX_CONST_K,
              "and under the compiler's limit");
static_assert(SGX_K_LOD + 3 * SGX_K_LOD_UNITS <= SGX_K_TBO,
              "the LOD controls end before the buffer textures");
static_assert(SGX_K_TBO + SGX_K_SIZE_UNITS <= SGX_K_NPOT &&
                 SGX_K_NPOT + SGX_K_NPOT_N * SGX_K_NPOT_UNITS <=
                    SGX_MAX_CONST_K &&
                 4 + SGX_K_NPOT_LEVELS <= SGX_K_NPOT_N,
              "the NPOT levels after the buffer textures, under the limit");
static_assert(SGX_K_NPOT + SGX_K_NPOT_N * SGX_K_NPOT_UNITS <= SGX_K_BORDER &&
                 SGX_K_BORDER + 4 * SGX_K_BORDER_UNITS <= SGX_K_BORDER_W &&
                 SGX_K_BORDER_W + 4 * SGX_K_BORDER_UNITS <= SGX_K_LINE &&
                 SGX_K_LINE + 4 <= SGX_K_GS &&
                 SGX_K_LAYER + 1 <= SGX_MAX_CONST_K && SGX_K_GS % 4 == 0,
              "the border colors and weights after the NPOT levels, then the "
              "line clamp, then the geometry pass's words, under the limit");

/* a fragment program's dependent samples, and their texture state blocks
 * (the compiler's sgx_sample_info.state: one per way a unit is read, 4 SA
 * dwords each, so no more than SA holds) */
#define SGX_MAX_DEP_SAMPLES SGX_MAX_SAMPLES
#define SGX_MAX_DEP_STATES 32

/* the fragment driver block's register that sets gl_FrontFacing's sense:
 * bit 0 clear when gallium's front_ccw is set (A/B against the DDK) */
#define SGX_SA_FRONT 5
/* a host-tiled program's set 0 is gl_PointCoord, the draw's (ht_point) */
#define SGX_HT_SLOT_PNTC 0xfe
/* and a set the draw fills with gl_FragCoord, iterated affine (ht_emit) */
#define SGX_HT_SLOT_FRAGCOORD 0xfd

struct draw_context;
struct draw_vertex_shader;
struct ht_stage;

struct sgx_gs_variant;

struct sgx_pipe_shader {
   struct nir_shader *nir;
   /* fragment: at least this many instructions a pixel (sgx_shader.px_cost) */
   uint32_t px_cost;
   uint32_t id; /* unique: a geometry variant's key (pointers are reused) */
   /* vertex, a geometry pass's (sgx_gs_for): the geometry shader's uniforms
    * start at this word (0: none) */
   uint16_t gs_ubase;
   /* and its uniform blocks from this one (gs_draw: the geometry stage's) */
   uint8_t gs_ubo_base;
   bool gs_pass;
   /* vertex: a geometry pass's copy program (its inputs are the slots) */
   bool gs_copy;
   /* and one that loads them by gl_VertexID (sgx_gs_copy_opts.load): a
    * gathered draw */
   bool gs_copy_ld;
   /* geometry: its passes for the vertex shaders it was drawn with */
   struct sgx_gs_variant *gs_variants;
   unsigned n_gs_variants;
   /* a host-tiled core's vertex shader (sgx_draw530.c): st's NIR, kept for
    * the draw module, and the draw module's shader from it */
   struct nir_shader *ht_nir;
   struct draw_vertex_shader *ht_dvs;
   /* and a compiled fragment program's: the winsys's record, and the VAR
    * slot each of its varying sets (four components) comes from */
   struct sgxws_ht_prog ht_prog;
   bool ht_compiled;   /* ht_prog runs it (a fixed kind's too) */
   const char *ht_why; /* else why not (ht_finish_fs) */
   int8_t ht_plane; /* with ht_prog.doutu1: a discard's depth plane's pa */
   uint8_t ht_slot[SGXWS_HT_MAX_SETS / 2]; /* 0xff none, SGX_HT_SLOT_PNTC, _FRAGCOORD */
   uint8_t ht_tex_unit[SGXWS_HT_MAX_SAMPLES]; /* ht_prog.tex[k]'s sampler unit */
   unsigned ht_n_sa; /* its SA words from SGXWS_HT_SA_BASE */
   enum sgx_shader_kind kind;
   unsigned
      ubo_offset; /* FS_UNIFORM: byte offset of the vec4 in constant buffer 0 */
   float color[4]; /* FS_CONSTANT */
   unsigned varying_loc; /* FS_VARYING: its gl_varying_slot */
   bool varying_flat;    /* FS_VARYING: flat-shaded */
   unsigned tex_unit;    /* FS_TEXTURE: the sampler; varying_loc the coordinates */
   int tex_color_loc;   /* FS_TEXTURE: the varying the texel is multiplied by, or -1 */
   /* COMPILED: */
   struct sgxws_prog prog;
   unsigned n_consts, const_dwords;
   struct sgx_const consts[SGX_MAX_CONST_MAP];
   /* constants past sa127 (the compiler's ld.a.d): a block of mem_dwords per
    * draw, its address + 512 * j in SA slot mem_base_slot[j] */
   unsigned mem_dwords, n_mem_bases;
   uint8_t mem_base_slot[SGX_MAX_MEM_BASES];
   unsigned n_attribs; /* vertex: attribute slots, 4 dwords each */
   /* vertex: gl_VertexID's attribute slot + 1 (0: not read), an input the
    * draw gathers itself (sgx_program.c lower_vertex_id), as a raw integer
    * under native integers, otherwise a float */
   unsigned vertex_id_slot;
   bool vertex_id_int;
   /* vertex: the fragment shader's gl_PrimitiveID as an input slot + 1 (0:
    * none), which flat_draw fills with each primitive's number
    * (sgx_program.c add_primitive_id), an integer as vertex_id_slot's */
   unsigned prim_id_slot;
   bool prim_id_int;
   /* vertex: reads gl_InstanceID (an instanced draw goes an instance at a
    * time, sgx_draw_vbo) */
   bool reads_instance_id;
   /* vertex: the attribute slots only flat outputs read, which the draw
    * takes from each primitive's provoking vertex (flat_only_inputs) */
   uint32_t flat_inputs;
   /* vertex: a slot's source slot + 1 when it is a copy of an input a flat
    * output reads (sgx_program.c copy_flat_inputs), else 0 */
   uint8_t flat_copy[16];
   /* vertex, a line draw's: flat_inputs are the copies the position reads,
    * taken from the line's other vertex, not the provoking one
    * (sgx_program.c copy_line_inputs) */
   bool line_ends;
   /* vertex: transform feedback's slot input (attribute slot + 1, 0: no
    * capture), which the draw fills with each captured vertex's number,
    * and the capture's dwords per vertex per buffer */
   unsigned xfb_slot;
   uint16_t xfb_stride[PIPE_MAX_SO_BUFFERS];
   /* fragment: the shader's code, kept for the blend variants (the color
    * epilogue is the blend, sgxws_blend) */
   uint64_t *code; /* with the dependent samples' smp put in */
   unsigned n_code, color_reg, temps;
   /* split around its discard (unless SGX_DEBUG=nophasesplit): code is phase 0
    * (the test), code1 phase 1 (the color, into pa<color_reg>) */
   uint64_t *code1;
   unsigned n_code1;
   int discard_pa; /* discards: the depth plane's first PA register; -1 doesn't */
   /* fragment: the inputs need more DOUTIs than SGXWS_MAX_DOUTI (no program);
    * no_pds_samples: compiled with every sample dependent, which needs none */
   bool douti_overflow, no_pds_samples;
   /* fragment: the inputs take more than SGXWS_MAX_PA registers (no program) */
   bool pa_overflow;
   /* the program's SA runs past sa127 (no program); state_spill: compiled
    * again with every sample's texture state from its unit's constants
    * (sgx_program.c lower_tex_state_room) */
   bool sa_overflow, state_spill;
   /* writes gl_FragDepth: in pa<depth_pa> at the feedback nop for a depthf;
    * -1 doesn't */
   int depth_pa;
   /* dependent samples' texture state blocks (sgx_sample_info.state; the
    * samples that read a unit the same way share one): the SA register of
    * each block's 4 texture state words, and its sampler */
   unsigned dep_sa[SGX_MAX_DEP_STATES], dep_sampler[SGX_MAX_DEP_STATES],
      n_deps;
   /* the texel comes back F16 into two registers (T3 01028800) */
   bool dep_f16[SGX_MAX_DEP_STATES];
   /* its plane of an RG32 / RGBA32 texture (the state's address moves) */
   uint8_t dep_plane[SGX_MAX_DEP_STATES];
   /* a texelFetch (sgx_sample_info.fetch): sampled NEAREST, clamped */
   bool dep_fetch[SGX_MAX_DEP_STATES];
   /* blended (key), or not, and for a 4x target (ms4: a discard's plane
    * after the sample positions, sgxws_fs_feedback) */
   struct {
      struct sgxws_blend key;
      bool blended, ms4;
      uint32_t code;
      uint32_t doutu1; /* a host-tiled discard's (sgxws_ht_prog) */
   } variants[32];
   unsigned n_variants, next_variant;
   bool uses_front_face;      /* fragment: reads SGX_SA_FRONT */
   bool native_integers;      /* compiled with them: its driver constants in
                                 the SGX_K_SIZE block, raw integers */
   bool reads_pointcoord;     /* fragment: its varyings start at set 1,
                                 gl_PointCoord is set 0 */
   struct sgx_varyings *vary; /* compiled: the varyings' sets (a variant's: its
                                 fragment shader's) */
   /* vertex: the same compiled to the sets of a fragment shader whose
    * varyings differ from its own (sgx_vs_for) */
   struct sgx_pipe_shader *variants_vs[16];
   unsigned next_variant_vs;
   /* vertex: the input formats it unpacks (sgx_compile_options.vtx_fmt; all
    * 0, f32 x 4, unless SGX_DEBUG=zerocopy picked a variant) */
   uint8_t vtx_fmt[16];
   /* vertex: st's program writes gl_PointSize, and this variant keeps it as
    * an output (points draws; the others drop it, sgx_vs_for) */
   bool writes_psize, points;
   /* vertex: compiled for a [0,1] clip depth (rasterizer.clip_halfz), with
    * z >= 0 as a user clip plane of its own (add_halfz_clip_plane) */
   bool clip_halfz;
   /* ARB_depth_clamp (lower_dclamp_vs/_fs): a vertex variant keeps z inside
    * the clip volume (1), and hands its fragment variant the depth (2); a
    * fragment variant (1, with a depth buffer) writes it clamped */
   uint8_t dclamp;
   /* fragment: the same decoding what the samplers in its mask sample as
    * sRGB, and swizzling what each sampler view's swizzle says (formats st
    * stores in another, GL_R16 as RGBA8; 0: none) (sgx_fs_for) */
   unsigned srgb;
   uint32_t srgb_filter; /* of those, the ones it filters (lower_srgb_filter) */
   /* the sRGB units whose every sample it filters: the TPU reads them
    * NEAREST (sgx_tex_words) */
   uint32_t srgb_near;
   /* float-plane word chains filtered in the shader (lower_plane_filter),
    * with the sampler's mag, min and mip filters and whether it's mipmapped */
   uint32_t plane, plane_mag, plane_min, plane_mip, plane_mipped, plane_half;
   uint16_t swz[PIPE_MAX_SAMPLERS];
   uint32_t not_bgra; /* units bound to a texture not sampled B, G, R, A
                         ordered (sgx_tex_bgra) */
   uint32_t depth;    /* units bound to a depth texture (sgx_tex_depth) */
   uint32_t snorm;    /* units bound to an snorm texture, stored offset
                         binary (sgx_tex_snorm, lower_snorm_texel) */
   /* bit 2 * unit + axis (s 0, t 1): a strided F32 texture's REPEAT and
    * MIRRORED_REPEAT axes, wrapped in the shader (lower_word32_wrap) */
   uint32_t wrap_rep, wrap_mir, wrap_r_rep, wrap_r_mir;
   /* bit 3 * unit + axis (s, t, r): CLAMP_TO_BORDER axes, whose samples
    * outside the texture take the sampler's border color (lower_border,
    * SGX_K_BORDER) */
   uint64_t border;
   /* of those, GL_CLAMP's (PIPE_TEX_WRAP_CLAMP, with border_lin only): the
    * coordinate clamped to [0, 1] first, so the border is never all of it */
   uint64_t gl_clamp;
   /* units of those filtered LINEAR at one level by the TPU, the border
    * mixed in by its weight (lower_border), and those whose border color
    * is 0 */
   uint32_t border_lin, border_zero;
   /* color buffer 0 is an integer format (pack_int_outputs): 0 not, 1 one of
    * 8 bits a channel, 2 R32, 3 + c channel c's plane of RG32 / RGBA32 */
   uint8_t rt_int;
   /* and an unsigned float one (R11G11B10F's planes): negative stored 0 */
   bool rt_ufloat;
   /* and its plane holds an F16 pair (sgx_tex_half_pairs): plane c is
    * channels 2c and 2c + 1 (the compiler's rt_half) */
   bool rt_half;
   /* color buffer 0 is native RGB565 (PBE 3): output 0's channels packed
    * as the DDK's color word (pack_565_outputs) */
   bool rt_565;
   /* an 8-bit one is signed: its channels clamped to [-128, 127], else to
    * [0, 255], whatever the output's type (clamp_bytes) */
   bool rt_sint;
   /* a unorm one's planes (RGB10_A2, 16-bit unorm: sgx_tex_unorm_planes):
    * clamped to [0, 1] before and after the blend, then rounded to the
    * step the format holds; PIPE_FORMAT_NONE otherwise */
   enum pipe_format rt_unorm;
   /* 1 + the alpha plane, when this R, G or B plane's blend reads the
    * destination alpha (DST_ALPHA, SRC_ALPHA_SATURATE): it is read there
    * as the previous draw stored it */
   uint8_t rt_dst_alpha;
   /* MRT: 1 + the color buffer this variant draws into, its DATA output
    * made output 0 (remap_outputs); 0 a single buffer */
   uint8_t rt_target;
   /* color buffer 0 is sRGB (lower_srgb_output): 0 not, 1 the color
    * encoded, 2 blended first, in linear, with the tile's color decoded (as
    * rt_blend and rt_blend_color say; the compiler's rt_packed), the sop2
    * epilogue left out.  reads_tile: it does read the tile (pass type) */
   uint8_t rt_srgb;
   /* for lines: without its discards (drop_discards) */
   bool no_discard;
   /* fragment: with the sample coverage emulation's discard (lower_coverage,
    * SGX_K_COVERAGE): GL_SAMPLE_COVERAGE or GL_SAMPLE_ALPHA_TO_COVERAGE on a
    * 4x target */
   bool cov;
   /* compiled for a supersampled render into a multisample texture (sgx_ss):
    * fragment, gl_FragCoord.xy halved, derivatives doubled and implicit LODs
    * one level up; vertex, gl_PointSize doubled (lower_ss) */
   bool ss;
   /* a fragment variant that didn't compile, kept so its key isn't
    * compiled again every draw (sgx_fs_for returns NULL for it) */
   bool failed;
   bool reads_tile;
   struct pipe_rt_blend_state rt_blend; /* colormask 0: the epilogue's */
   float rt_blend_color[4];             /* 0 unless a factor reads it */
   /* units bound to an RGBA32 / RG32 texture, read a plane at a time (the
    * compiler's tex_r32x4 / tex_r32x2) */
   uint32_t r32x4, r32x2;
   /* units bound to an sRGB texture read from its decoded copy, two planes
    * of unorm16 pairs (sgx_tex_srgb16, the compiler's tex_srgb16) */
   uint32_t srgb16;
   /* shadow samples: the units whose depth texture is a fixed-point format,
    * whose reference GL clamps to [0, 1] (lower_shadow_sample).  A .pcf
    * compare's function is the state's (T3 b29-31, sgx_tex_words), so
    * changing it costs no variant */
   uint32_t ref_clamp;
   /* ... and of those, the ones whose sampler has a LINEAR filter: the TPU
    * doesn't filter the compare's result either, so the four taps are the
    * shader's (lower_shadow_filter) */
   uint32_t shadow_lin;
   /* ... and of those, the ones whose MIN filter is NEAREST while MAG is
    * LINEAR: the four taps apply to magnification only, minification keeps
    * the sampler's nearest comparison (dEQP's *_mipmap_* shadow cases) */
   uint32_t shadow_lin_mag;
   /* shadow units with a mip filter and more than one level: their level is
    * picked in the program from the LOD the sampler pass worked out, and of
    * those the ones that blend two levels (LINEAR_MIPMAP_*) */
   uint32_t shadow_mip, shadow_mip_lin;
   /* each shadow unit's compare function, compare_func + 1, 0 the unit's
    * state unseen: smp's 3D compare is unmeasured (TEX.md section 15), so a
    * program with a cube map's shadow sample keeps every compare in the
    * shader (lower_shadow_in_shader), which reads the functions from here,
    * as the SGX530's does; 0 in every other program (tex_key_of) */
   uint8_t compare[PIPE_MAX_SAMPLERS];
   /* fragment: the units an implicit-LOD sample reads dependently
    * (dep_lod_units, the base shader's), and of those the ones bound to a
    * mipmapped view and sampler: this variant's samples there take their
    * LOD from the coordinate's derivatives (lower_dep_lod) */
   uint32_t dep_lod_units, dep_mip;
   /* the units whose sampler has a LOD bias, MIN_LOD or MAX_LOD: this
    * variant's samples there take an explicit LOD (lower_lod_ctl) */
   uint32_t lod_ctl;
   /* the units a sample with a texel offset reads (offset_units, the base
    * shader's), and of those the ones bound to a mipmapped view and
    * sampler, whose offset is scaled by the level read (lower_offset_level),
    * and the ones of them that blend two levels (LINEAR_MIPMAP_*) */
   uint32_t offset_units, ofs, ofs_lin;
   /* the units the base shader only asks the size or levels of (query_units):
    * no sample of them for the TPU to read */
   uint32_t query_units;
   /* the units whose sampler has a LINEAR magnifier and a NEAREST in-level
    * minifier with a mipmap mode: an explicit LOD at most 0.5 magnifies
    * there, as dEQP's GLES2 reference does (lower_es2_mag) */
   uint32_t es2_mag;
   /* the cube units filtered across their faces in the program (ES 3.0's
    * seamless cube maps, lower_seamless_cube), and each one's filters
    * (SGX_SEAM_*) */
   uint32_t seamless;
   uint8_t seam_filt[SGX_K_TEXSIZE_UNITS];
   /* of those, the units whose levels the program picks itself
    * (sgx_tex_level_select, npot_levels), and the ones of them that blend
    * two levels (LINEAR_MIPMAP_*) */
   uint32_t npot, npot_lin;
   /* of the seamless units, views from a later BASE_LEVEL */
   uint32_t seam_base;
   /* NPOT cube units, read by taps of their faces' levels (sgx_lower_npot_cube) */
   uint32_t npot_cube;
   /* of those, the depth ones: their atlas is strided at depth_pitch, so
    * the level state's T0 carries the pitch (npot_state's strided) */
   uint32_t cube_strided;
   /* vertex: a variant adding the polygon offset's constant term to the
    * position (lower_poly_offset) */
   bool poly_off;
   /* vertex: a line draw's variant moving a window x or y in [0, 0.5) out
    * of the strip the hardware drops, SGX_LINE_ALONE or SGX_LINE_ENDS
    * (sgx_program.h) */
   uint8_t line_clamp;
   /* the format of the buffer texture bound to each unit, which texelFetch
    * unpacks (lower_tbo); PIPE_FORMAT_NONE: none, which reads 0 */
   uint16_t buf_fmt[PIPE_MAX_SAMPLERS];
   /* (room for a variant each of 8 color buffers and a few more, so a draw
    * into all 8 doesn't compile them again every time) */
   struct sgx_pipe_shader *variants_srgb[16];
   unsigned next_variant_srgb;
   /* vertex: the spill input (attribute slot + 1, 0: no varyings in
    * memory): the vertex's record in the piece, its primitive's provoking
    * record and its weights (sgx_draw.c spill_vertex) */
   unsigned spill_slot;
   /* of the srgb16 units, a 16-bit norm one's copy: one plane, snorm16
    * (tex_n16_*); last, as the hot fields' layout swings the draw path */
   uint32_t n16_one, n16_snorm;
   /* of those, units whose plane reads the PDS may make (tex_n16_pds) */
   uint32_t n16_pds;
   /* units bound to planes of F16 pairs (sgx_tex_half_pairs; the compiler's
    * tex_srgb16 + tex_f16), and of those RG16F's, one plane (tex_n16_one) */
   uint32_t f16x2, f16_one;
};

struct sgx_vertex_elements {
   unsigned num_elements;
   struct pipe_vertex_element elements[PIPE_MAX_ATTRIBS];
};

struct sgx_rasterizer {
   struct pipe_rasterizer_state base;
};

struct sgx_dsa {
   struct pipe_depth_stencil_alpha_state base;
};

/* a render target's blend in a draw's pass for it (sgx_blend_rt): each pass
 * has its own color epilogue, so each target may blend and mask its own way
 * (indep_blend_enable, indep_blend_func: GL_EXT_draw_buffers2,
 * GL_ARB_draw_buffers_blend) */
#define SGX_BLEND_RTS 8

struct sgx_blend {
   struct pipe_blend_state base;
   bool enable[SGX_BLEND_RTS]; /* the target blends, in a way sop2 can */
   struct sgxws_blend hw[SGX_BLEND_RTS][2]; /* by whether it has alpha */
};

/* one render target's TA/3D structures, by size (sgxws_rt) */
#define SGX_MAX_RTS 32
#define SGX_MAX_RTS_HOST_TILED 8 /* boards with far less memory: as before */
#define SGX_MIN_RTS 8   /* a context may always have */
#define SGX_FILE_RTS 64 /* the kernel's limit a file (PVRSGX_MAX_FILE_RTDS) */
#define SGX_STATS_RT_SIZES 256

struct vcache_chunk;

/* a sampler state, with an id no other one gets (sgx_view's cache) */
struct sgx_sampler {
   struct pipe_sampler_state base;
   uint32_t id;
};

/* a sampler view, with the texture state words (sgx_tex_words) the last
 * draw that sampled it made: the same while the sampler and the texture's
 * addresses are.  A draw made them again for every unit (Quake 3 switches
 * textures between nearly all of its draws, among a few hundred views). */
struct sgx_view {
   struct pipe_sampler_view base;
   uint32_t words_sampler, words_va, words_cube0_va;
   bool words_valid, words_near, words_zls;
   uint32_t words[4];
   /* its texture's rt8 seen through the same view (sgx_resource.rt8), or a
    * multisample texture's samples (sgx_resource.ms) */
   struct pipe_sampler_view *rt8;
};

struct sgx_context {
   struct pipe_context base;

   /* a GPU reset seen and not yet asked about, and st's callback (a context
    * made to lose itself on a reset has one) */
   enum pipe_reset_status reset;
   struct pipe_device_reset_callback reset_cb;

   struct sgxws_ctx *hw;
   struct sgxws_prog vs_xy, vs_xyz, fs_uniform;
   struct sgxws_rt *rts[SGX_MAX_RTS];
   uint32_t rt_va[SGX_MAX_RTS]; /* the target each was made for */
   uint32_t rt_w[SGX_MAX_RTS], rt_h[SGX_MAX_RTS]; /* and its size */
   uint8_t rt_samples[SGX_MAX_RTS];                /* and samples, 1 or 4 */
   /* the depth and stencil of a 4x target with no depth buffer bound: a 4x
    * render needs a ZLS buffer, one per sample (sgx_draw.c zls_target) */
   struct sgxws_bo ms_zls;
   uint32_t ms_zls_bytes;
   /* the color buffer of a framebuffer with none (depth only): renders
    * need a target, so they write this one, which nothing reads.  Sized in
    * set_framebuffer_state to the framebuffer, with its depth buffer's
    * samples. */
   struct pipe_resource *dummy_cb;
   /* occlusion queries (sgx_state.c): the one counting (NULL when none is),
    * and the slots their draws store to, one a begin, taken in turn
    * (query_seq: the last frame each was drawn in; query_last: the last any
    * was, once query_pending) */
   struct sgx_query *occlusion;
   bool queries_off, query_pending;
   struct sgxws_bo query_bo;
   uint32_t query_next, *query_seq, query_last;
   /* the render condition (sgx_state.c): its query (NULL when none), the
    * result that skips (inverted) and its mode */
   struct sgx_query *cond_query;
   bool cond_cond;
   enum pipe_render_cond_flag cond_mode;
   uint64_t rt_used[SGX_MAX_RTS], rt_clock;       /* when each was last taken */
   unsigned num_rts, max_rts;
   struct sgx_resource *recording; /* the target of the frame being recorded */
   struct sgx_resource *recording_zs; /* and its depth/stencil buffer */
   /* the frame's render target set, and the depth/stencil buffer bound now:
    * NULL while the frame's is unbound (begin_frame keeps the frame) */
   struct sgxws_rt *recording_rt;
   struct sgx_resource *bound_zs;
   /* The volume whose layer the framebuffer renders into, and that layer:
    * the PBE can't write a volume's interleaved slices, so the renders go to
    * the volume's 2D stand-in (sgx_resource.vol_rt), which holds the layer
    * from set_framebuffer_state on (sgx_resource_vol_prepare).  vol_dirty:
    * rendered into and not yet stored back (sgx_resource_vol_store). */
   struct pipe_resource *vol_target;
   unsigned vol_level, vol_layer;
   bool vol_dirty;
   /* An RG32 or RGBA32 color buffer is rendered a pass a channel into its
    * planes (sgx_tex_plane_stride): the plane the draw or clear is on, the
    * frame's plane, and whether an earlier pass of this draw already wrote
    * depth and stencil (a later one tests depth EQUAL, writes neither) */
   unsigned rt_plane, recording_plane;
   bool rt_later_pass;
   /* a layered framebuffer (gl_Layer from a geometry shader, a layered
    * clear), a pass a layer: the layer past the surfaces' first, and whether
    * the pass is one of those */
   unsigned rt_layer;
   bool rt_layered;
   /* a huge draw's piece, a render each (band_count) */
   bool band_on;
   struct sgxws_rect band;
   /* MRT, a pass a color buffer: the one this pass draws or clears into */
   /* sgx_fs_for's and sgx_vs_for's last answers, good while the counter
    * for what each reads holds: fs_gen (fragment views and samplers, the
    * framebuffer, the blend state and color), vs_gen (vertex views and
    * samplers); both go up when any variant ends.  A draw looked them up
    * again, texture key and all (Quake 3 and GoldSrc draw hundreds a frame;
    * the vertex shader's rarely changes between them). */
   uint32_t fs_gen, vs_gen;
   struct {
      uint32_t gen;
      const void *fs;
      unsigned rt_index, rt_plane;
      bool lines;
      void *out;
   } fs_memo;
   struct {
      uint32_t gen;
      const void *vs, *fs;
      uint8_t vtx_fmt[16];
       bool points, clip_halfz, poly_off;
      uint8_t line_clamp;
      void *out;
   } vs_memo;
   /* the draw's flat inputs come from each line's other vertex, not the
    * provoking one (sgx_pipe_shader.line_ends): flat_draw, spill_draw */
   bool flat_ends;
   unsigned rt_index;
   /* one past the highest view bound to the fragment, vertex and geometry
    * stages */
   unsigned n_views, n_vs_views, n_gs_views;
   /* GL_SAMPLE_COVERAGE's mask (sgx_set_sample_mask), and whether this draw's
    * fragment program emulates the coverage (sgx_draw_vbo, lower_coverage) */
   unsigned sample_mask;
   bool cov_need;

   struct pipe_framebuffer_state framebuffer;
   struct pipe_viewport_state viewport;
   struct pipe_scissor_state scissor;
   struct pipe_blend_color blend_color;
   struct pipe_stencil_ref stencil_ref;
   struct sgx_rasterizer *rasterizer;
   struct sgx_dsa *dsa;
   struct sgx_blend *blend;
   struct sgx_vertex_elements *velems;
   struct sgx_pipe_shader *vs, *fs, *gs;
   /* a geometry pass draw's words (SGX_K_GS) */
   uint32_t gs_words[3];
   /* a restart split's pieces (gs_restart): gl_PrimitiveIDIn counts on
    * across them from gs_prim_base, as across the one draw they were */
   bool gs_restart;
   uint32_t gs_prim_base;
   /* geometry shader draws (sgx_draw.c gs_draw): chunks of their records
    * and slots, each used again once the kicks that read it are done; the
    * variant whose slots a copy draw reads, and their address */
   struct sgx_gs_chunk {
      struct sgxws_bo bo;
      uint32_t size, used, seq;
   } gs_mem[8];
   unsigned n_gs_mem, gs_cur;
   /* while a query counts generated primitives: each geometry pass piece's
    * counts, in its slots until read (sgx_gs_gen_sum), or when its chunk is
    * used again. Serial gs_gen_base + i; queries hold serials */
   struct sgx_gs_gen {
      uint64_t value;
      uint32_t off, n, stride; /* dwords into the chunk's map */
      uint32_t seq;
      uint8_t k, vpp;
      bool read;
   } *gs_gen;
   unsigned n_gs_gen, max_gs_gen;
   uint64_t gs_gen_base;
   unsigned gen_queries;      /* active queries counting them */
   struct list_head gen_list; /* queries counting them, created */
   const struct sgx_gs_variant *gs_copy;
   uint32_t gs_slots_va;
   const uint32_t *gs_capture; /* a capture's slots, read on the CPU */
   bool warned_gs;
   struct pipe_vertex_buffer vertex_buffers[PIPE_MAX_ATTRIBS];
   unsigned num_vertex_buffers;
   struct pipe_constant_buffer constants[MESA_SHADER_STAGES];
   /* constant buffers 1-12, uniform blocks 0-11 (ubos[s][block]), and the
    * draw's copies of them (fill_consts) */
   struct pipe_constant_buffer ubos[MESA_SHADER_STAGES][SGX_MAX_UBOS];
   struct sgxws_ubo draw_ubos[SGXWS_MAX_UBOS];
   unsigned n_draw_ubos;
   /* the buffers a draw reads as buffer textures (fill_consts): each one's
    * device copy marked with the kick that reads it once the draw is in; a
    * device copy that can't be made skips the draw (tbo_failed) */
   struct sgx_resource *draw_tbos[2 * PIPE_MAX_SAMPLERS];
   unsigned n_draw_tbos;
   bool tbo_failed;
   struct pipe_sampler_state *samplers[PIPE_MAX_SAMPLERS]; /* fragment */
   struct pipe_sampler_view *views[PIPE_MAX_SHADER_SAMPLER_VIEWS]; /* fragment */
   /* the vertex stage's (sgx_vtf) */
   struct pipe_sampler_state *vs_samplers[PIPE_MAX_SAMPLERS];
   struct pipe_sampler_view *vs_views[PIPE_MAX_SHADER_SAMPLER_VIEWS];
   /* the geometry stage's, read by its pass (gs_draw) */
   struct pipe_sampler_state *gs_samplers[PIPE_MAX_SAMPLERS];
   struct pipe_sampler_view *gs_views[PIPE_MAX_SHADER_SAMPLER_VIEWS];
   /* while a geometry pass draws: its vertex program's units, the vertex
    * shader's then the geometry shader's (sgx_vtx_views) */
   struct pipe_sampler_view **pass_views;
   struct pipe_sampler_state **pass_samplers;
   /* and its buffer textures' addresses, taken before the screen lock the
    * constants go under (tbo_address takes it) */
   const uint32_t *pass_tbo;

   /* SGX_STATS=1: where the time goes, printed every 2 s */
   /* objects the frame being recorded has from clears (the stats tell a frame
    * of clears alone) */
   unsigned frame_clears;
   struct {
      bool on;
      uint64_t t0, cpu0, draw_ns, flush_ns, tex_ns, compile_ns, rb_ns, rb_bytes;
      /* texture_subdata: all of it, the writes, those straight from the
       * application's rows, bytes; render-target maps' waits */
      uint64_t up_ns, up_bytes, rtmap_ns;
      unsigned up_n, up_direct;
      unsigned frames, draws, verts, flushes, tex_writes, tex_flushes;
      unsigned fl_eof, fl_other, fl_switch, fl_read,
         fl_deferred;           /* flushes by cause */
      unsigned fl_switch_clear; /* of the switches, of a frame of clears only */
      /* lazy clears: held, then started a render into their target, were
       * cleared again before that, or made a render of their own */
      unsigned lz_held, lz_folded, lz_replaced, lz_alone, lz_dropped;
      unsigned zs_kept; /* depth/stencil unbound, the frame kept */
      /* depth textures a draw sampled in their ZLS buffer, or copied there
       * first, on the GPU or the CPU (sgx_resource_zls_for_sampling) */
      unsigned zls_direct, zls_gpu, zls_copied;
      unsigned vc_hits, vc_misses, vc_uncacheable, zc_draws;
      uint64_t zc_mapped_bytes; /* copied from buffers mapped for writes */
      unsigned blit_gpu, blit_copy, blit_cpu;
      uint64_t blit_cpu_px, blit_cpu_ns;
      /* render-target sets: taken, made, made by evicting one; the
       * sizes asked for (w << 16 | h), up to SGX_STATS_RT_SIZES */
      unsigned rt_gets, rt_made, rt_evicted, rt_nsizes;
      uint32_t rt_sizes[SGX_STATS_RT_SIZES];
   } stats;

   struct blitter_context
      *blitter; /* GPU blits: a quad through our own shaders */
   /* the ZLS copy's programs, one a ZLS layout (sgx_zls_copy_gpu) */
   struct {
      uint32_t key;
      void *fs;
   } zls_fs[4];
   unsigned zls_fs_next;
   /* a host-tiled core's draws (sgx_draw530.c): the draw module, and its
    * last stage, ours */
   struct draw_context *ht_draw;
   struct ht_stage *ht_stage;
   /* the vertex shader's samplers as the draw module samples them */
   struct pipe_sampler_state ht_vs_samplers[PIPE_MAX_SAMPLERS];

   /* draws from unchanged buffers, their vertices gathered and indices
    * rebased once into device memory (sgx_draw.c) */
   struct hash_table *vcache;
   struct list_head vcache_lru; /* most recently used first */
   uint64_t vcache_bytes;
   struct list_head
      vcache_chunks; /* the device memory its entries are cut from */
   struct vcache_chunk *vcache_cur;

   struct slab_child_pool transfer_pool;
   uint32_t *staging; /* vertices gathered for one draw */
   size_t staging_size;
   uint16_t *idx_staging;   /* its 16-bit indices */
   uint32_t *mem_consts[2]; /* a draw's constants in memory, vertex and fragment
                               (sgx_draw.c) */
   unsigned idx_staging_size;
   /* the polygon offset's constant term for this draw, units * r as a float:
    * the vertex program's SGX_K_POLYOFF (sgx_draw.c, fill_consts) */
   float poly_off;
   /* the instance this draw is (an instanced draw is one draw per instance,
    * sgx_draw_vbo): gl_InstanceID, and the draw's first instance */
   unsigned instance, base_instance;
   /* an instanced draw's instances drawn as one (batch_draw), 0 otherwise */
   unsigned batch_instances;
   bool warned_shader, warned_prim, warned_blend, warned_varyings, warned_cube,
      warned_frag_depth;

   /* transform feedback (sgx_xfb): the bound buffers */
   struct pipe_stream_output_target *so_targets[PIPE_MAX_SO_BUFFERS];
   unsigned num_so_targets;
   /* the draw's capture addresses (SGX_K_XFB), and where a pass that only
    * repeats a capture (MRT, planes) stores it instead */
   uint32_t xfb_base[PIPE_MAX_SO_BUFFERS];
   struct sgxws_bo xfb_scratch;
   unsigned xfb_scratch_size;
   /* gl_VertexID's values for a batched draw's DMA (sgx_draw.c batch_zc) */
   struct sgxws_bo vid_table;
   /* SGX_K_GROUP's memory, SGX_GROUP_BYTES for each stage, made at the
    * first draw that needs it */
   struct sgxws_bo group_slots;
   /* a capture with flat_draw's inputs, drawn twice (sgx_draw_vbo_impl):
    * the capture with nothing drawn, then the draw with its stores in
    * xfb_scratch */
   enum { SGX_XFB_BOTH, SGX_XFB_CAPTURE, SGX_XFB_DRAW } xfb_pass;
   /* primitives the capture wrote / the draws generated, for queries */
   uint64_t xfb_prims_written, xfb_prims_generated;

   /* occlusion queries in the ISP's visibility registers (sgx_state.c): each
    * register's last frame (kick) in use, so no other query takes it in that
    * frame */
   uint32_t vis_reg_seq[8];
   bool vis_reg_used[8];
   /* the last frame of the last query that drew (vis_last_set: there was one),
    * which a query that draws nothing waits for: results come in order */
   uint32_t vis_last;
   bool vis_last_set;
   /* queries past the eighth in a frame (late; sgx_state.c vis_reg): what
    * ending the frame for eight more registers (split) saved against
    * #52's store (spill), in eighths of a render, from late counts, within
    * +-64; above 0 they split.  A visible spilled one's count is unknown:
    * vis_spill_visible counts them, and once 8 have come and 256 kicks
    * passed since vis_probe_seq, one split measures (a probe) */
   int16_t vis_late_score;
   uint16_t vis_spill_visible;
   uint32_t vis_probe_seq;
   bool vis_probed;
   /* the render the last split started (vis_split_set: there was one): its
    * queries are late too */
   uint32_t vis_split_seq;
   bool vis_split_set;
   /* SGX_K_SPILL's place in each stage's constants (fill_consts: index,
    * -1 none; and memory block word, 0 none), for the record block each
    * draw piece gets (sgx_draw.c spill_ubos); the draw's primitive's
    * vertices (1, 2, 3) for the fragment program's corner offsets */
   int spill_sa[2];
   unsigned spill_mem[2];
   unsigned spill_per;
};

/* a transform feedback buffer: where the next vertex goes, in bytes from
 * buffer_offset (an append after a pause carries on from it) */
struct sgx_so_target {
   struct pipe_stream_output_target base;
   unsigned written;
   /* bytes a vertex of the last capture took: glDrawTransformFeedback
    * draws written / stride vertices */
   unsigned stride;
   /* the device memory the vertex program stores into (buffer_size bytes
    * from buffer_offset), copied into the buffer after the draw */
   struct sgxws_bo bo;
};

static inline struct sgx_so_target *
sgx_so_target(struct pipe_stream_output_target *t)
{
   return (struct sgx_so_target *)t;
}

struct sgx_query;
/* the active occlusion query's register for a draw (sgxws_state.vis), and
 * whether its fragment program discards (the ISP doesn't count those) */
uint8_t sgx_vis_draw(struct sgx_context *ctx, bool discards);

/* the blend state's render target for the pass being drawn (rt_index) */
static inline unsigned
sgx_blend_rt(const struct sgx_blend *b, unsigned rt_index)
{
   return b && b->base.independent_blend_enable ? MIN2(rt_index, SGX_BLEND_RTS - 1)
                                                : 0;
}

static inline struct sgx_context *
sgx_context(struct pipe_context *pctx)
{
   return (struct sgx_context *)pctx;
}

/* the vertex program's units: a geometry pass's while it draws */
static inline struct pipe_sampler_view **
sgx_vtx_views(struct sgx_context *ctx)
{
   return ctx->pass_views ? ctx->pass_views : ctx->vs_views;
}

static inline struct pipe_sampler_state **
sgx_vtx_samplers(struct sgx_context *ctx)
{
   return ctx->pass_samplers ? ctx->pass_samplers : ctx->vs_samplers;
}

struct pipe_context *sgx_context_create(struct pipe_screen *pscreen, void *priv,
                                        unsigned flags);

void sgx_state_init(struct sgx_context *ctx);
/* while an occlusion query counts: its slot's address less 4, for
 * sa[SGXWS_VISIBLE_SA] (0 when none does); and, once a draw is in the frame
 * it renders in while one counts, the draw noted (with stored, the draw
 * stores to the slot: the frame noted and the slot listed) */
uint32_t sgx_query_va(const struct sgx_context *ctx);
void sgx_query_drawn(struct sgx_context *ctx, bool stored);
/* false when the render condition says a draw, clear or blit is skipped */
bool sgx_render_condition_passes(struct sgx_context *ctx);
void sgx_draw_init(struct sgx_context *ctx);
void sgx_draw_fini(struct sgx_context *ctx);
/* the frame into color buffer 0, started or going on (screen lock held) */
bool sgx_draw_begin_frame(struct sgx_context *ctx);
void sgx_lazy_apply(struct sgx_context *ctx, struct sgx_resource *res);
void sgx_lazy_apply_all(struct sgx_context *ctx);
void sgx_lazy_forget(struct sgx_screen *screen, struct sgx_resource *res);
void sgx_lazy_overwrite(struct sgx_context *ctx, struct sgx_resource *res,
                        bool whole);
/* a stage's constant buffer 0, or NULL */
const void *sgx_draw_constants(struct sgx_context *ctx, mesa_shader_stage stage);
/* a compiled shader's SA image: block[base + slot] its constants' words */
void sgx_draw_fill_consts(struct sgx_context *ctx, mesa_shader_stage stage,
                          const struct sgx_pipe_shader *so, uint32_t *block, unsigned base);
/* and its constants in memory (mem_dwords), into m (sgx_draw.c mem_consts) */
void sgx_draw_mem_consts(struct sgx_context *ctx, mesa_shader_stage stage,
                         const struct sgx_pipe_shader *so, uint32_t *block, unsigned base,
                         struct sgxws_const_mem *m);
/* the bound color buffer's blend and color mask (false: neither), and the
 * draw's depth, stencil and mask state, as the other cores' draws take them */
bool sgx_draw_color_epilogue(const struct sgx_context *ctx, struct sgxws_blend *epi);
void sgx_draw_build_state(struct sgx_context *ctx, struct sgxws_state *st);
/* a host-tiled core's draws (sgx_draw530.c) */
void sgx_draw530_vbo(struct sgx_context *ctx, const struct pipe_draw_info *info,
                     unsigned drawid_offset,
                     const struct pipe_draw_indirect_info *indirect,
                     const struct pipe_draw_start_count_bias *draws,
                     unsigned num_draws);
void sgx_draw530_shader_deleted(struct sgx_context *ctx, struct sgx_pipe_shader *so);
void sgx_draw530_fini(struct sgx_context *ctx);
/* the SGX530's vertex texture fetch, on the CPU: with LLVM's draw module */
bool sgx_draw530_vtf(void);
void sgx_program_init(struct sgx_context *ctx);

void sgx_stats_report(struct sgx_context *ctx);

/* submit the frame being recorded (its render runs on while the CPU goes on) */
void sgx_flush_frame(struct sgx_context *ctx);
/* the geometry passes' generated primitives of serials lo to hi (false:
 * not in yet, and wait not set; flush: its frame then flushed) */
bool sgx_gs_gen_sum(struct sgx_context *ctx, uint64_t lo, uint64_t hi,
                    bool wait, bool flush, uint64_t *sum);
/* the counts before serial lo go */
void sgx_gs_gen_trim(struct sgx_context *ctx, uint64_t lo);
/* submit it and wait for every render submitted */
void sgx_finish(struct sgx_context *ctx);
void sgx_buffer_written(struct sgx_context *ctx, struct sgx_resource *res);
/* before the CPU touches res: finish any frame that renders into it */
void sgx_flush_resource_writes(struct sgx_context *ctx,
                               struct sgx_resource *res);

/* The frame this context records, if it still is one: a frame whose target
 * was destroyed went at the destruction (sgx_resource.c), and another
 * context's frame on the shared render context ends ours (sgxws_begin).
 * Compares addresses only: the resource may be gone. */
struct sgx_resource *sgx_recording(struct sgx_context *ctx);

/* the color buffer the draw or clear pass is on (MRT: a pass a buffer,
 * rt_index), or an empty surface */
static inline const struct pipe_surface *
sgx_cbuf(const struct sgx_context *ctx)
{
   static const struct pipe_surface none;

   return ctx->rt_index < ctx->framebuffer.nr_cbufs
             ? &ctx->framebuffer.cbufs[ctx->rt_index]
             : &none;
}
/* 2 when the color buffer is a multisample texture (sgx_resource.ms), else
 * 1: its render is its samples' image, twice as wide and high, at one sample
 * a pixel.  So a draw into one shades every sample, 4x the fragments of a 4x
 * renderbuffer's, which the hardware shades once a pixel and resolves
 * (sgx_draw.c begin_frame) */
unsigned sgx_ss(const struct sgx_context *ctx);
void sgx_check_reset(struct sgx_context *ctx, bool ask);

#endif
