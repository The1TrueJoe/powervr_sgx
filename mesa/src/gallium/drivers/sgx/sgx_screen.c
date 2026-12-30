/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <unistd.h>
#include <xf86drm.h>

#include "drm-uapi/drm.h"
#include "renderonly/renderonly.h"
#include "util/format/u_format.h"
#include "util/log.h"
#include "util/os_misc.h"
#include "util/u_debug.h"
#include "util/u_memory.h"
#include "util/u_screen.h"
#include "util/xmlconfig.h"

#include "sgx_context.h"
#include "sgx_core.h"
#include "sgx_disk_cache.h"
#include "sgx_program.h"
#include "sgx_resource.h"
#include "sgx_screen.h"
#include "sgx_tex544.h"
#include "sgx_texture.h"

/* What the SGX544's draw (sgx_draw544_vbo) does of what the SGX545's caps
 * claim: color buffers a pass each (SGX544_RENDER_TARGETS_MAX, sgx_context.h), and volumes up
 * to 256 on a side (its sampler words have only the 2D and cube layouts: the slices are tiles of
 * 2D textures, sgx544_tex_slice_grid) */
#define SGX544_TEX_3D_LEVELS      9u

uint64_t sgx_drv_debug;

static const struct debug_named_value sgx_drv_debug_options[] = {
   {"frame", SGX_DEBUG_FRAME, "print every frame the winsys submits"},
   {"nir", SGX_DEBUG_NIR, "print every shader's NIR"},
   {"draw", SGX_DEBUG_DRAW, "print every draw"},
   {"sync", SGX_DEBUG_SYNC, "print allocations and waits"},
   {"stats", SGX_DEBUG_STATS, "print where the time goes, every 2 s"},
   {"serial", SGX_DEBUG_SERIAL,
    "wait for every render after submitting it (no overlap)"},
   {"hangabort", SGX_DEBUG_HANG_ABORT,
    "abort at the first render that does not finish"},
   {"flushall", SGX_DEBUG_FLUSH_ALL, "submit at every flush (none deferred)"},
   {"novcache", SGX_DEBUG_NO_VCACHE, "no vertex cache"},
   {"nof16", SGX_DEBUG_NO_F16, "no F16/C10 fragment arithmetic"},
   {"noffmediump", SGX_DEBUG_NO_FF_MEDIUMP,
    "fixed-function fragment programs at highp (F32), not mediump (F16; texture coordinates F32)"},
   {"nozerocopy", SGX_DEBUG_NO_ZERO_COPY,
    "vertex inputs gathered into f32 x 4, not DMAed where they are"},
   {"novboslabs", SGX_DEBUG_NO_VBO_SLABS,
    "every buffer's device copy a BO of its own, not small ones cut from shared slabs"},
   {"notexblits", SGX_DEBUG_NO_TEX_BLITS,
    "blits into a texture through the CPU, as 0.2.0 did (only render targets on the GPU)"},
   {"nomerge", SGX_DEBUG_NO_MERGE,
    "the draws of one call drawn one by one, not merged into one draw of their triangles or lines"},
   {"cpuresolve", SGX_DEBUG_CPU_RESOLVE,
    "a 4x color buffer's resolve copied on the CPU, as 0.2.2 did, not blitted on the GPU"},
   {"nolazyscanout", SGX_DEBUG_NO_LAZY_SCANOUT,
    "scanout buffers on a dumb-buffer display (kmsro) are the display's from the start, not when a KMS handle is asked for"},
   {"nophasesplit", SGX_DEBUG_NO_PHASE_SPLIT,
    "a fragment program that discards runs whole before the visibility feedback, not only its test (its color after, as the DDK's alpha-tested programs)"},
   {"nof16samples", SGX_DEBUG_NO_F16_SAMPLES,
    "texels a mediump program reads come back RGBA8 to unpack, not F16 (T3 01028800)"},
   {"nodepf16samples", SGX_DEBUG_NO_DEP_F16_SAMPLES,
    "dependent texels a mediump program reads come back RGBA8 to unpack, not F16"},
   {"nopdsmerge", SGX_DEBUG_NO_PDS_MERGE,
    "a sample is merged only into the previous iteration of its own set, not of another"},
   {"nozls", SGX_DEBUG_NO_ZLS,
    "depth and stencil not kept across renders (no ZLS load or store)"},
   {"noglsl130", SGX_DEBUG_NO_GLSL130,
    "no GLSL 1.30 or native integers, and so no ES 3.0, EXT_texture_integer, uniform blocks or vertex texture fetch: GLSL ES 1.00's float path alone, as 0.2 did"},
   {"nogrowrings", SGX_DEBUG_NO_GROW_RINGS,
    "SGX545: frame rings of ~20 MB a slot a context from the start, as before #358, not chunks that start small and grow"},
   {"nativeints", SGX_DEBUG_NATIVE_INTS,
    "GLSL 1.10/1.20 and GLSL ES 1.00 programs get the native integers too, not floats (#336)"},
   {"nomrt", SGX_DEBUG_NO_MRT,
    "one color buffer, as before MRT (a draw a pass a buffer, H1: a second PBE emit hangs the GPU)"},
   {"noubo", SGX_DEBUG_NO_UBO,
    "no uniform blocks (ARB_uniform_buffer_object: 12 a stage of 64 KiB, each copied into the frame for a draw), and so no ES 3.0"},
   {"zlsdump", SGX_DEBUG_ZLS_DUMP,
    "after every flushed render with a depth buffer, wait for it and write its ZLS buffer to /tmp/sgx-zls-<n>-<w>x<h>-<format>-s<samples>.bin (the layout test, docs/TEX.md section 7)"},
   {"novtf", SGX_DEBUG_NO_VTF,
    "no vertex texture fetch (16 sampler units in the vertex stage, which ES 3.0 asks for)"},
   {"notex3d", SGX_DEBUG_NO_TEX3D,
    "3D textures one texel, sampled as 2D ones (0.2.4 and earlier), not volumes up to 256 on a side (docs/TEX.md section 14), and so no ES 3.0"},
   {"notbo", SGX_DEBUG_NO_TBO,
    "no buffer textures (ARB_texture_buffer_object, each texel read with ld from the buffer's device copy: sgx_program.c lower_tbo), and so no GLSL 1.40 or GL 3.1"},
   {"nocbf", SGX_DEBUG_NO_CBF,
    "no ARB_color_buffer_float (Mesa clamping vertex and fragment colors in the shader when GL asks, compatibility contexts only), and so no GL 3.0"},
   {"noocclusion", SGX_DEBUG_NO_OCCLUSION,
    "no occlusion queries: Mesa's stand-ins, which count 0 (0.2.3 and earlier; ARB_occlusion_query stays, with no counter bits)"},
   {"nocounters", SGX_DEBUG_NO_COUNTERS,
    "occlusion queries count with #52's store, not the ISP's visibility counters"},
   {"htcompile", SGX_DEBUG_HT_COMPILE,
    "a host-tiled core (the SGX530): compile every fragment program, those a fixed program would draw too"},
   {"noxfb", SGX_DEBUG_NO_XFB,
    "no transform feedback (EXT_transform_feedback: a vertex program st's what it captures, docs/GL3.md H4, 4 buffers of 32 separate or 64 interleaved components; st packs varyings with it on), and so no ES 3.0"},
   {"nobigvary", SGX_DEBUG_NO_BIGVARY,
    "ES 2.0's varying limits, not ES 3.0's 16 vec4 (64 components) out of a vertex program and into a fragment one (Chromium's ES 3.0 contexts require them; the hardware's ten texture coordinate sets hold 40, and a program past them fails to link, with the reason)"},
   {"noborder", SGX_DEBUG_NO_BORDER,
    "CLAMP_TO_BORDER (and GL_CLAMP under LINEAR) clamped to the edge by the TPU, as 0.2.4 and earlier did, not the border color in the program"},
   {"noexportfence", SGX_DEBUG_NO_EXPORT_FENCE,
    "a buffer exported (a Wayland window's, at its first swap) after renders into it were submitted gets no fence of theirs on its dma-buf, as before: the compositor or the display may read it before they finish"},
   {"flushrt", SGX_DEBUG_FLUSH_RT,
    "send SGX_FLUSH_HW_RENDER_TARGET at a target's destruction (hangs a srvinit microkernel)"},
   {"noflatzc", SGX_DEBUG_NO_FLAT_ZC,
    "a draw with flat outputs from inputs of their own (or copies of them) gathered on the CPU a vertex of each primitive at a time, not DMAed through packed 16-bit indices (vertex and provoking vertex)"},
   {"noinstbatch", SGX_DEBUG_NO_INST_BATCH,
    "an instanced draw one draw per instance, not its instances in one draw when the vertex shader doesn't read gl_InstanceID"},
   {"nolazyclear", SGX_DEBUG_NO_LAZY_CLEAR,
    "a clear of all of a render target it isn't drawing into is a render of its own at once, as before #72, not held for the next render into it"},
   {"nolineclamp", SGX_DEBUG_NO_LINE_CLAMP,
    "a line draw's vertex program leaves a window x or y in [0, 0.5) as it is (the hardware then drops a line within half a pixel of the target's left or top edge), not moved out of that strip"},
   {"lineends", SGX_DEBUG_LINE_ENDS,
    "every line draw's clamp knows its line's other end (its minor coordinate in [0, 0.5) reflected to 1 - v), as a draw with transform feedback's does: the position's part of the program twice and a draw through flat_draw, not each vertex's window x or y in [0, 0.5) moved to 0.5 on its own"},
   {"nozlssample", SGX_DEBUG_NO_ZLS_SAMPLE,
    "a depth texture a render stored into is copied into its sampled copy on the CPU before a draw samples it (a GPU wait and a re-encode), not sampled in its depth buffer where the render left it, or copied there by a render"},
   {"nozskeep", SGX_DEBUG_NO_ZS_KEEP,
    "a frame ends when its depth/stencil buffer is unbound (and again when it is bound again), as before #72, not only when another one is bound"},
   {"nosubdatakeep", SGX_DEBUG_NO_SUBDATA_KEEP,
    "a synchronized buffer write (glBufferSubData) drops a device copy renders still read, all of it copied anew at the next draw, not only when they read the bytes written"},
   {"nodirectupload", SGX_DEBUG_NO_DIRECT_UPLOAD,
    "glTexSubImage of a whole RGBA8 level or whole tiles goes through the CPU copy, not straight from the application's rows onto the device"},
   {"exactexp", SGX_DEBUG_EXACT_EXP2,
    "highp exp2 (and so exp, pow, sinh, tanh) exact near one, 1 + x*ln2 where the hardware returns 1.0 (four more instructions each)"},
   {"shadowpcf", SGX_DEBUG_SHADOW_PCF,
    "a LINEAR shadow sample's four compares filtered in the shader (percentage closer, as ES 3.0 asks), not one compare of the nearest texel: about 4x the sample's cost (docs/GL3.md; also driconf sgx_shadow_pcf)"},
   {"nonorm16", SGX_DEBUG_NO_NORM16,
    "16-bit norm textures (GL 3.0's R16, RG16, RGBA16, GL 3.1's snorm ones) stored as 8-bit ones, as 0.2.x did, not at 16 bits (F32 planes, sampled from a copy the TPU filters, unorm ones rendered at 8 bits once bound as a target); and so no ARB_ES3_compatibility (desktop) or EXT_texture_norm16 (ES)"},
   {"noflatmixed", SGX_DEBUG_NO_FLAT_MIXED,
    "flat outputs computed from inputs that interpolated outputs or the position also read interpolated, as 0.2.x did, not the provoking vertex's value (which costs such a program's draws a second vertex program run and a CPU gather)"},
   {"cubelod", SGX_DEBUG_CUBE_LOD,
    "a fragment cube sample of a varying (the PDS's) takes its LOD from the program (the direction's derivative over |ma|), not the hardware's, coarse at large derivatives: about 28 instructions where the PDS sampled alone, 7.4x a cube-only fill (docs/GL3.md)"},
   {"cubelodexact", SGX_DEBUG_CUBE_LOD_EXACT,
    "a cube LOD the program works out with no bias or gradients from the shader (cubelod's, MIN_LOD's, seamless LINEAR's) is the face coordinates' exact one, as a bias's or textureGrad's always is, not the direction's derivative over |ma|, a level low at some pixels where the face coordinates bend: about 24 instructions more each, cubelod's cube-only fill at half the rate (docs/GL3.md)"},
   {"vissplit", SGX_DEBUG_VIS_SPLIT,
    "occlusion queries past the eighth in a frame always end the frame and count in the ISP's counters too (exact SAMPLES_PASSED counts), not only where such queries came back mostly visible: a render more each eight"},
   {"bringup", SGX_DEBUG_BRINGUP,
    "drive a core that is being brought up (docs/CORES.md's bring-up tier), which is refused otherwise"},
   {"gs", SGX_DEBUG_GS,
    "geometry shaders and GLSL 1.50 (GPU passes, docs/GL3.md), before GL 3.2 is advertised: MESA_GL_VERSION_OVERRIDE=3.2 to use them"},
   {"novbuf", SGX_DEBUG_NO_VBUF,
    "SGX530: every triangle through the draw module's pipeline to its last stage, not a draw's unclipped triangles as a vertex buffer (each vertex's words made once)"},
   {"visspill", SGX_DEBUG_VIS_SPILL,
    "occlusion queries past the eighth in a frame always take their draws' stores (#52) in a translucent pass, as #567 did, never ending the frame where such queries came back mostly visible"},
   DEBUG_NAMED_VALUE_END};

DEBUG_GET_ONCE_FLAGS_OPTION(sgx_drv_debug, "SGX_DEBUG", sgx_drv_debug_options,
                            0)

/* SGX_DEBUG's second word (sgx_screen.h SGX_DEBUG2_*), read from the same string: each table
 * passes over the names that are the other's */
uint64_t sgx_drv_debug2;

static const struct debug_named_value sgx_drv_debug2_options[] = {
   {"noes3", SGX_DEBUG2_NO_ES3,
    "SGX544: OpenGL ES 2.0's feature set, as before ES 3.0 was on by default: no native integers unless SGX_NATIVE_INTS or nativeints asks, no GLSL ES 3.00, uniform blocks, 2D arrays, ES 3.0 texture formats, gl_InstanceID or transform feedback (as SGX_ES3=0)"},
   {"noindepblend", SGX_DEBUG2_NO_INDEP_BLEND,
    "SGX544: one blend state and color mask for every color buffer, as before, not each buffer's own in its pass (no EXT_draw_buffers2, ARB_draw_buffers_blend or EXT/OES_draw_buffers_indexed)"},
   {"noclearstogether", SGX_DEBUG2_NO_CLEAR_TOGETHER,
    "SGX544: held clears of several color buffers to one color (glClear with several draw buffers, nothing drawn after) are a render each when they must be done, as before, not one render storing each tile to all of them (a PBE emit each)"},
   {"noadvblend", SGX_DEBUG2_NO_ADV_BLEND,
    "SGX544: no reading of the tile's color by the program (PIPE_CAP fbfetch), so no KHR_blend_equation_advanced, as before"},
   {"nodepthmip", SGX_DEBUG2_NO_DEPTH_MIP,
    "SGX544: a 24-bit depth texture's LINEAR filter (and a compare's four) only in a 2D texture of one level filtered LINEAR both ways, as before; a mipmap, a 2D array or a LINEAR magnifier with a NEAREST minifier gives the nearest texel of the TPU's level, not the level and filter GL picks (up to eight reads)"},
   {"depthmipbase", SGX_DEBUG2_DEPTH_MIP_BASE,
    "SGX544: a mipmapped 24-bit depth texture's minified samples as the TPU's own sample (the nearest texel's compare in the TPU's level), only the magnified side the program's taps, as before, not the program's taps at the levels GL picks"},
   {"nogl31", SGX_DEBUG2_NO_GL31,
    "SGX544: desktop OpenGL 2.1 as before, not 3.1: GLSL 1.20 in compatibility contexts and 1.30 in core ones (so no core context), no buffer textures, GL_FRAMEBUFFER_SRGB or 1D arrays (docs/GL31-SGX544.md)"},
   {"nicheck", SGX_DEBUG2_NI_CHECK,
    "compile every SGX544 shader both with and without the native integers (the second on the CPU alone) and print one sgx: nicheck line saying whether their machine words are the same, differ, or one was refused"},
   {"fprint", SGX_DEBUG2_FPRINT,
    "hash every SGX544 job's GPU-visible work (programs, PDS, state, vertex and index data, texture words, addresses skipped) and print one sgx: fprint <hash> line per job to stderr"},
   {"nosubmit", SGX_DEBUG2_NOSUBMIT,
    "build every SGX544 job up to the kick (with fprint hashes) but never submit it; waits return at once and readbacks return zeros"},
   {"nopartial", SGX_DEBUG2_NO_PARTIAL,
    "SGX544: no EGL_KHR_partial_update (pipe_screen::set_damage_region): every render of a window buffer walks all its tiles, not only the damage a compositor names"},
   {"noplanes", SGX_DEBUG2_NO_PLANES,
    "scanout buffers stay ordinary: one exported by fd is not the display's own buffer, and a client's is not contiguous memory, so a compositor can't put the window on a plane and composites it"},
   {"specpatch", SGX_DEBUG2_SPEC_PATCH,
    "SGX544: the default now (patch new uniform values in); kept so older run lines parse"},
   {"nobeginsame", SGX_DEBUG2_NO_BEGIN_SAME,
    "a draw into the frame being recorded works out its target again, as one that begins a frame does, rather than taking the last draw's"},
   {"nosecreuse", SGX_DEBUG2_NO_SEC_REUSE,
    "every draw builds its vertex secondary block and its constants' DMA programs anew, as before, rather than taking the last draw's when their inputs are the same"},
   {"noringcap", SGX_DEBUG2_NO_RING_CAP,
    "a frame ring's chunks in all slots together are not held to 32 MB: each slot makes its own, as before, not one taken over from the oldest slot once its render is done"},
   {"nodiskcache", SGX_DEBUG2_NO_DISK_CACHE,
    "SGX544: no on-disk cache of compiled programs"},
   {"hosttime", SGX_DEBUG2_HOST_TIME,
    "time where each frame's host time goes (draws, clears, the flush, the SGX544 frame build phase by phase, the kick, the waits) and print one sgx hosttime: line of ms a frame every 50 frames"},
   {"norgncache", SGX_DEBUG2_NO_RGN_CACHE,
    "SGX544: build every frame's region array afresh, not keep the last frame's when the target's tiles, the streams' place and the TA stage are the same"},
   {"nostreamcache", SGX_DEBUG2_NO_STREAM_CACHE,
    "SGX544: build every frame's tile streams afresh, not keep the last frame's when their count and the object's place are the same"},
   {"texcopyinplace", SGX_DEBUG2_TEX_COPY_INPLACE,
    "SGX544: a changed texture's sampled copy is rewritten in place, as before, though queued renders may still read it (wrong pictures), not given fresh memory while they do"},
   {"nolazyrows", SGX_DEBUG2_NO_LAZY_ROWS,
    "SGX544: a texture that is sampled from a copy gets its own buffer (rows) when it is made, as before, not when a render or a sampler first needs it"},
   {"norowscopies", SGX_DEBUG2_NO_ROWS_COPIES,
    "SGX544: a write to a texture all of whose own buffers renders read waits for them, and a spare is brought up to date where the write goes too"},
   {"nodepmarks", SGX_DEBUG2_NO_DEP_MARKS,
    "SGX544: a draw marks only the textures its iterated samples read as in use, as before, not those its dependent reads do: one written or freed under such a render shows its new contents (wrong pictures)"},
   {"noindexbounds", SGX_DEBUG2_NO_INDEX_BOUNDS,
    "SGX544: every indexed draw reads all its indices for the smallest and largest, as before, not only once the buffer is written"},
   {"nobasepatch", SGX_DEBUG2_NO_BASE_PATCH,
    "SGX544: a program that holds a texture's address in its words is compiled again for a new one, as before, not only those words written"},
   {"samplepaths", SGX_DEBUG2_SAMPLE_PATHS,
    "SGX544: print the path each render target or linear buffer is sampled by (in place, with its layout, or through a twiddled CPU copy, and why), once a resource and path; a line to stderr on the draw path, so not by default: a write to a log on slow storage can block the frame for seconds"},
   {"novfetch", SGX_DEBUG2_NO_VFETCH,
    "SGX544: gather every vertex on the CPU, as before vfetch, not DMA F32 attributes from "
    "the vertex buffers' device copies and read 16-bit indices in place"},
   {"nospecpatch", SGX_DEBUG2_NO_SPEC_PATCH,
    "SGX544: a program whose uniform values alone changed is compiled again from its NIR, not "
    "given them patched into its limms (a template per value signature from probe compiles), "
    "and keeps folding arithmetic on them"},
   {"specpatchcheck", SGX_DEBUG2_SPEC_PATCH_CHECK,
    "SGX544: patch new uniform values in (over nospecpatch), and compile each patched program "
    "again for its values and report if the patched words differ"},
   {"nospecdyn", SGX_DEBUG2_NO_SPEC_DYN,
    "SGX544: a uniform component whose value moves keeps its value class in the program's value "
    "signature (its sign, and each special constant it passes through such as 0.25 or 1.0, a "
    "new template of two probe compiles and a compile), not one class for all of them"},
   {"nospecearly", SGX_DEBUG2_NO_SPEC_EARLY,
    "SGX544: a program that folded arithmetic on values that change is made again without the "
    "folding at their first change and its template at the next, as before, not both at the first"},
   DEBUG_NAMED_VALUE_END};

DEBUG_GET_ONCE_FLAGS_OPTION(sgx_drv_debug2, "SGX_DEBUG", sgx_drv_debug2_options, 0)
DEBUG_GET_ONCE_OPTION(sgx_dump_code, "SGX_DUMP_CODE", NULL)
/* the winsys's debugging aids: a pvrtrace log of this client (and memory
 * copies for its first n kicks), frames built but never sent from the n-th
 * on, idle time after every render */
DEBUG_GET_ONCE_OPTION(sgx_trace, "SGX_TRACE", NULL)
DEBUG_GET_ONCE_NUM_OPTION(sgx_trace_kicks, "SGX_TRACE_KICKS", 0)
DEBUG_GET_ONCE_NUM_OPTION(sgx_dry_run, "SGX_DRY_RUN", -1)
DEBUG_GET_ONCE_NUM_OPTION(sgx_frame_gap_us, "SGX_FRAME_GAP_US", 0)
/* frames in flight, 2 to 4 (4 by default): fewer trade throughput for
 * latency (an X desktop behind a game) */
DEBUG_GET_ONCE_NUM_OPTION(sgx_slots, "SGX_SLOTS", 0)
/* every draw its own programs and TA state; the parameter buffer's size */
DEBUG_GET_ONCE_BOOL_OPTION(sgx_state_always, "SGX_STATE_ALWAYS", false)
DEBUG_GET_ONCE_NUM_OPTION(sgx_pb_pages, "SGX_PB_PAGES", 0)
/* A USSE2 core's OpenGL ES 3.0 pieces (sgx_es3_544): GLSL ES 3.00, uniform blocks
 * (sgx_program.c usse2_push_blocks), 2D arrays, the ES 3.0 texture formats, gl_VertexID and
 * gl_InstanceID, transform feedback. On by default; SGX_ES3=0 or SGX_DEBUG=noes3: ES 2.0's set,
 * as the tablet ran it before (docs/porting/gles3-sgx544.md) */
DEBUG_GET_ONCE_BOOL_OPTION(sgx_es3, "SGX_ES3", true)

static bool
sgx_es3_wanted(void)
{
   return debug_get_option_sgx_es3() && !(sgx_drv_debug2 & SGX_DEBUG2_NO_ES3);
}

/* the USSE2 native integers. 0: none, and the state tracker is told so (ES 2.0's float path);
 * 1: every program has them (as SGX_DEBUG=nativeints); AUTO: the programs that need them have
 * them, the others run their integers as floats (sgx_program.c float_ints). Unset: AUTO with the
 * ES 3.0 pieces, 0 without them (SGX_ES3=0, noes3) */
#define SGX_NATIVE_INTS_OFF   0
#define SGX_NATIVE_INTS_AUTO  (-1)
#define SGX_NATIVE_INTS_UNSET (-2)
DEBUG_GET_ONCE_NUM_OPTION(sgx_native_ints, "SGX_NATIVE_INTS", SGX_NATIVE_INTS_UNSET)

static int64_t
sgx_native_ints_mode(void)
{
   int64_t m = debug_get_option_sgx_native_ints();

   if (m == SGX_NATIVE_INTS_UNSET)
      return sgx_es3_wanted() ? SGX_NATIVE_INTS_AUTO : SGX_NATIVE_INTS_OFF;
   return m;
}

/* whether a USSE2 core's programs may have the native integers (SGX_NATIVE_INTS, nativeints) */
static bool
sgx_usse2_ints(void)
{
   return sgx_native_ints_mode() != SGX_NATIVE_INTS_OFF ||
          (sgx_drv_debug & SGX_DEBUG_NATIVE_INTS);
}

const char *
sgx_dump_code_dir(void)
{
   return debug_get_option_sgx_dump_code();
}

static const char *
sgx_get_name(struct pipe_screen *pscreen)
{
   return sgx_screen(pscreen)->name;
}

bool
sgx_vis_counters(const struct sgx_screen *screen)
{
   return screen->dev && sgxws_vis_ok(screen->dev) &&
          !(sgx_drv_debug & SGX_DEBUG_NO_COUNTERS);
}

static const char *
sgx_get_vendor(struct pipe_screen *pscreen)
{
   return "Mesa";
}

static const char *
sgx_get_device_vendor(struct pipe_screen *pscreen)
{
   return "Imagination Technologies";
}

static int
sgx_get_screen_fd(struct pipe_screen *pscreen)
{
   return sgx_screen(pscreen)->fd;
}

bool
sgx_es3_544(const struct sgx_core *f)
{
   return f->usse == SGX_USSE2 && sgx_es3_wanted() && sgx_usse2_ints();
}

/* the GLSL feature level the state tracker wants before it offers what GLSL ES 3.00 needs of the
 * API (sgx_init_screen_caps) */
#define SGX544_ES3_GLSL_LEVEL  130
/* the switch that leaves a USSE2 core's level at 1.20, and so its ES contexts at 2.0 */
#define SGX544_ES3_VERSION_ENV "SGX_ES3_VERSION"
/* and with the GL 3.1 pieces, for core and compatibility contexts (GL 3.1's) */
#define SGX544_GL31_GLSL_LEVEL 140

/* a USSE2 core's color buffers: a pass each (sgx_draw544_vbo) with its ES 3.0 pieces, unless
 * SGX_DEBUG=nomrt; one otherwise */

static unsigned
sgx544_render_targets(const struct sgx_core *f)
{
   return sgx_es3_544(f) && !(sgx_drv_debug & SGX_DEBUG_NO_MRT) ? SGX544_RENDER_TARGETS_MAX : 1;
}

/* uniform blocks unless SGX_DEBUG=noubo, and only with the native integers */
static bool
sgx_ubos(const struct sgx_core *f)
{
   return (sgx_glsl130() || sgx_es3_544(f)) && !(sgx_drv_debug & SGX_DEBUG_NO_UBO);
}

/* vertex texture fetch unless SGX_DEBUG=novtf, and only with the native
 * integers (the compiler samples in a vertex program on that path, and the
 * sizes come from its integer block) */
bool
sgx_vtf(void)
{
   return sgx_glsl130() && !(sgx_drv_debug & SGX_DEBUG_NO_VTF);
}

/* buffer textures unless SGX_DEBUG=notbo, and only with the native integers
 * (a texelFetch's integer coordinate, the unpacking's integer ops) */
/* (set by sgx_screen_create for a USSE2 core with its GL 3.1 pieces: sgx_glsl130's switch stays
 * off there, and the compiler asks without a core) */
static bool sgx_tbo544;

bool
sgx_tbo(void)
{
   return (sgx_glsl130() || sgx_tbo544) && !(sgx_drv_debug & SGX_DEBUG_NO_TBO);
}

/* A USSE2 core's desktop OpenGL 3.1 pieces, with its ES 3.0 ones, unless SGX_DEBUG=nogl31: GLSL
 * 1.40 in core and compatibility contexts (the ES 3.0 path's integers, blocks and arrays, buffer
 * textures as loads: sgx_program_usse2.c usse2_push_tbos), GL_FRAMEBUFFER_SRGB (its sRGB targets
 * encoded by the program, a linear view a plain one) and 1D arrays (the 2D arrays a texel high they
 * are sampled as: sgx544_tex_is_array).
 * docs/GL31-SGX544.md has the gates Mesa's compute_version checks and what each rests on */
bool
sgx_gl31_544(const struct sgx_core *f)
{
   return sgx_es3_544(f) && !(sgx_drv_debug2 & SGX_DEBUG2_NO_GL31);
}

/* whether a core's programs may pass varyings past the sets through memory (sgx_program.c
 * spill_varyings, spill_varyings544), so the GL 3.0 counts above the sets are claimed: not a
 * host-tiled core; USSE2 with its ES 3.0 pieces, whose integers the records' addresses need */
bool
sgx_vary_mem(const struct sgx_core *f)
{
   if (f->usse == SGX_USSE2)
      return sgx_es3_544(f) && !(sgx_drv_debug & SGX_DEBUG_NO_BIGVARY);
   return sgx_bigvary() && !f->host_tiled;
}

/* geometry shaders as GPU passes (sgx_draw.c gs_draw) with SGX_DEBUG=gs,
 * on GLSL 1.40's stack (a USSE1 core's: the passes are its programs) */
bool
sgx_gs(const struct sgx_core *f)
{
   return f->usse != SGX_USSE2 && sgx_ubos(f) && sgx_tbo() && (sgx_drv_debug & SGX_DEBUG_GS);
}

static void
sgx_init_shader_caps(struct pipe_screen *pscreen)
{
   const struct sgx_core *f = sgx_screen(pscreen)->core;
   const bool gs = sgx_gs(f) && !f->host_tiled;

   for (unsigned s = MESA_SHADER_VERTEX; s <= MESA_SHADER_FRAGMENT; s++) {
      struct pipe_shader_caps *caps =
         (struct pipe_shader_caps *)&pscreen->shader_caps[s];

      if (s == MESA_SHADER_GEOMETRY && gs) {
         /* (the pass: the vertex shader's inputs from records; its
          * uniforms, texture units and blocks after the vertex shader's,
          * the units and blocks within the vertex stage's) */
         caps->max_instructions = caps->max_alu_instructions =
            caps->max_tex_instructions = 16384;
         caps->max_control_flow_depth = 32;
         caps->max_inputs = 16;
         /* GL 3.2's 128 components (past the varying sets: the copy that
          * loads its slots) */
         caps->max_outputs = SGX_GS_MAX_OUT;
         /* GL 3.2's 1024, past what st keeps for its lowered clip planes and
          * point size (clip_planes 0, point_size_fixed) */
         caps->max_const_buffer0_size = (1024 + 4 * 8 + 4) * sizeof(float);
         caps->max_const_buffers = sgx_ubos(f) ? 1 + SGX_MAX_UBOS : 1;
         caps->indirect_const_addr = true;
         caps->max_temps = f->gl_max_temps;
         caps->integers = true;
         if (sgx_vtf())
            caps->max_texture_samplers = caps->max_sampler_views =
               SGX_K_SIZE_UNITS;
         continue;
      }
      if (s != MESA_SHADER_VERTEX && s != MESA_SHADER_FRAGMENT)
         continue;

      caps->max_instructions = caps->max_alu_instructions =
         caps->max_tex_instructions = 16384;
      /* 8: st then doesn't pack varyings (st_extensions.c), so every varying
       * keeps a texture coordinate set of its own, as the DDK's compiler
       * allocates them; a projected or plain read of a whole varying is then
       * sampled by the PDS before the shader runs, not by the shader. A
       * host-tiled core has five sets: 9, so st packs them (with no
       * transform feedback to make it). st packs them with transform
       * feedback on too, unless the screen sets max_unpacked_varyings
       * (mesa/patches/0028): the SGX544 does, below, so its varyings stay
       * unpacked beside transform feedback. The SGX545 leaves it at 0 and
       * packs with transform feedback on, as it always has */
      caps->max_tex_indirections = f->host_tiled ? 9 : 8;
      caps->max_control_flow_depth = 32;
      /* ISA.md: 16 attributes, 10 texture coordinate sets on the SGX545 */
      caps->max_inputs = s == MESA_SHADER_VERTEX ? f->vs_inputs : f->fs_inputs;
      /* The linker counts a whole vec4 for each built-in varying, but the SGX544's sets take only what is
       * read of them (sgx_program.c assign_varyings): eight coordinates of two components, two colors
       * and fog are seven sets. Each color, back color and fog counts beside the eight then, and a
       * program that really needs more sets fails at link (sgx_create_shader_state) */
      if (f->usse == SGX_USSE2 && s == MESA_SHADER_FRAGMENT)
         caps->max_inputs += SGX_BUILTIN_VARYING_SLOTS;
      /* GL 3.0's 16 varyings (sgx_bigvary): the vectors past the sets in
       * memory (sgx_program.c spill_varyings) */
      if (s == MESA_SHADER_FRAGMENT && sgx_vary_mem(f))
         caps->max_inputs = MAX2(caps->max_inputs, 16);
      /* GL 3.2's 128 from a geometry shader (gl_MaxFragmentInputComponents;
       * the vertex shader's stay 16 vectors, max_varyings) */
      if (s == MESA_SHADER_FRAGMENT && gs)
         caps->max_inputs = MAX2(caps->max_inputs, 32);
      /* (sgx_bigvary's ES 3.0 counts: st's max_varyings_es) */
      /* fragment: one output a pass, so as many as color buffers (MRT a
       * pass a buffer): GL 3.0's 8.  A host-tiled core draws buffer 0 only */
      caps->max_outputs = s == MESA_SHADER_VERTEX
                             ? f->vs_outputs + (f->usse == SGX_USSE2 ? SGX_BUILTIN_VARYING_SLOTS : 0)
                          : f->usse == SGX_USSE2 ? sgx544_render_targets(f)
                          : (sgx_drv_debug & SGX_DEBUG_NO_MRT) || f->host_tiled
                             ? 1
                             : 8;
      if (s == MESA_SHADER_VERTEX && sgx_vary_mem(f))
         caps->max_outputs = MAX2(caps->max_outputs, 17);
      /* Constants live in SA registers, sa9 (sa10 in a vertex program) to
       * sa127.  How many uniforms that holds depends on the program: only
       * the constants it uses go there, and mediump ones two to a register
       * (dEQP's nested struct arrays of mat4 fit in a fragment program, and
       * failed at a limit of 24 vec4).  The constants that don't fit are
       * loaded from a block in memory (ld.a.d, sgxws_const_mem), so the
       * limit is SGX_MAX_FS_UNIFORMS (256, GL 3.0's) for a fragment program,
       * and SGX_MAX_VS_UNIFORMS (384) for a vertex program: Direct3D 9's
       * vs_2_0 has 256 float constants, which games ported through a
       * D3D9-to-GL layer declare as one vec4 array (mesa/tests/sgx_vconst),
       * and librw's skinning takes 64 mat4 and its lights on top.  A vertex
       * program gets the 9 vec4 st keeps for lowered clip planes and point
       * size on top, a fragment one the 1 its alpha test keeps (mesa/tests/
       * sgx_es3uniforms reads the 256th through an index from an attribute) */
      caps->max_const_buffer0_size =
         s == MESA_SHADER_VERTEX ? SGX_MAX_VS_CONST_DWORDS * sizeof(float)
                                 : SGX_MAX_FS_CONST_DWORDS * sizeof(float);
      /* and 12 uniform blocks (unless SGX_DEBUG=noubo, with the native integers: the
       * float path makes a block offset a float): the compiler's ld.a.d
       * from the address the driver puts in constant SGX_K_UBO + n, of a
       * copy the winsys makes in the frame (sgxws_ubo) */
      caps->max_const_buffers = sgx_ubos(f) ? 1 + SGX_MAX_UBOS : 1;
      /* u[i]: indexed from SA, or from the block when the array doesn't fit
       * (without it GLSL selects over the whole array, a load per element) */
      caps->indirect_const_addr = true;
      caps->max_temps = f->gl_max_temps;
      /* GLSL 1.30's integers (the compiler's native_integers), unless
       * SGX_DEBUG=noglsl130; a USSE2 core with the native-integer switch
       * (SGX_NATIVE_INTS=1 or -1, or SGX_DEBUG=nativeints) reports them too,
       * at ES 2.0's feature level */
      caps->integers = sgx_glsl130() || (f->usse == SGX_USSE2 && sgx_usse2_ints());
      /* vertex texture fetch (sgx_vtf): the compiler's dependent smp at
       * LOD 0 with its state in the vertex program's SA (ISA.md "Vertex
       * texture fetch"); the 16 units docs/GL3.md lists, their sizes in the
       * native-integer block (SGX_K_SIZE_UNITS) */
      if (s == MESA_SHADER_VERTEX && sgx_vtf())
         caps->max_texture_samplers = caps->max_sampler_views =
            SGX_K_SIZE_UNITS;
      /* the SGX544's: an explicit-lod smp at each read, its state words loaded by the program
       * (sgx2_compile.c s2_emit_dep_tex, usse2-isa.md "0x1c, texture reads in a vertex
       * program"), as many units as the pixel program's; SGX_DEBUG=novtf: none */
      else if (s == MESA_SHADER_VERTEX && f->usse == SGX_USSE2 &&
               !(sgx_drv_debug & SGX_DEBUG_NO_VTF))
         caps->max_texture_samplers = caps->max_sampler_views = f->samplers;
      /* the SGX530's: the draw module samples them on the CPU
       * (sgx_draw530_vtf) */
      if (s == MESA_SHADER_VERTEX && f->host_tiled && sgx_draw530_vtf())
         caps->max_texture_samplers = caps->max_sampler_views = f->samplers;
      if (s == MESA_SHADER_FRAGMENT) {
         caps->max_texture_samplers = caps->max_sampler_views = f->samplers;
         /* mediump and lowp in 16 bits (F16 iteration, fmad16, F16/C10
          * uniforms), as the DDK computes them: the varyings, texture and
          * clipping A/B cases are byte-identical to the DDK with it
          * (sgx_varyab.sh, _texproj, _texshape, _nearclip), and the bench
          * world runs 24-28 FPS against 20-27 in F32.  SGX_F16=0 keeps F32 */
         caps->fp16 = caps->glsl_16bit_consts =
            f->f16 && !(sgx_drv_debug & SGX_DEBUG_NO_F16);
      }
   }
}

static void
sgx_init_screen_caps(struct pipe_screen *pscreen)
{
   struct sgx_screen *screen = sgx_screen(pscreen);
   const struct sgx_core *f = screen->core;
   struct pipe_caps *caps = (struct pipe_caps *)&pscreen->caps;

   u_init_pipe_screen_caps(pscreen, 1);
   caps->graphics = true;
   caps->npot_textures = true;
   /* sampler-view swizzles, applied in the fragment shader (sgx_fs_for):
    * EXT_texture_swizzle, and the swizzle parameters glamor sets on GLES
    * (patch 0005) */
   caps->texture_swizzle = true;
   /* the border color comes from the program after the swizzle has gone on
    * the texel (sgx_program.c lower_border): st swizzles it (piglit texwrap
    * bordercolor swizzled) */
   caps->texture_border_color_quirk = PIPE_QUIRK_TEXTURE_BORDER_COLOR_SWIZZLE_NV50;
   /* GPU resets reported (sgx_get_device_reset_status): ARB_robustness */
   caps->device_reset_status_query = true;
   /* ES 3.0's 15 varying vectors and more, over the ten sets' 40
    * components (patch 0012), and on the SGX545 GL 3.0's 64 components
    * too: the vectors past the sets go through memory (sgx_program.c
    * spill_varyings).  A program they still don't hold fails at link
    * (sgx_create_shader_state).  SGX_DEBUG=nobigvary: 8 */
   if (sgx_bigvary() || sgx_vary_mem(f))
      caps->max_varyings_es = 16;
   if (sgx_vary_mem(f))
      caps->max_varyings = 16;
   /* The SGX544's varyings stay unpacked beside transform feedback (max_tex_indirections) in a
    * program of up to its pixel task's eight sets; the linker packs a larger one
    * (mesa/patches/0028), which then fits more varyings in the eight. Packed, glmark2
    * jellyfish's texture coordinate shared a set with another varying and was read by the
    * shader: 20 words and two samples a pixel instead of 13 and one */
   if (f->usse == SGX_USSE2 && !f->host_tiled)
      caps->max_unpacked_varyings = SGXWS_544_PIXEL_ITERS_MAX;
   /* blending is shader code (STATE.md section 3): any equation per channel */
   caps->blend_equation_separate = true;
   /* no separate stencil surface: st combines a depth-only and a stencil-only
    * attachment into one Z24_UNORM_S8_UINT resource (st_atom_framebuffer.c),
    * which is what a GL_STENCIL_INDEX8 renderbuffer needs to be complete */
   caps->depth_stencil_combine = true;
   caps->uma = true;
   /* system RAM backs every buffer (the general heap's 2.8 GB of GPU
    * addresses take what the texture heap can't), so the share of it
    * other UMA drivers report. 0 left wined3d's default budget, which
    * a D3D8 game ran out of (#72) */
   caps->video_memory =
      os_get_gpu_heap_size(OS_GPU_HEAP_SIZE_HEURISTIC, NULL) >> 20;
   /* the kernel's scheduler takes a context's priority (glamor asks for
    * high, so X's copies don't queue behind a game's frames) */
   if (screen->info->priorities)
      caps->context_priority_mask = PIPE_CONTEXT_PRIORITY_LOW |
                                    PIPE_CONTEXT_PRIORITY_MEDIUM |
                                    PIPE_CONTEXT_PRIORITY_HIGH;
   /* EXT_multisampled_render_to_texture: a surface asks for 4 samples over
    * a texture that keeps one.  The frame renders 4x (rt->samples) and the
    * PBE resolves each tile into the 1-sample texture as it stores it
    * (docs/STATE.md "Multisampling (4x)"), so no 4-sample storage exists */
   caps->surface_sample_count = true;
   /* ARB_texture_multisample: a multisample texture's 4 samples a texel are
    * a 2D texture twice as wide and high (sgx_resource.ms), rendered
    * supersampled at one sample a pixel (sgx_ss: 4x the shading of a 4x
    * renderbuffer, which keeps the hardware's resolve), and texelFetch
    * reads one of them there (lower_tex_ms).  Color formats only
    * (sgx_ms_texture_format) */
   caps->texture_multisample =
      sgx_glsl130() && screen->info->rt_max_samples >= 4;
   /* a texture can be a render target: no bigger than the kernel takes one */
   caps->max_texture_2d_size =
      MIN3(f->max_texture_size, screen->info->rt_max_width,
           screen->info->rt_max_height);
   /* a texture as large as the sampler's words take; a render target, a texture's level included,
    * no larger than the kernel takes one: st's renderbuffers and viewports stop there, and an
    * attachment past it leaves a framebuffer unsupported (mesa/patches/0023). On the SGX544 the
    * texture is 4096 and the target 3072 (2048 with a kernel older than that): a compositor's
    * window wider than the target (gtk4 at scale 2) is still a texture */
   caps->max_texture_2d_size = f->max_texture_size;
   /* (the core's own limit too: the winsys records no larger frame, whatever the kernel says) */
   caps->max_render_target_size =
      MIN3(f->max_texture_size, MIN2(screen->info->rt_max_width, f->rt_max_width),
           MIN2(screen->info->rt_max_height, f->rt_max_height));
   caps->max_texture_cube_levels = f->max_cube_levels;
   /* ARB_seamless_cube_map and AMD_seamless_cubemap_per_texture: the
    * sampler's seamless_cube_map, filtered across the faces in the program
    * as ES 3.0's always is (lower_seamless_cube; the TPU has no seamless
    * mode, GL3.md H8), which needs the native integers.  Desktop GL sets
    * it only when the app asks */
   caps->seamless_cube_map = caps->seamless_cube_map_per_texture =
      sgx_glsl130();
   /* 3D textures: volumes to 256 (ES 3.0's minimum, the ICD's size)
    * (sgx_tex_volume); with SGX_DEBUG=notex3d one texel, sampled as a 1x1
    * 2D texture (sgx_program.c lower_tex_3d).  0 would refuse every
    * glTexImage3D, and wined3d makes 1x1x1 ones at start-up for its unbound
    * units (issue #5) */
   caps->max_texture_3d_levels = sgx_tex3d() ? 9 : 1;
   /* uniform blocks (sgx_ubos): 64 KiB, as most drivers have (GL 3.1
    * asks 16 KiB, and st takes ARB_uniform_buffer_object at no less; piglit's
    * generated blocks reach 32 KiB). Each is copied into the frame
    * (sgx_draw.c record_ubo) and read by ld.a.d from any offset, so the
    * size costs nothing a program doesn't bind, and any offset will do */
   if (sgx_ubos(f))
      caps->max_constant_buffer_size = SGX_UBO_BYTES;
   caps->constant_buffer_offset_alignment = 16;
   /* buffer textures (sgx_tbo): texelFetch is ld from the buffer's
    * device copy, every format unpacked in the shader (lower_tbo), so any
    * swizzle (not rgba_only, which compatibility contexts refuse).  An
    * offset of 16 keeps the texels' words aligned. 2^27 texels: GL asks for
    * 65536, and a texel's byte offset stays in 32 bits */
   if (sgx_tbo()) {
      caps->texture_buffer_objects = true;
      caps->max_texel_buffer_elements =
         f->usse == SGX_USSE2 ? SGX544_TBO_MAX_TEXELS : SGX_TBO_MAX_TEXELS;
      caps->texture_buffer_offset_alignment = 16;
   }
   /* GL 3.2's least (SGX_DEBUG=gs): every primitive pays its slots */
   if (sgx_gs(f) && !f->host_tiled) {
      caps->max_geometry_output_vertices = 256;
      caps->max_geometry_total_output_components = 1024;
   }
   /* ARB_color_buffer_float unless SGX_DEBUG=nocbf: the driver has no color
    * clamp of its own, so st clamps with fsat in the shader as GL's state
    * asks. Mesa leaves the extension out of core contexts */
   caps->vertex_color_unclamped = !(sgx_drv_debug & SGX_DEBUG_NO_CBF);
   /* occlusion queries, ARB_occlusion_query2, EXT_occlusion_query_boolean
    * (sgx_state.c): in the ISP's visibility registers when the kernel and
    * microkernel collect them (sgxws_vis_ok), else #52's store.  Without the
    * cap Mesa still exposes ARB_occlusion_query and answers every query 0
    * itself, and an engine culls what it sees */
   caps->occlusion_query = !(sgx_drv_debug & SGX_DEBUG_NO_OCCLUSION);
   /* NV_conditional_render and ARB_conditional_render_inverted on them,
    * checked on the CPU (sgx_state.c sgx_render_condition) */
   caps->conditional_render = caps->conditional_render_inverted =
      caps->occlusion_query;
   /* a pass a color buffer (sgx_draw_vbo), so GL 3.0's 8 (a draw runs once
    * for each buffer its shader writes); SGX_DEBUG=nomrt for one.  A
    * host-tiled core (sgx_draw530_vbo) draws buffer 0 only: one, so
    * gl_FragData has one element and gl_FragData[i] stores to it */
   caps->max_render_targets =
      (sgx_drv_debug & SGX_DEBUG_NO_MRT) || f->host_tiled ? 1 : 8;
   /* each target's pass has its own color epilogue (sgx_blend_rt): its own
    * blend and color mask, GL_EXT_draw_buffers2 and
    * GL_ARB_draw_buffers_blend (Portal and other Source games use
    * glColorMaskIndexedEXT, issue #5) */
   caps->indep_blend_enable = caps->indep_blend_func = true;
   /* textureLod (and textureGrad, lowered to it: sgx_lower_tex) in a fragment
    * shader: a dependent smp with its LOD (ARB_shader_texture_lod) */
   caps->fragment_shader_texture_lod = true;
   /* EXT_texture_array (2D arrays; lower_tex_array), with the native
    * integers (sgx_glsl130) */
   if (sgx_glsl130() || sgx_es3_544(f))
      caps->max_texture_array_layers = 256;
   /* OES_texture_half_float_linear: F16 textures are F32 planes the TPU
    * doesn't filter; LINEAR at one level is four taps in the shader
    * (sgx_tex_float_planes, lower_srgb_filter).  With them (sgx_glsl130) */
   caps->texture_half_float_linear = sgx_glsl130();
   /* the SGX544's sampler filters them itself (sgx544-a31.md Q2, the sweep) */
   if (screen->core->usse == SGX_USSE2)
      caps->texture_half_float_linear = true;
   /* EXT_transform_feedback (sgx_xfb): the vertex program stores the
    * captured outputs (docs/GL3.md H4), at Intel's ICD's four buffers and
    * 64 interleaved components.
    * A separate buffer holds one varying: its components are each a store
    * of its own (sgx_compile.c emit_xfb), so the width of a varying is not
    * a record width, and the store's 7-bit dword offset (128) is nowhere
    * near.  What a varying does cost is a row per line of the matrix, one
    * set of the ten the fragment program reads it back from (docs/STATE.md
    * "TSP word 0"), so a mat4[2] is 32 components and eight sets: 32 is
    * what one varying can be, and a program whose varyings together pass
    * the forty components fails the link with that reason.  Interleaved
    * stays at one vertex's 64 dwords under the same offset.  The compiler's
    * table (SGX_MAX_XFB_COMPONENTS) holds the most a program captures: four
    * separate buffers full, or one interleaved one (no
    * ARB_transform_feedback3 or ARB_enhanced_layouts to fill four) */
   static_assert(4 * 32 <= SGX_MAX_XFB_COMPONENTS &&
                 64 <= SGX_MAX_XFB_COMPONENTS,
                 "a capture the transform feedback caps allow fits the table");
   /* (a USSE2 core with its ES 3.0 pieces: captured by a pass of its own, sgx_draw544.c capture_draws) */
   if (sgx_xfb() || sgx_es3_544(f)) {
      caps->max_stream_output_buffers = 4;
      caps->max_stream_output_separate_components = 32;
      caps->max_stream_output_interleaved_components = 64;
      /* ARB_transform_feedback2: a resume appends at the target's written
       * offset (sgx_set_so_targets); glDrawTransformFeedback's count is
       * written / stride (sgx_draw_vbo).  WebGL 2 on desktop GL below 4.0
       * needs it */
      caps->stream_output_pause_resume = true;
   }
   /* GL_FRAMEBUFFER_SRGB: st hands over a linear view of the buffer when it's
    * off, the sRGB one (encoded: lower_srgb_output) when on; with the sRGB
    * render targets (sgx_glsl130) */
   caps->dest_surface_srgb_control = sgx_glsl130();
   /* the SGX544's sRGB BGRA8888 target is encoded by the program (the specialization's rt_srgb,
    * from the surface's format), so st's linear view of it with GL_FRAMEBUFFER_SRGB off is a plain
    * target: EXT_framebuffer_sRGB, GL 3.0's (and ES's EXT_sRGB_write_control) */
   if (sgx_gl31_544(f))
      caps->dest_surface_srgb_control = true;
   /* GLSL 1.30 and GLSL ES 3.00 with the native integers
    * (EXT_texture_integer); 1.40 with uniform blocks and buffer textures as
    * well (SGX_DEBUG=notbo keeps 1.30), Mesa taking it only with GL 3.1;
    * 1.20 and 1.00 with SGX_DEBUG=noglsl130 */
   caps->glsl_feature_level = caps->glsl_feature_level_compatibility =
      sgx_gs(f) && !f->host_tiled ? 150
      : sgx_ubos(f) && sgx_tbo()  ? 140
      : sgx_glsl130()             ? 130
                                  : 120;
   /* A USSE2 core's ES 3.0 pieces: GLSL 1.30 for the core and ES profiles alone, which is where
    * the state tracker turns on what GLSL ES 3.00 needs of it (native integers in the API,
    * OES_depth_texture_cube_map, ARB_ES3_compatibility); the compatibility profile keeps 1.20, so
    * desktop OpenGL stays 2.1.  It is the last piece Mesa needs to compute OpenGL ES 3.0 itself
    * (main/version.c compute_version_es2), and then every ES context is a 3.0 one, a request for
    * 2.0 too, with ES 3.0's sampling rules (seamless cube maps, magnification up to a LOD of 0).
    * SGX_ES3_VERSION=0 keeps 1.20: ES 2.0 contexts as before, ES 3.0 only with
    * MESA_GLES_VERSION_OVERRIDE=3.0 */
   if (sgx_es3_544(f) && debug_get_bool_option(SGX544_ES3_VERSION_ENV, true) &&
       caps->glsl_feature_level < SGX544_ES3_GLSL_LEVEL)
      caps->glsl_feature_level = SGX544_ES3_GLSL_LEVEL;
   /* With its GL 3.1 pieces (sgx_gl31_544): GLSL 1.40 for core and compatibility contexts alike,
    * the ES 3.0 path's integers, blocks and 2D arrays and the buffer textures (sgx_tbo) under it,
    * which Mesa turns into desktop OpenGL 3.1 (main/version.c compute_version, docs/GL31-SGX544.md).
    * GLSL ES stays 3.00, so ES contexts are the 3.0 ones they were */
   if (sgx_gl31_544(f) && sgx_ubos(f) && sgx_tbo())
      caps->glsl_feature_level = caps->glsl_feature_level_compatibility = SGX544_GL31_GLSL_LEVEL;
   caps->essl_feature_level = sgx_glsl130() || sgx_es3_544(f) ? 300 : 100;
   caps->max_viewports = 1;
   /* EXT_clip_control (ARB_clip_control): both clip depth ranges, [-1,1] and
    * [0,1], are the TA's viewport z offset and scale, which st fills from the
    * mode ([0,1]: scale f-n, offset n; STATE.md "Viewport"), and the clip
    * origin is the sign of the y scale, which st flips, so the viewport goes
    * through as it is.  The TA clips to [-w,w] in z either way, so a [0,1]
    * draw's vertex program clips z >= 0 itself (add_halfz_clip_plane;
    * docs/GL3.md "GL_EXT_clip_control") */
   caps->clip_halfz = true;
   /* ARB_depth_clamp: with no z-clip control known, a clamped draw's
    * programs keep z inside and write the clamped depth (lower_dclamp_vs/_fs:
    * a vec2 varying and gl_FragDepth) */
   caps->depth_clip_disable = sgx_glsl130();
   caps->vendor_id = screen->info->pci_vendor;
   caps->device_id = screen->info->pci_device;
   caps->fs_coord_origin_upper_left = true;
   caps->fs_coord_pixel_center_half_integer = true;
   caps->min_line_width = caps->min_line_width_aa = 1;
   caps->min_point_size = caps->min_point_size_aa = 1;
   caps->max_line_width = caps->max_line_width_aa = f->line_width_max;
   caps->max_point_size = caps->max_point_size_aa = f->point_size_max;
   caps->point_size_granularity = caps->line_width_granularity = 0.1f;
   caps->max_texture_lod_bias = 16;
   /* What desktop GL has and the hardware does in the shader: st lowers the
    * alpha test to a discard, two-sided color to a select on the face, and
    * gives every vertex program a point size (fixed function's points; a GLES
    * vertex program writes its own) */
   caps->alpha_test = false;
   caps->two_sided_color = false;
   /* a USSE2 core reads the face from a special register (sgx2_compile.c s2_emit_front_face): an
    * intrinsic, not an input */
   caps->fs_face_is_integer_sysval = f->usse == SGX_USSE2;
   /* glShadeModel(GL_FLAT): st makes the colors flat inputs, iterated flat
    * (sgx_iter_info.flat) */
   caps->flatshade = false;
   caps->point_size_fixed = PIPE_POINT_SIZE_LOWER_ALWAYS;
   caps->clip_planes = 0;
   caps->texture_transfer_modes = 0;
   caps->max_vertex_element_src_offset = 2047;
   /* the draw gathers vertices from wherever they are, so client arrays
    * needn't be copied into upload buffers first (u_vbuf's copy would be a
    * second memcpy of every client-array draw) */
   caps->user_vertex_buffers = true;
   /* one draw per instance, gl_InstanceID in a vertex constant, instanced
    * elements fetched per instance from their first one on (sgx_draw_vbo) */
   caps->vs_instanceid = caps->vertex_element_instance_divisor =
      caps->start_instance = true;
   /* split at the restart index on the CPU (sgx_draw_vbo) */
   caps->primitive_restart = caps->primitive_restart_fixed_index = true;
   /* attachments of different sizes: a render is their intersection, and a
    * depth buffer's ZLS buffer is loaded only at the size that stored it
    * (begin_frame); st turns ARB_framebuffer_object on with it, and with it
    * GL_RENDERBUFFER_SAMPLES (docs/GL3.md) */
   caps->mixed_framebuffer_sizes = true;
   /* linear render targets, over powervr_sgx */
   if (sgxws_dev_has_dmabuf(sgx_screen(pscreen)->dev))
      caps->dmabuf = DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT;

   /* The SGX544 (USSE2) draws in sgx_draw544_vbo, not in sgx_draw.c's
    * paths the caps above describe; it reports only what that draw does,
    * so that an application skips what it would otherwise draw nothing
    * with (docs/porting/gl21.md) */
   if (f->usse == SGX_USSE2) {
      /* color buffers a pass each with the ES 3.0 pieces (sgx544_render_targets), one
       * otherwise. Each pass builds its own epilogue and program variant from its target's blend
       * (sgx544_blend_options, sgx_blend_rt), so with several targets each may blend and mask its
       * own way: GL_EXT_draw_buffers2, ARB_draw_buffers_blend and so ES's
       * EXT/OES_draw_buffers_indexed. SGX_DEBUG=noindepblend: one blend state for them all. */
      caps->max_render_targets = sgx544_render_targets(f);
      caps->indep_blend_enable = caps->indep_blend_func =
         caps->max_render_targets > 1 && !(sgx_drv_debug2 & SGX_DEBUG2_NO_INDEP_BLEND);
      /* the tile's color read by the program (o0 in a translucent pass holds it until the
       * epilogue: the backend's load_output, as lower_srgb_blend544's), for one color output:
       * KHR_blend_equation_advanced, which st lowers to such a read and the blend in the program
       * (not EXT_shader_framebuffer_fetch, which wants it for every target). Not coherent: a
       * pass a draw. SGX_DEBUG=noadvblend: none */
      caps->fbfetch = sgx_es3_544(f) && !(sgx_drv_debug2 & SGX_DEBUG2_NO_ADV_BLEND) ? 1 : 0;
      /* EXT_multisampled_render_to_texture, when the kernel renders 4x */
      caps->surface_sample_count = screen->info->rt_max_samples > 1;
      /* no volume layout in the sampler words: the pixel program reads the slices as
       * tiles (sgx_lower_slices) */
      caps->max_texture_3d_levels = SGX544_TEX_3D_LEVELS;
      /* a 24-bit depth texture is sampled as its bytes and compared in the
       * shader (sgx544_tex_is_z24, lower_z24_unpack): ARB_shadow, GL 1.4's
       * gate.  A render into one is read back on the CPU for its samples
       * (SGX_DEPTH_RT_TEXTURE), which OES_depth_texture needs too */
      caps->texture_shadow_map = true;
      /* no sampler word is known for a border: the texture is clamped to its edge and the
       * pixel program puts the border color in (sgx544_border). The mirrored clamps have
       * neither */
      caps->texture_border_clamp = true;
      /* a pixel program writes its depth with depthf (sgx2_compile.c s2_emit_depth):
       * EXT_frag_depth, and ES 3.0's gl_FragDepth */
      caps->frag_depth = true;
      /* occlusion queries in the ISP's result words alone, when the kernel collects them: 0 or
       * 1, whether any sample passed, never how many (sgx_state.c query_result) */
      caps->occlusion_query = caps->occlusion_query && sgx_vis_counters(screen);
      /* (so SAMPLES_PASSED has 0 counter bits: mesa/patches/0020) */
      caps->occlusion_query_boolean = true;
      caps->conditional_render = caps->conditional_render_inverted = caps->occlusion_query;
      /* the pixel program discards what is below z = 0 (sgx_program.c add_halfz_distance) */
      caps->clip_halfz = sgx_usse2_discard_on();
      /* one draw per instance and instanced elements fetched per instance
       * on the CPU (sgx_draw544_vbo); gl_InstanceID is an input that draw
       * fills (sgx_es3_544) */
      caps->vs_instanceid = sgx_es3_544(f);
   }
}

/* A planar format's planes are read back as they were stored, one channel a
 * plane.  A packed 10:10:10:2 is one plane a channel too, but its planes would
 * have to come back packed, which no piece gives it yet (docs/GL3.md: "10:10:10:2
 * retired, the packed word is missing"), so an array or a volume of one keeps
 * the answer a 2D texture gets (st degrades it, as it did before) */
static bool
tex_planes_sampled(enum pipe_format format)
{
   return format != PIPE_FORMAT_R10G10B10A2_UNORM;
}

/* The SGX544's 24-bit depth textures may be rendered into, and with that OES_depth_texture is
 * offered: the depth a render stored is read back on the CPU and written into the sampled copy
 * (sgx_resource_zls_for_sampling; sgx_gl21_544 depthrt). SGX_DEPTH_RT_TEXTURE=0: not, as before */
DEBUG_GET_ONCE_BOOL_OPTION(sgx_depth_rt_texture, "SGX_DEPTH_RT_TEXTURE", true)

static bool
sgx_is_format_supported(struct pipe_screen *pscreen, enum pipe_format format,
                        enum pipe_texture_target target, unsigned sample_count,
                        unsigned storage_sample_count, unsigned usage)
{
   /* a buffer texture's format: unpacked in the shader (lower_tbo) */
   if (target == PIPE_BUFFER && (usage & PIPE_BIND_SAMPLER_VIEW)) {
      if (!sgx_tbo() || !sgx_tbo_format(format))
         return false;
      usage &= ~PIPE_BIND_SAMPLER_VIEW;
      if (!usage)
         return true;
   }
   if (MAX2(1, sample_count) != MAX2(1, storage_sample_count))
      return false;
   /* sRGB R8 and RG8 (EXT_texture_sRGB_R8, _RG8) are sampled only, as OpenGL ES has them: kept
    * decoded as half floats (sgx544_tex_srgb_half), which a target never is */
   if ((usage & PIPE_BIND_RENDER_TARGET) && sgx_screen(pscreen)->core->usse == SGX_USSE2 &&
       (format == PIPE_FORMAT_R8_SRGB || format == PIPE_FORMAT_R8G8_SRGB))
      return false;
   /* 4x: 2x2 samples a pixel, resolved by the PBE as each tile is stored
    * (STATE.md "Multisampling (4x)"), when the kernel makes 4x targets.  A
    * color or depth/stencil target (a renderbuffer, no sampler), or the
    * surface of EXT_multisampled_render_to_texture over a 1-sample texture:
    * that texture is sampled, but what it holds is the resolved pixel */
   if (sample_count > 1) {
      /* a sampler alone: a multisample texture (st's TexStorage and
       * MAX_*_TEXTURE_SAMPLES; renderbuffers and
       * EXT_multisampled_render_to_texture ask with a target bind), whose
       * samples need a format sgx_resource.ms takes and a 4x target */
      bool ms_tex =
         usage == PIPE_BIND_SAMPLER_VIEW && pscreen->caps.texture_multisample;
      /* a multisample array is a texture (no renderbuffer has layers):
       * a layer renders into its samples' layer too */
      bool ms_arr = target == PIPE_TEXTURE_2D_ARRAY &&
                    pscreen->caps.texture_multisample &&
                    !(usage & PIPE_BIND_DEPTH_STENCIL);

      if (sample_count != 4 || sgx_screen(pscreen)->info->rt_max_samples < 4 ||
          (target != PIPE_TEXTURE_2D && !ms_arr) ||
          (usage & ~(PIPE_BIND_RENDER_TARGET | PIPE_BIND_DEPTH_STENCIL |
                     PIPE_BIND_SAMPLER_VIEW)))
         return false;
      if ((ms_tex || ms_arr) &&
          (!sgx_ms_texture_format(sgx_screen(pscreen), format) ||
           !sgx_is_format_supported(pscreen, format, PIPE_TEXTURE_2D, 4, 4,
                                    PIPE_BIND_RENDER_TARGET)))
         return false;
   }

   if (usage &
       (PIPE_BIND_DISPLAY_TARGET | PIPE_BIND_SCANOUT | PIPE_BIND_SHARED)) {
      /* windows and pbuffers: the PBE's BGRA8888 (STATE.md section 4) */
      if (format != PIPE_FORMAT_B8G8R8A8_UNORM &&
          format != PIPE_FORMAT_B8G8R8X8_UNORM)
         return false;
   }
   /* The SGX544 (USSE2): its programs write the target's BGRA8888 word and
    * the end-of-tile task stores it as it is (sgx544_words.h,
    * SGX544_EOT_R0_CHAN_VAL_TARGET); no store order that swaps R and B has
    * run, so RGBA8 is not a target there (st picks BGRA8888 for GL_RGBA) */
   /* With its ES 3.0 pieces, 32-bit words too, a word a channel and a pass a plane, which the
    * program hands over as they are (sgx544_rt_words): ES 3.0's R32I, R32UI, RG32I, RG32UI, RGBA32I
    * and RGBA32UI (and the float ones beside them), one sample, never blended, as 2D targets (the
    * fragment shader executor's dEQP cases read their results that way) */
   if ((usage & PIPE_BIND_RENDER_TARGET) && sgx_screen(pscreen)->core->usse == SGX_USSE2 &&
       (sgx544_rt_words(format) || sgx544_rt_bytes(format)) && sgx_es3_544(sgx_screen(pscreen)->core)) {
      /* (packed texels, RGB10_A2, R11G11B10F and the half floats, are blended by the program) */
      const bool blended = sgx544_rt_packing(format) && !util_format_is_pure_integer(format);
      /* (4x R16F, RG16F and R11F_G11F_B10F renderbuffers: supersampled, sgx_ms_float_rb_format) */
      const bool ms_ok = sample_count == 4 && !(usage & PIPE_BIND_SAMPLER_VIEW) &&
                         target == PIPE_TEXTURE_2D &&
                         sgx_ms_float_rb_format(sgx_screen(pscreen), format);

      if ((MAX2(sample_count, 1) > 1 && !ms_ok) || ((usage & PIPE_BIND_BLENDABLE) && !blended))
         return false;
      usage &= ~(PIPE_BIND_RENDER_TARGET | PIPE_BIND_BLENDABLE);
      if (!usage)
         return true;
   }
   /* and an sRGB BGRA8888 one (EXT_sRGB): its color encoded before the pack (the specialization's
    * rt_srgb), blended by the program in linear (sgx_program.c lower_srgb_blend544), 2D. At 4x
    * (OpenGL ES 3.0 asks SRGB8_ALPHA8 for every sample count up to GL_MAX_SAMPLES) the end-of-tile
    * resolve averages the encoded bytes, so an edge pixel is the mean in sRGB, not in linear */
   if ((usage & PIPE_BIND_RENDER_TARGET) && sgx_screen(pscreen)->core->usse == SGX_USSE2 &&
       format == PIPE_FORMAT_B8G8R8A8_SRGB && sgx_es3_544(sgx_screen(pscreen)->core)) {
      usage &= ~(PIPE_BIND_RENDER_TARGET | PIPE_BIND_BLENDABLE);
      if (!usage)
         return true;
   }
   /* and R8 and RG8, stored as BGRA8888 words with red (and green) alone written
    * (sgx544_tex_rt8): ARB_texture_rg, which OpenGL ES 3.0 needs, as 2D targets of one sample */
   if ((usage & PIPE_BIND_RENDER_TARGET) && sgx_screen(pscreen)->core->usse == SGX_USSE2 &&
       (format == PIPE_FORMAT_R8_UNORM || format == PIPE_FORMAT_R8G8_UNORM) &&
       sgx_es3_544(sgx_screen(pscreen)->core)) {
      if (MAX2(sample_count, 1) > 1)
         return false;
      usage &= ~(PIPE_BIND_RENDER_TARGET | PIPE_BIND_BLENDABLE);
      if (!usage)
         return true;
   }
   /* and a texture st has as RGB565, RGB5_A1, RGBA4 or R, G, B, A sRGB bytes, which GL_RGB565,
    * GL_RGB5_A1 and GL_SRGB8_ALPHA8 must be renderable as, through its BGRA8888 twin
    * (sgx_rt8_format). Not asked together with the sampler: for a texture st knows to be rendered
    * into it picks BGRA8888 itself, and it generates a mipmap on the CPU, not in a twin */
   if ((usage & PIPE_BIND_RENDER_TARGET) && !(usage & PIPE_BIND_SAMPLER_VIEW) &&
       sgx_screen(pscreen)->core->usse == SGX_USSE2 && sgx_rt8_format(sgx_screen(pscreen), format)) {
      if (MAX2(sample_count, 1) > 1)
         return false;
      usage &= ~(PIPE_BIND_RENDER_TARGET | PIPE_BIND_BLENDABLE);
      if (!usage)
         return true;
   }
   if ((usage & PIPE_BIND_RENDER_TARGET) &&
       sgx_screen(pscreen)->core->usse == SGX_USSE2 &&
       format != PIPE_FORMAT_B8G8R8A8_UNORM && format != PIPE_FORMAT_B8G8R8X8_UNORM)
      return false;
   /* 16- and 10-bit integers: a word a channel, as R32 and the RG32 /
    * RGBA32 planes (sgx_tex_int_conv); checked below */
   if ((usage & PIPE_BIND_RENDER_TARGET) && !sgx_tex_int_conv(format)) {
      /* Same answer for every target, 3D included: wined3d drops a format
       * as a render target altogether when it is renderable as 2D but not
       * as 3D while its fallback is (RGB565: a d3d8 game's 16-bit back
       * buffer, #395).  A volume's layer is drawn into by no format
       * (sgx_resource_target, TEX.md section 14); a one-slice 3D texture
       * is drawn into like a 2D one */
      /* the PBE's formats (sgx_resource_target).  RGB565 is PBE 3; T1 0x05
       * hands the compiler the channels in the color word's B, G, R order
       * (the tex_bgra key in tex_key_of), so both sampling and rendering
       * agree.  Not a host-tiled core's: its PBE stores BGRA8888 whatever
       * the target, so RGBA8 stands in */
      if (format == PIPE_FORMAT_B5G6R5_UNORM &&
          sgx_screen(pscreen)->core->host_tiled)
         return false;
      if (format != PIPE_FORMAT_B5G6R5_UNORM &&
          format != PIPE_FORMAT_B8G8R8A8_UNORM &&
          format != PIPE_FORMAT_B8G8R8X8_UNORM &&
          format != PIPE_FORMAT_R8G8B8A8_UNORM &&
          format != PIPE_FORMAT_R8G8B8X8_UNORM &&
          /* stored as RGBA8, drawn into with R (and G) written alone
           * (sgx_tex_bpp): GL_ARB_texture_rg, which X's glamor needs on GLES
           * for its 8-bit pixmaps (glyphs, masks) */
          format != PIPE_FORMAT_R8_UNORM && format != PIPE_FORMAT_R8G8_UNORM &&
          /* integer, of 32 bits or less: the program packs the word
           * (rt_packed); reachable once EXT_texture_integer is */
          format != PIPE_FORMAT_R8G8B8A8_UINT &&
          format != PIPE_FORMAT_R8G8B8A8_SINT &&
          format != PIPE_FORMAT_R8_UINT && format != PIPE_FORMAT_R8_SINT &&
          format != PIPE_FORMAT_R8G8_UINT && format != PIPE_FORMAT_R8G8_SINT &&
          format != PIPE_FORMAT_R32_UINT && format != PIPE_FORMAT_R32_SINT &&
          /* RG32 and RGBA32: a pass a channel into their planes; and sRGB
           * (encoded by the program, blended in it with integer ops:
           * lower_srgb_output); with the native integers (sgx_glsl130) */
          !(sgx_glsl130() &&
            (format == PIPE_FORMAT_R8G8B8A8_SRGB ||
             format == PIPE_FORMAT_B8G8R8A8_SRGB ||
             /* stored as RGBA8 with R (and G) written alone, as their
              * linear twin is (sgx_resource_target), the program encoding
              * them (lower_srgb_output) */
             format == PIPE_FORMAT_R8_SRGB ||
             format == PIPE_FORMAT_R8G8_SRGB ||
             /* (st's GL_SRGB8: sampled already, so renderable too) */
             format == PIPE_FORMAT_R8G8B8X8_SRGB ||
             format == PIPE_FORMAT_B8G8R8X8_SRGB ||
             /* F32 planes, as RGBA32 (EXT_packed_float wants it rendered;
              * sampled back converted, sgx_tex_f32_conv) */
             format == PIPE_FORMAT_R11G11B10_FLOAT ||
             /* RGB10_A2 the same way, clamped and rounded to its steps by
              * the program (rt_unorm): GL 3.0 and ES 3.0 render it */
             format == PIPE_FORMAT_R10G10B10A2_UNORM ||
             /* 16-bit unorm the same way, at 16-bit steps (GL 3.0's
              * R16, RG16, RGBA16): unless nonorm16 */
             (sgx_norm16() && (format == PIPE_FORMAT_R16_UNORM ||
                               format == PIPE_FORMAT_R16G16_UNORM ||
                               format == PIPE_FORMAT_R16G16B16A16_UNORM)) ||
             format == PIPE_FORMAT_R32G32B32A32_UINT ||
             format == PIPE_FORMAT_R32G32B32A32_SINT ||
             format == PIPE_FORMAT_R32G32_UINT ||
             format == PIPE_FORMAT_R32G32_SINT ||
             /* float: R32F a word, the rest F32 planes, a pass a
              * plane (EXT_color_buffer_float) */
             format == PIPE_FORMAT_R32_FLOAT ||
             format == PIPE_FORMAT_R16_FLOAT ||
             format == PIPE_FORMAT_R32G32_FLOAT ||
             format == PIPE_FORMAT_R16G16_FLOAT ||
             format == PIPE_FORMAT_R32G32B32A32_FLOAT ||
             format == PIPE_FORMAT_R16G16B16A16_FLOAT)))
         return false;
      /* a float word or plane target is blended by the program
       * (blend_plane), RGB10_A2's and 16-bit unorm's too, but not a
       * 32-bit float one: EXT_float_blend stays off */
      if ((usage & PIPE_BIND_BLENDABLE) && sgx_tex_raw32(format) &&
          ((!util_format_is_float(format) && !sgx_tex_unorm_planes(format)) ||
           util_format_get_component_bits(format, UTIL_FORMAT_COLORSPACE_RGB,
                                          0) == 32))
         return false;
      /* integer render targets aren't multisampled */
      if (sample_count > 1 &&
          (util_format_is_pure_integer(format) || sgx_tex_raw32(format)))
         return false;
   }
   if (usage & PIPE_BIND_DEPTH_STENCIL) {
      /* The ISP keeps depth and stencil per tile and no buffer is loaded or
       * stored (no ZLS yet), so they are good within one render. */
      if (format != PIPE_FORMAT_Z16_UNORM &&
          format != PIPE_FORMAT_Z24X8_UNORM &&
          format != PIPE_FORMAT_Z24_UNORM_S8_UINT &&
          /* GL_STENCIL_INDEX8's renderbuffer: never a zsbuf of its own (no
           * separate stencil surface), st copies it into the combined
           * Z24S8 when one is bound (caps.depth_stencil_combine) */
          !(pscreen->caps.depth_stencil_combine &&
            format == PIPE_FORMAT_S8_UINT && sample_count <= 1) &&
          /* ARB_depth_buffer_float: the ISP and the ZLS keep every depth as
           * float32 already, and the sampler reads it as F32 (sgx_tex_depth);
           * the CPU copy keeps its own format */
          !((sgx_glsl130() || (sgx_screen(pscreen)->core->usse == SGX_USSE2 &&
                               sgx_es3_544(sgx_screen(pscreen)->core))) &&
            (format == PIPE_FORMAT_Z32_FLOAT || format == PIPE_FORMAT_Z32_FLOAT_S8X24_UINT)))
         return false;
   }
   if (usage & PIPE_BIND_VERTEX_BUFFER) {
      /* gathered on the CPU, so anything util_format can unpack */
      const struct util_format_description *desc =
         util_format_description(format);

      if (!desc || desc->layout != UTIL_FORMAT_LAYOUT_PLAIN)
         return false;
   }
   if (usage & PIPE_BIND_INDEX_BUFFER) {
      if (format != PIPE_FORMAT_R8_UINT && format != PIPE_FORMAT_R16_UINT &&
          format != PIPE_FORMAT_R32_UINT)
         return false;
   }
   if (sgx_screen(pscreen)->core->usse == SGX_USSE2 && sgx544_tex_is_es3(format) &&
       (usage & PIPE_BIND_SAMPLER_VIEW) && !sgx_es3_544(sgx_screen(pscreen)->core))
      return false;
   /* SGX_DEPTH_RT_TEXTURE=0: a format is either a depth buffer or a depth texture, never one
    * texture that is both (st's choice then falls back to the sampler alone, and an FBO with it
    * is incomplete) */
   if (sgx_screen(pscreen)->core->usse == SGX_USSE2 && sgx544_tex_is_z24(format) &&
       (usage & PIPE_BIND_SAMPLER_VIEW) && (usage & PIPE_BIND_DEPTH_STENCIL) &&
       !debug_get_option_sgx_depth_rt_texture())
      return false;
   /* textures: the formats with a T1 code (docs/TEX.md); render targets
    * (an imported dma-buf among them: EGLImage, glamor's screen pixmap) are
    * sampled in place through the strided layout */
   if ((usage & PIPE_BIND_SAMPLER_VIEW) && !(usage & PIPE_BIND_RENDER_TARGET) &&
       !(sgx_screen(pscreen)->core->usse == SGX_USSE2 ? sgx544_tex_format(format, NULL)
                                                       : sgx_tex_format(format) != 0))
      return false;
   /* 16-bit norm: F32 planes, R16, RG16 and RGBA16 rendered too, sampled
    * from a copy the TPU filters (sgx_tex_srgb16); not as texture buffers.
    * With nonorm16 all six are answered no, so st stores them as 8-bit
    * ones (R and RG are also st's ETC2 EAC stand-ins, which it creates
    * without asking: st_mesa_format_to_pipe_format) */
   /* (a USSE2 core with its ES 3.0 pieces samples R16 and RG16 unorm as the TPU's 16-bit unorm
    * codes and R16 and RG16 snorm as half floats holding EAC's 11 bits (put_snorm16), sgx_tex544.c:
    * answered yes for a sampler alone, as st creates them for EAC R11 and RG11, signed or not,
    * anyway, and a debug build asserted there; GLSL 1.30's switch, which norm16 rests on, is
    * off on the SGX544) */
   const bool unorm16_544 = sgx_screen(pscreen)->core->usse == SGX_USSE2 &&
                            sgx_es3_544(sgx_screen(pscreen)->core) &&
                            (format == PIPE_FORMAT_R16_UNORM || format == PIPE_FORMAT_R16G16_UNORM ||
                             format == PIPE_FORMAT_R16_SNORM || format == PIPE_FORMAT_R16G16_SNORM) &&
                            usage == PIPE_BIND_SAMPLER_VIEW && target != PIPE_BUFFER;
   if ((format == PIPE_FORMAT_R16_UNORM || format == PIPE_FORMAT_R16G16_UNORM ||
        format == PIPE_FORMAT_R16_SNORM || format == PIPE_FORMAT_R16G16_SNORM) &&
       !unorm16_544 &&
       (!sgx_norm16() ||
        (target == PIPE_BUFFER && (usage & PIPE_BIND_SAMPLER_VIEW))))
      return false;
   if ((format == PIPE_FORMAT_R16G16B16A16_UNORM ||
        format == PIPE_FORMAT_R16G16B16A16_SNORM) &&
       (usage & (PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET)) &&
       (!sgx_norm16() || target == PIPE_BUFFER))
      return false;
   /* A8, L8 and LA88 on a host-tiled core: no T1 code of its returns GL's
    * channels for them (sgx530-host-tiling.md), so st keeps them as RGBA8,
    * the texels expanded on upload */
   if ((usage & PIPE_BIND_SAMPLER_VIEW) && sgx_screen(pscreen)->core->host_tiled &&
       (format == PIPE_FORMAT_A8_UNORM || format == PIPE_FORMAT_L8_UNORM ||
        format == PIPE_FORMAT_L8_SRGB || format == PIPE_FORMAT_L8A8_UNORM ||
        format == PIPE_FORMAT_L8A8_SRGB))
      return false;
   /* float and snorm textures (F32 planes, sgx_tex_float_planes; offset
    * binary bytes, sgx_tex_snorm): with the native integers (sgx_glsl130) */
   if ((usage & PIPE_BIND_SAMPLER_VIEW) &&
       (sgx_tex_float_planes(format) || sgx_tex_snorm(format)) &&
       format != PIPE_FORMAT_R32_FLOAT && !sgx_glsl130() &&
       !(sgx_screen(pscreen)->core->usse == SGX_USSE2 && sgx544_tex_is_float(format)))
      return false;
   /* 16- and 10-bit integers widened to words: with the native integers,
    * one sample */
   if (sgx_tex_int_conv(format) &&
       (usage & (PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET)) &&
       (!sgx_glsl130() || sample_count > 1) &&
       !(sgx_screen(pscreen)->core->usse == SGX_USSE2 && sgx544_tex_is_es3(format)))
      return false;
   /* RG32 and RGBA32: a read a plane (the compiler's tex_r32x2 / x4), with
    * the native integers */
   if ((usage & PIPE_BIND_SAMPLER_VIEW) && sgx_tex_raw32(format) > 1 &&
       !sgx_glsl130() &&
       !(sgx_screen(pscreen)->core->usse == SGX_USSE2 && sgx544_tex_is_float(format)))
      return false;
   switch (target) {
   case PIPE_BUFFER:
   case PIPE_TEXTURE_1D: /* a 2D texture a texel high, sampled on that row
                            (sgx_program.c) */
   case PIPE_TEXTURE_2D:
   case PIPE_TEXTURE_RECT:
   case PIPE_TEXTURE_CUBE:
      return true;
   /* A volume holds 8-, 16- and 32-bit texels (sgx_tex_volume); with
    * SGX_DEBUG=notex3d, one texel, kept as a 2D texture (max_texture_3d_levels).
    * Render targets answer as a 2D texture's: st picks GL_RGB 565's and
    * GL_RGBA 4444's format only among renderable ones, and checks a layer
    * attached to a framebuffer as a 2D texture anyway (rendering into a
    * volume's layer isn't done: TEX.md section 14) */
   case PIPE_TEXTURE_3D:
      /* (the SGX544's tiles are drawn into through a stand-in, sgx_tex_layer_rt; its blocks and depth
       * texels, put together from one texel, do not go with them) */
      if (sgx_screen(pscreen)->core->usse == SGX_USSE2)
         return !(usage & PIPE_BIND_DEPTH_STENCIL) &&
                !util_format_is_compressed(format) && !sgx544_tex_is_z24(format);
      /* (the 32-bit word formats as well: one plane a channel, each plane a
       * whole volume at sgx_tex_plane_stride, T1 layout 1 and format F32;
       * a depth format's rows are a 2D layout, no volume of one) */
      return !sgx_tex3d() ||
             (!(usage & PIPE_BIND_DEPTH_STENCIL) && !sgx_tex_depth(format) &&
              tex_planes_sampled(format));
   /* a 2D texture a layer at a layer stride, the program choosing the
    * layer's address (sgx_program.c lower_tex_array): with the native
    * integers it needs.  A planar (32-bit word) one too: its planes are a
    * layer stack each, layer-major (sgx_texture.c face_stride_levels), so
    * the program moves T2 on by plane * layers * the layer stride.  A 1D
    * array is a 2D one a texel high (lower_1d), its planes stacked alike */
   case PIPE_TEXTURE_1D_ARRAY:
      /* (the SGX544's 1D array is the 2D one a texel high it is sampled as: sgx544_tex_is_array) */
      if (target == PIPE_TEXTURE_1D_ARRAY && !(sgx_gl31_544(sgx_screen(pscreen)->core)))
         return sgx_glsl130() && tex_planes_sampled(format);
      FALLTHROUGH;
   case PIPE_TEXTURE_2D_ARRAY:
      /* (the SGX544's layers are drawn into through a stand-in, sgx_tex_layer_rt, but for depth; a
       * depth array is sampled as its layers' 24-bit words, each put back together and compared in
       * the program as a 2D one's) */
      if (sgx_es3_544(sgx_screen(pscreen)->core))
         return !(usage & PIPE_BIND_DEPTH_STENCIL);
      return sgx_glsl130() && tex_planes_sampled(format);
   default:
      return false;
   }
}

/* a destroyed screen's connection and hardware context, for the next screen */
static struct {
   int fd;
   struct sgxws_dev *dev;
   struct sgxws_ctx *hw;
} kept = {.fd = -1};
static simple_mtx_t kept_lock = SIMPLE_MTX_INITIALIZER;

static void
sgx_screen_destroy(struct pipe_screen *pscreen)
{
   struct sgx_screen *screen = sgx_screen(pscreen);

   sgx_resource_screen_fini(screen);
   sgx_disk_cache_fini(screen);
   /* Keep the services connection and a hardware context for the process's
    * next screen instead of tearing them down: when srvinit started the
    * microkernel, a render context's cleanup never completes (the bridge
    * returns -EINVAL after its wait), and the next connection's TA then runs
    * against a parameter buffer the microkernel doesn't use: no pages
    * allocated, nothing drawn, renders waiting ~270 ms, then lockups (an
    * application that initializes EGL, terminates it and initializes it
    * again).  The process's
    * exit releases them. */
   simple_mtx_lock(&kept_lock);
   if (kept.fd < 0) {
      kept.fd = screen->dev_fd;
      kept.dev = screen->dev;
      kept.hw = screen->hw;
      screen->hw = NULL;
   } else {
      if (screen->hw)
         sgxws_ctx_destroy(screen->hw);
      sgxws_dev_destroy(screen->dev);
      close(screen->dev_fd);
   }
   simple_mtx_unlock(&kept_lock);
   if (screen->fd != screen->dev_fd)
      close(screen->fd);
   if (screen->ro)
      screen->ro->destroy(screen->ro);
   slab_destroy_parent(&screen->transfer_pool);
   simple_mtx_destroy(&screen->lock);
   FREE(screen);
}

/*
 * kmsro's display device, or NULL when it has none. A Wayland client opens the render node
 * the compositor's dma-buf feedback names; the loader has no driver of powervr_sgx's kernel
 * name on a platform bus and falls back to kmsro, which takes that render node for the display.
 * A render node can't scan out: such a screen is the GPU's alone, and its scanout buffers are
 * its own (contiguous: sgx_resource_create), for the compositor's display to import, not dumb
 * buffers of a display device it doesn't have.
 */
static struct renderonly *
display_device(struct renderonly *ro)
{
   if (ro && ro->kms_fd >= 0 && drmGetNodeTypeFromFd(ro->kms_fd) == DRM_NODE_RENDER) {
      ro->destroy(ro);
      return NULL;
   }
   return ro;
}

struct pipe_screen *
sgx_screen_create(int fd, const struct pipe_screen_config *config,
                  struct renderonly *ro)
{
   struct sgx_screen *screen = CALLOC_STRUCT(sgx_screen);

   if (!screen)
      return NULL;
   sgx_drv_debug = debug_get_option_sgx_drv_debug();
   sgx_drv_debug2 = debug_get_option_sgx_drv_debug2();
   /* A frontend that parsed no driconf (EGL surfaceless) passes an empty cache. */
   if (config && config->options && config->options->info &&
       driCheckOption(config->options, "sgx_shadow_pcf", DRI_BOOL) &&
       driQueryOptionb(config->options, "sgx_shadow_pcf"))
      sgx_drv_debug |= SGX_DEBUG_SHADOW_PCF;
   screen->fd = screen->dev_fd = fd;
   simple_mtx_lock(&kept_lock);
   if (kept.fd >= 0) {
      /* the previous screen's connection */
      screen->dev_fd = kept.fd;
      screen->dev = kept.dev;
      screen->hw = kept.hw;
      kept.fd = -1;
      kept.hw = NULL;
   }
   simple_mtx_unlock(&kept_lock);
   const struct sgxws_dev_options wsopts = {
      .verbose = (sgx_drv_debug & SGX_DEBUG_FRAME) != 0,
      .flush_rt = (sgx_drv_debug & SGX_DEBUG_FLUSH_RT) != 0,
      .trace = debug_get_option_sgx_trace(),
      .trace_kicks = debug_get_option_sgx_trace_kicks(),
      .dry_run = debug_get_option_sgx_dry_run(),
      .frame_gap_us = debug_get_option_sgx_frame_gap_us(),
      .slots = debug_get_option_sgx_slots(),
      .state_always = debug_get_option_sgx_state_always(),
      .grow_rings = !(sgx_drv_debug & SGX_DEBUG_NO_GROW_RINGS),
      .no_ring_cap = (sgx_drv_debug2 & SGX_DEBUG2_NO_RING_CAP) != 0,
      .no_sec_reuse = (sgx_drv_debug2 & SGX_DEBUG2_NO_SEC_REUSE) != 0,
      .pb_pages = debug_get_option_sgx_pb_pages(),
      .fprint = (sgx_drv_debug2 & (SGX_DEBUG2_FPRINT | SGX_DEBUG2_NOSUBMIT)) != 0,
      .nosubmit = (sgx_drv_debug2 & SGX_DEBUG2_NOSUBMIT) != 0,
      .host_time = (sgx_drv_debug2 & SGX_DEBUG2_HOST_TIME) != 0,
      .no_region_reuse = (sgx_drv_debug2 & SGX_DEBUG2_NO_RGN_CACHE) != 0,
      .no_streams_reuse = (sgx_drv_debug2 & SGX_DEBUG2_NO_STREAM_CACHE) != 0,
      .no_export_fence = (sgx_drv_debug & SGX_DEBUG_NO_EXPORT_FENCE) != 0,
      .bringup = (sgx_drv_debug & SGX_DEBUG_BRINGUP) != 0,
   };

   if (screen->dev_fd == fd && !(screen->dev = sgxws_dev_create(fd, &wsopts))) {
      FREE(screen);
      return NULL;
   }
   screen->info = sgxws_dev_info(screen->dev);
   /* the winsys refused a core without a description */
   screen->core =
      sgx_core_lookup(screen->info->core_id, screen->info->core_revision);
   /* a host-tiled core (the SGX530, SGX535): ES 2.0's float path, no GLSL 1.30 or
    * color buffer float (its host-tiled path is proven only there) */
   if (screen->core->host_tiled)
      sgx_drv_debug |= SGX_DEBUG_NO_GLSL130 | SGX_DEBUG_NO_CBF;
   /* ES 3: an sRGB texture that is never drawn into is kept decoded, so that it filters the linear
    * values as ES 3 wants (the sampler filters the encoded bytes otherwise) */
   sgx544_tex_set_srgb_half(sgx_es3_544(screen->core));
   sgx544_tex_set_rt8(sgx_es3_544(screen->core));
   /* a USSE2 core (the SGX544): ES 2.0's float path, unless the native integers are switched on:
    * with SGX_NATIVE_INTS=1 or SGX_DEBUG=nativeints every program has them and its 0 / ~0
    * booleans (ES 1.00 ones too), with SGX_NATIVE_INTS=-1 (the default with the ES 3.0 pieces)
    * the programs that need them. GLSL 1.30's shared switch stays off: its ES 3.0 pieces are
    * sgx_es3_544's */
   if (screen->core->usse == SGX_USSE2) {
      if ((sgx_drv_debug & SGX_DEBUG_NATIVE_INTS) ||
          sgx_native_ints_mode() > 0)
         sgx_drv_debug |= SGX_DEBUG_NATIVE_INTS;
      sgx_drv_debug |= SGX_DEBUG_NO_GLSL130;
      /* buffer textures with the GL 3.1 pieces (sgx_tbo) */
      sgx_tbo544 = sgx_gl31_544(screen->core);
   }
   /* the name says which path occlusion queries count on: the ISP's
    * visibility registers when the kernel and microkernel collect them
    * (DRM_POWERVR_SGX_EXT_VIS_RESULTS), else #52's store from every pixel --
    * mesa/tests/sgx_occ.c and sgx_occlusion.c read it to expect that path's
    * answers */
   snprintf(screen->name, sizeof(screen->name), "PowerVR %s%s",
            screen->core->name,
            sgx_vis_counters(screen) ? " (ISP counters)" : "");
   screen->ro = display_device(ro);
   screen->zero_copy =
      !(sgx_drv_debug & SGX_DEBUG_NO_ZERO_COPY) && screen->info->zero_copy;
   simple_mtx_init(&screen->lock, mtx_plain);
   slab_create_parent(&screen->transfer_pool, sizeof(struct sgx_transfer), 16);

   screen->base.destroy = sgx_screen_destroy;
   screen->base.get_name = sgx_get_name;
   screen->base.get_vendor = sgx_get_vendor;
   screen->base.get_device_vendor = sgx_get_device_vendor;
   screen->base.get_screen_fd = sgx_get_screen_fd;
   screen->base.is_format_supported = sgx_is_format_supported;
   screen->base.context_create = sgx_context_create;
   for (unsigned i = 0; i < MESA_SHADER_STAGES; i++)
      screen->base.nir_options[i] =
         sgx_get_nir_options(screen->core->host_tiled);

   sgx_resource_screen_init(screen);
   sgx_fence_screen_init(screen);
   sgx_init_shader_caps(&screen->base);
   sgx_init_screen_caps(&screen->base);
   sgx_disk_cache_init(screen);
   return &screen->base;
}
